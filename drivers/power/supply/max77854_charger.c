// SPDX-License-Identifier: GPL-2.0-only
/*
 * Maxim MAX77854 charger (Galaxy S7 bring-up).
 *
 * The MAX77854 charger block uses the MAX77843 register layout at I2C
 * address 0x69. The boot loader already leaves it charging; this driver
 * reports its state and sets the CHGIN input current limit from the
 * BC1.2 charger type detected by the MUIC (0x25 on the same bus).
 *
 * There is no MFD/extcon driver for the MAX77854 yet, so the MUIC status
 * is read directly and both blocks are polled.
 */

#include <linux/i2c.h>
#include <linux/mfd/max77843-private.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define MAX77854_MUIC_ADDR		0x25
#define MAX77854_CHGIN_DTLS_VALID	0x3
#define MAX77854_POLL_MS		2000

enum max77854_chgtyp {
	CHGTYP_NONE,
	CHGTYP_SDP,
	CHGTYP_CDP,
	CHGTYP_DCP,
	CHGTYP_APPLE_500MA,
	CHGTYP_APPLE_1A,
	CHGTYP_APPLE_2A,
};

struct max77854_charger {
	struct device *dev;
	struct i2c_client *client;
	struct regmap *regmap;
	struct power_supply *psy;
	struct delayed_work work;
	unsigned int last_ok;
	int last_type;
	u32 dcp_limit_ua;
};

static const struct regmap_config max77854_chg_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = MAX77843_CHG_REG_CHG_CNFG_12,
};

/* CHGIN_ILIM: 100 mA per 3 codes, codes 0-2 mean 100 mA */
static int max77854_ilim_to_ua(unsigned int val)
{
	val &= 0x7f;
	if (val < 3)
		return 100000;
	return (val / 3) * 100000 + (val % 3) * 33300;
}

static unsigned int max77854_ua_to_ilim(int ua)
{
	int ma = clamp(ua / 1000, 100, 4000);

	return (ma / 100) * 3 + (ma % 100 >= 67 ? 2 : ma % 100 >= 33 ? 1 : 0);
}

static int max77854_muic_chgtyp(struct max77854_charger *chg)
{
	union i2c_smbus_data data;
	int ret;

	ret = i2c_smbus_xfer(chg->client->adapter, MAX77854_MUIC_ADDR, 0,
			     I2C_SMBUS_READ, MAX77843_MUIC_REG_STATUS2,
			     I2C_SMBUS_BYTE_DATA, &data);
	if (ret < 0)
		return ret;

	return data.byte & MAX77843_MUIC_STATUS2_CHGTYP_MASK;
}

static int max77854_type_limit_ua(struct max77854_charger *chg, int type)
{
	switch (type) {
	case CHGTYP_CDP:
	case CHGTYP_APPLE_1A:
		return 1000000;
	case CHGTYP_DCP:
	case CHGTYP_APPLE_2A:
		return chg->dcp_limit_ua;
	default:
		return 500000;
	}
}

static bool max77854_online(struct max77854_charger *chg)
{
	unsigned int ok, dtls;

	if (regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_INT_OK, &ok) ||
	    regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_00, &dtls))
		return false;

	return (ok & MAX77843_CHG_CHGIN_OK) &&
	       ((dtls >> 5) & 0x3) == MAX77854_CHGIN_DTLS_VALID;
}

static int max77854_status(struct max77854_charger *chg)
{
	unsigned int dtls;

	if (!max77854_online(chg))
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_01, &dtls))
		return POWER_SUPPLY_STATUS_UNKNOWN;

	switch (dtls & MAX77843_CHG_DTLS_MASK) {
	case 0x0: case 0x1: case 0x2:
		return POWER_SUPPLY_STATUS_CHARGING;
	case 0x3: case 0x4:
		return POWER_SUPPLY_STATUS_FULL;
	case 0x8: case 0xa: case 0xb:
		return POWER_SUPPLY_STATUS_DISCHARGING;
	default:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
}

static int max77854_charge_type(struct max77854_charger *chg)
{
	unsigned int dtls;

	if (!max77854_online(chg) ||
	    regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_DTLS_01, &dtls))
		return POWER_SUPPLY_CHARGE_TYPE_NONE;

	switch (dtls & MAX77843_CHG_DTLS_MASK) {
	case 0x0:
		return POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	case 0x1: case 0x2:
		return POWER_SUPPLY_CHARGE_TYPE_FAST;
	case 0x3:
		return POWER_SUPPLY_CHARGE_TYPE_STANDARD;
	default:
		return POWER_SUPPLY_CHARGE_TYPE_NONE;
	}
}

static int max77854_set_ilim(struct max77854_charger *chg, int ua)
{
	return regmap_update_bits(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_09,
				  0x7f, max77854_ua_to_ilim(ua));
}

static int max77854_get_property(struct power_supply *psy,
				 enum power_supply_property psp,
				 union power_supply_propval *val)
{
	struct max77854_charger *chg = power_supply_get_drvdata(psy);
	unsigned int reg;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = max77854_online(chg);
		return 0;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = max77854_status(chg);
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = max77854_charge_type(chg);
		return 0;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_09, &reg);
		if (ret)
			return ret;
		val->intval = max77854_ilim_to_ua(reg);
		return 0;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_02, &reg);
		if (ret)
			return ret;
		reg &= 0x3f;
		val->intval = reg <= 2 ? 100000 : reg * 50000;
		return 0;
	default:
		return -EINVAL;
	}
}

static void max77854_poll(struct work_struct *work)
{
	struct max77854_charger *chg =
		container_of(work, struct max77854_charger, work.work);
	unsigned int ok = 0;
	int type;

	regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_INT_OK, &ok);
	type = max77854_online(chg) ? max77854_muic_chgtyp(chg) : CHGTYP_NONE;

	if (type >= 0 && type != chg->last_type) {
		if (type != CHGTYP_NONE) {
			int ua = max77854_type_limit_ua(chg, type);

			if (!max77854_set_ilim(chg, ua))
				dev_info(chg->dev, "charger type %d: input limit %d mA\n",
					 type, ua / 1000);
		}
		chg->last_type = type;
		power_supply_changed(chg->psy);
	} else if (ok != chg->last_ok) {
		power_supply_changed(chg->psy);
	}
	chg->last_ok = ok;

	schedule_delayed_work(&chg->work, msecs_to_jiffies(MAX77854_POLL_MS));
}

static enum power_supply_property max77854_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
};

static const struct power_supply_desc max77854_desc = {
	.name = "max77854-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = max77854_props,
	.num_properties = ARRAY_SIZE(max77854_props),
	.get_property = max77854_get_property,
};

static void max77854_cancel_work(void *data)
{
	cancel_delayed_work_sync(data);
}

static int max77854_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config psy_cfg = {};
	struct max77854_charger *chg;
	unsigned int prot;
	int ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;
	chg->dev = dev;
	chg->client = client;
	chg->last_type = -1;
	chg->dcp_limit_ua = 1500000;
	device_property_read_u32(dev, "maxim,dcp-input-current-limit-microamp",
				 &chg->dcp_limit_ua);
	chg->dcp_limit_ua = min(chg->dcp_limit_ua, 1800000U);

	chg->regmap = devm_regmap_init_i2c(client, &max77854_chg_regmap_config);
	if (IS_ERR(chg->regmap))
		return PTR_ERR(chg->regmap);

	ret = regmap_read(chg->regmap, MAX77843_CHG_REG_CHG_CNFG_06, &prot);
	if (ret)
		return dev_err_probe(dev, ret, "cannot read the charger\n");
	if ((prot & 0x0c) != 0x0c)
		dev_warn(dev, "charger settings locked (CNFG_06 0x%02x)\n", prot);

	psy_cfg.fwnode = dev_fwnode(dev);
	psy_cfg.drv_data = chg;
	chg->psy = devm_power_supply_register(dev, &max77854_desc, &psy_cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy), "cannot register\n");

	INIT_DELAYED_WORK(&chg->work, max77854_poll);
	ret = devm_add_action_or_reset(dev, max77854_cancel_work, &chg->work);
	if (ret)
		return ret;
	schedule_delayed_work(&chg->work, 0);

	return 0;
}

static const struct of_device_id max77854_charger_of_match[] = {
	{ .compatible = "maxim,max77854-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, max77854_charger_of_match);

static struct i2c_driver max77854_charger_driver = {
	.driver = {
		.name = "max77854-charger",
		.of_match_table = max77854_charger_of_match,
	},
	.probe = max77854_probe,
};
module_i2c_driver(max77854_charger_driver);

MODULE_DESCRIPTION("Maxim MAX77854 charger driver");
MODULE_LICENSE("GPL");
