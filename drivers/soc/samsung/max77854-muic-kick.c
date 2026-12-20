// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bring-up hack for herolte: route the micro-USB data lines to the AP's
 * USB PHY by setting the MAX77854 MUIC switch (CTRL1 = COMN1/COMP2 -> USB).
 * Register values from Samsung's GPL max77854-muic driver. Not for upstream;
 * replaced by a real MFD/extcon driver later.
 */
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>

#define MUIC_REG_ID		0x00
#define MUIC_REG_STATUS1	0x04
#define MUIC_REG_STATUS2	0x05
#define MUIC_REG_CTRL1		0x0c
#define MUIC_REG_CTRL2		0x0d
#define MUIC_CTRL1_USB		0x09	/* COMP2SW = COMN1SW = USB */
#define MUIC_CTRL2_CPEN		BIT(2)	/* switch charge pump on */
#define MUIC_CTRL2_LOWPWR	BIT(0)	/* ADC low-power mode */

static int muic_kick_probe(struct i2c_client *client)
{
	s32 id, st1, st2, ctrl1, ctrl2;
	int ret;

	id = i2c_smbus_read_byte_data(client, MUIC_REG_ID);
	st1 = i2c_smbus_read_byte_data(client, MUIC_REG_STATUS1);
	st2 = i2c_smbus_read_byte_data(client, MUIC_REG_STATUS2);
	ctrl1 = i2c_smbus_read_byte_data(client, MUIC_REG_CTRL1);
	ctrl2 = i2c_smbus_read_byte_data(client, MUIC_REG_CTRL2);
	dev_info(&client->dev,
		 "ID=%#x STATUS1=%#x (ADC=%#x) STATUS2=%#x (VBVOLT=%d CHGTYP=%d) CTRL1=%#x CTRL2=%#x\n",
		 id, st1, st1 & 0x1f, st2, !!(st2 & BIT(6)), st2 & 0x7, ctrl1, ctrl2);
	if (ctrl1 < 0 || ctrl2 < 0)
		return -EIO;

	ret = i2c_smbus_write_byte_data(client, MUIC_REG_CTRL1, MUIC_CTRL1_USB);
	ret |= i2c_smbus_write_byte_data(client, MUIC_REG_CTRL2,
			(ctrl2 | MUIC_CTRL2_CPEN) & ~MUIC_CTRL2_LOWPWR);
	dev_info(&client->dev, "USB route set (ret %d): CTRL1=%#x CTRL2=%#x\n", ret,
		 i2c_smbus_read_byte_data(client, MUIC_REG_CTRL1),
		 i2c_smbus_read_byte_data(client, MUIC_REG_CTRL2));
	return 0;
}

static const struct of_device_id muic_kick_of_match[] = {
	{ .compatible = "maxim,max77854-muic-kick" },
	{ }
};

static struct i2c_driver muic_kick_driver = {
	.driver = {
		.name = "max77854-muic-kick",
		.of_match_table = muic_kick_of_match,
	},
	.probe = muic_kick_probe,
};

static int __init muic_kick_init(void)
{
	return i2c_add_driver(&muic_kick_driver);
}
device_initcall(muic_kick_init);
