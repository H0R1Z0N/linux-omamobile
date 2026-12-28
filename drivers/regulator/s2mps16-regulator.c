// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MPS16 PMIC: CPU cluster rails and the touch controller's LDOs.
 *
 * Exposes BUCK2 (Mongoose cluster) and BUCK3 (Cortex-A53 cluster) for CPU
 * voltage scaling on the Exynos8890. Voltage only: those rails are always on
 * and are never enabled or disabled here. LDO32 and LDO33 can be switched and
 * set: LDO32 powers up at 1.8 V and Samsung uses 1.85 V. Nothing else is
 * touched.
 */

#include <linux/i2c.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

#define S2MPS16_REG_ID		0x00
#define S2MPS16_REG_B2CTRL2	0x1d
#define S2MPS16_REG_B3CTRL2	0x1f

#define S2MPS16_REG_L32CTRL	0x5c
#define S2MPS16_REG_L33CTRL	0x5d

#define S2MPS16_LDO_STEP_UV	25000
#define S2MPS16_LDO_VSEL_MASK	0x3f
#define S2MPS16_LDO_ENABLE_MASK	0xc0

#define S2MPS16_BUCK_MIN_UV	300000
#define S2MPS16_BUCK_STEP_UV	6250
#define S2MPS16_BUCK_N_VOLTAGES	256
#define S2MPS16_BUCK_RAMP	12000	/* uV/us, as programmed by the boot loader */

static const struct regulator_ops s2mps16_buck_ops = {
	.list_voltage		= regulator_list_voltage_linear,
	.map_voltage		= regulator_map_voltage_linear,
	.get_voltage_sel	= regulator_get_voltage_sel_regmap,
	.set_voltage_sel	= regulator_set_voltage_sel_regmap,
	.set_voltage_time_sel	= regulator_set_voltage_time_sel,
};

#define S2MPS16_BUCK(_id, _reg) {				\
	.name		= "BUCK" #_id,				\
	.of_match	= of_match_ptr("BUCK" #_id),		\
	.regulators_node = of_match_ptr("regulators"),		\
	.id		= _id,					\
	.ops		= &s2mps16_buck_ops,			\
	.type		= REGULATOR_VOLTAGE,			\
	.owner		= THIS_MODULE,				\
	.min_uV		= S2MPS16_BUCK_MIN_UV,			\
	.uV_step	= S2MPS16_BUCK_STEP_UV,			\
	.n_voltages	= S2MPS16_BUCK_N_VOLTAGES,		\
	.vsel_reg	= _reg,					\
	.vsel_mask	= 0xff,					\
	.ramp_delay	= S2MPS16_BUCK_RAMP,			\
}

static const struct regulator_ops s2mps16_ldo_ops = {
	.list_voltage		= regulator_list_voltage_linear,
	.map_voltage		= regulator_map_voltage_linear,
	.get_voltage_sel	= regulator_get_voltage_sel_regmap,
	.set_voltage_sel	= regulator_set_voltage_sel_regmap,
	.is_enabled		= regulator_is_enabled_regmap,
	.enable			= regulator_enable_regmap,
	.disable		= regulator_disable_regmap,
};

#define S2MPS16_LDO(_id, _reg, _min) {				\
	.name		= "LDO" #_id,				\
	.of_match	= of_match_ptr("LDO" #_id),		\
	.regulators_node = of_match_ptr("regulators"),		\
	.id		= 100 + _id,				\
	.ops		= &s2mps16_ldo_ops,			\
	.type		= REGULATOR_VOLTAGE,			\
	.owner		= THIS_MODULE,				\
	.min_uV		= _min,					\
	.uV_step	= S2MPS16_LDO_STEP_UV,			\
	.n_voltages	= S2MPS16_LDO_VSEL_MASK + 1,		\
	.vsel_reg	= _reg,					\
	.vsel_mask	= S2MPS16_LDO_VSEL_MASK,		\
	.enable_reg	= _reg,					\
	.enable_mask	= S2MPS16_LDO_ENABLE_MASK,		\
	.enable_time	= 1000,					\
}

static const struct regulator_desc s2mps16_regulators[] = {
	S2MPS16_BUCK(2, S2MPS16_REG_B2CTRL2),
	S2MPS16_BUCK(3, S2MPS16_REG_B3CTRL2),
	S2MPS16_LDO(32, S2MPS16_REG_L32CTRL, 700000),
	S2MPS16_LDO(33, S2MPS16_REG_L33CTRL, 1800000),
};

static const struct regmap_config s2mps16_regmap_config = {
	.reg_bits	= 8,
	.val_bits	= 8,
	.max_register	= 0xff,
};

static int s2mps16_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct regulator_config config = { .dev = dev };
	struct regmap *regmap;
	unsigned int id;
	int i, ret;

	regmap = devm_regmap_init_i2c(client, &s2mps16_regmap_config);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	ret = regmap_read(regmap, S2MPS16_REG_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "cannot read the chip ID\n");
	dev_info(dev, "S2MPS16 ID 0x%02x\n", id);

	config.regmap = regmap;
	for (i = 0; i < ARRAY_SIZE(s2mps16_regulators); i++) {
		struct regulator_dev *rdev;

		rdev = devm_regulator_register(dev, &s2mps16_regulators[i], &config);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev), "cannot register %s\n",
					     s2mps16_regulators[i].name);
	}

	return 0;
}

static const struct of_device_id s2mps16_of_match[] = {
	{ .compatible = "samsung,s2mps16-pmic" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mps16_of_match);

static struct i2c_driver s2mps16_driver = {
	.driver = {
		.name = "s2mps16-regulator",
		.of_match_table = s2mps16_of_match,
	},
	.probe = s2mps16_probe,
};
module_i2c_driver(s2mps16_driver);

MODULE_DESCRIPTION("Samsung S2MPS16 regulator driver");
MODULE_LICENSE("GPL");
