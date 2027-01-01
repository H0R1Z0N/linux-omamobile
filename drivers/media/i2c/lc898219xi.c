// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2025 Vasiliy Doylov <nekocwd@mainlining.org>
// Copyright (c) 2025 Frieder Hannenheim <git@fhannenheim.net>

#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>
#include <media/v4l2-async.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>
#include <media/v4l2-event.h>

#define LC898219XI_NAME "lc898219xi"
/*
 * The target position is a 12 bit signed integer, but the lens reaches its end
 * stops long before the ends of that range: at about +780 and -800 on a Pixel
 * 3a, going by the position the chip reads back (register 0x0a). Past them the
 * loop only drives the coil harder. Stay a bit inside.
 */
#define LC898219XI_TARGET_FAR	700
#define LC898219XI_TARGET_NEAR	(-750)
#define LC898219XI_TARGET_MASK	0xfff
#define LC898219XI_MAX_FOCUS_POS (LC898219XI_TARGET_FAR - LC898219XI_TARGET_NEAR)
#define LC898219XI_MIN_FOCUS_POS 0
/* Between infinity and the middle, for users that never focus */
#define LC898219XI_DEF_FOCUS_POS 375
#define LC898219XI_FOCUS_STEPS 1
#define LC898219XI_DAC_ADDR CCI_REG16(0x84)

#define LC898219XI_REG_SERVO	0x8c
#define LC898219XI_REG_STATUS	0xb3
#define LC898219XI_STATUS_BUSY	0xe0
#define LC898219XI_REG_WAKE	0xe0
#define LC898219XI_REG_ID	0xf0
#define LC898219XI_ID		0xa5

static const char *const lc898219xi_supply_names[] = {
	"vdd",
	"vio",
	"vana",
};

struct lc898219xi {
	struct regulator_bulk_data supplies[ARRAY_SIZE(lc898219xi_supply_names)];
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *focus;
	struct v4l2_subdev sd;
	struct regmap *regmap;
};

static inline struct lc898219xi *sd_to_lc898219xi(struct v4l2_subdev *subdev)
{
	return container_of(subdev, struct lc898219xi, sd);
}

static int lc898219xi_set_dac(struct lc898219xi *lc898219xi, u16 val)
{
	struct i2c_client *client = v4l2_get_subdevdata(&lc898219xi->sd);
	int ret;

	/* The control grows towards the near end, the target the other way */
	ret = cci_write(lc898219xi->regmap, LC898219XI_DAC_ADDR,
			(LC898219XI_TARGET_FAR - (int)val) &
			LC898219XI_TARGET_MASK, NULL);
	if (ret)
		dev_err(&client->dev, "failed to set DAC: %d\n", ret);

	return ret;
}

static int lc898219xi_try_power_on(struct lc898219xi *lc898219xi)
{
	struct i2c_client *client = v4l2_get_subdevdata(&lc898219xi->sd);
	int retry, val, ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(lc898219xi_supply_names),
				    lc898219xi->supplies);
	if (ret < 0) {
		dev_err(&client->dev, "failed to enable regulators\n");
		return ret;
	}

	usleep_range(8000, 10000);

	val = i2c_smbus_read_byte_data(client, LC898219XI_REG_ID);
	if (val != LC898219XI_ID) {
		dev_dbg(&client->dev, "no answer from the chip: %d\n", val);
		ret = val < 0 ? val : -EIO;
		goto err;
	}

	usleep_range(1000, 1010);

	ret = i2c_smbus_write_byte_data(client, LC898219XI_REG_WAKE, 0x01);
	if (ret)
		goto err;

	usleep_range(8000, 10000);

	for (retry = 0; retry < 10; retry++) {
		val = i2c_smbus_read_byte_data(client, LC898219XI_REG_STATUS);
		if (val >= 0 && !(val & LC898219XI_STATUS_BUSY))
			break;
		usleep_range(1000, 1010);
	}

	if (retry == 10) {
		dev_dbg(&client->dev, "the chip does not wake up: %d\n", val);
		ret = -ETIMEDOUT;
		goto err;
	}

	ret = i2c_smbus_write_byte_data(client, LC898219XI_REG_SERVO, 0xe9);
	if (ret)
		goto err;

	return 0;

err:
	regulator_bulk_disable(ARRAY_SIZE(lc898219xi_supply_names),
			       lc898219xi->supplies);
	return ret;
}

/*
 * The chip does not always wake up when it gets its power back right after
 * losing it, as when a camera application changes the sensor mode. Leave it
 * off for a moment and start over.
 */
static int lc898219xi_power_on(struct lc898219xi *lc898219xi)
{
	int ret, tries = 3;

	do {
		ret = lc898219xi_try_power_on(lc898219xi);
		if (!ret)
			return 0;
		msleep(20);
	} while (--tries);

	return ret;
}

static int lc898219xi_power_off(struct lc898219xi *lc898219xi)
{
	regulator_bulk_disable(ARRAY_SIZE(lc898219xi_supply_names),
			       lc898219xi->supplies);
	return 0;
}

static int lc898219xi_runtime_suspend(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct lc898219xi *lc898219xi = sd_to_lc898219xi(sd);

	lc898219xi_power_off(lc898219xi);
	return 0;
}

static int lc898219xi_runtime_resume(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct lc898219xi *lc898219xi = sd_to_lc898219xi(sd);
	int ret;

	ret = lc898219xi_power_on(lc898219xi);
	if (ret < 0) {
		dev_err(dev, "power on failed\n");
		return ret;
	}

	/* Move back to the last requested position, a miss is not fatal */
	lc898219xi_set_dac(lc898219xi, lc898219xi->focus->cur.val);

	return 0;
}

static int lc898219xi_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct lc898219xi *lc898219xi = container_of(ctrl->handler,
						     struct lc898219xi, ctrls);
	int ret = 0;

	/* Applied by runtime resume when the lens is powered up */
	if (!pm_runtime_get_if_in_use(lc898219xi->sd.dev))
		return 0;

	if (ctrl->id == V4L2_CID_FOCUS_ABSOLUTE)
		ret = lc898219xi_set_dac(lc898219xi, ctrl->val);

	pm_runtime_put_autosuspend(lc898219xi->sd.dev);

	return ret;
}

static const struct v4l2_ctrl_ops lc898219xi_ctrl_ops = {
	.s_ctrl = lc898219xi_set_ctrl,
};

static const struct v4l2_subdev_core_ops lc898219xi_core_ops = {
	.log_status = v4l2_ctrl_subdev_log_status,
};

static const struct v4l2_subdev_ops lc898219xi_ops = {
	.core = &lc898219xi_core_ops,
};

static int lc898219xi_init_controls(struct lc898219xi *lc898219xi)
{
	struct v4l2_ctrl_handler *hdl = &lc898219xi->ctrls;
	const struct v4l2_ctrl_ops *ops = &lc898219xi_ctrl_ops;

	v4l2_ctrl_handler_init(hdl, 1);

	lc898219xi->focus = v4l2_ctrl_new_std(hdl, ops, V4L2_CID_FOCUS_ABSOLUTE,
					      LC898219XI_MIN_FOCUS_POS,
					      LC898219XI_MAX_FOCUS_POS,
					      LC898219XI_FOCUS_STEPS,
					      LC898219XI_DEF_FOCUS_POS);

	if (hdl->error)
		return hdl->error;

	lc898219xi->sd.ctrl_handler = hdl;

	return 0;
}

static int lc898219xi_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct lc898219xi *lc898219xi;
	unsigned int i;
	int ret;

	lc898219xi = devm_kzalloc(dev, sizeof(*lc898219xi), GFP_KERNEL);
	if (!lc898219xi)
		return -ENOMEM;

	lc898219xi->regmap = devm_cci_regmap_init_i2c(client, 8);
	if (IS_ERR(lc898219xi->regmap))
		return dev_err_probe(dev, PTR_ERR(lc898219xi->regmap),
				     "failed to initialize CCI\n");

	/* Initialize subdev */
	v4l2_i2c_subdev_init(&lc898219xi->sd, client, &lc898219xi_ops);

	for (i = 0; i < ARRAY_SIZE(lc898219xi_supply_names); i++)
		lc898219xi->supplies[i].supply = lc898219xi_supply_names[i];

	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(lc898219xi_supply_names),
				      lc898219xi->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	ret = lc898219xi_power_on(lc898219xi);
	if (ret)
		return dev_err_probe(dev, ret, "power on failed\n");

	ret = lc898219xi_init_controls(lc898219xi);
	if (ret) {
		dev_err_probe(dev, ret, "failed to init v4l2 controls\n");
		goto err_free_handler;
	}

	/* Initialize subdev */
	lc898219xi->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;

	ret = media_entity_pads_init(&lc898219xi->sd.entity, 0, NULL);
	if (ret < 0) {
		dev_err_probe(dev, ret, "failed to init media entity pads\n");
		goto err_free_handler;
	}

	lc898219xi->sd.entity.function = MEDIA_ENT_F_LENS;

	/*
	 * Enable runtime PM. As the device has been powered manually, mark it
	 * as active, and increase the usage count without resuming the device.
	 */
	pm_runtime_set_active(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev(&lc898219xi->sd);
	if (ret < 0) {
		dev_err_probe(dev, ret, "failed to register V4L2 subdev\n");
		goto err_pm;
	}

	/*
	 * Finally, enable autosuspend and decrease the usage count. The device
	 * will get suspended after the autosuspend delay, turning the power
	 * off.
	 */
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_put_autosuspend(dev);

	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_put_noidle(dev);
	media_entity_cleanup(&lc898219xi->sd.entity);
err_free_handler:
	v4l2_ctrl_handler_free(&lc898219xi->ctrls);
	lc898219xi_power_off(lc898219xi);
	return ret;
}

static void lc898219xi_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct lc898219xi *lc898219xi = sd_to_lc898219xi(sd);
	struct device *dev = &client->dev;

	v4l2_async_unregister_subdev(&lc898219xi->sd);
	v4l2_ctrl_handler_free(&lc898219xi->ctrls);
	media_entity_cleanup(&lc898219xi->sd.entity);

	/*
	 * Disable runtime PM. In case runtime PM is disabled in the kernel,
	 * make sure to turn power off manually.
	 */
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		lc898219xi_power_off(lc898219xi);
	pm_runtime_set_suspended(dev);
}

static const struct of_device_id lc898219xi_of_table[] = {
	{ .compatible = "onnn,lc898219xi" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, lc898219xi_of_table);

static DEFINE_RUNTIME_DEV_PM_OPS(lc898219xi_pm_ops, lc898219xi_runtime_suspend,
				 lc898219xi_runtime_resume, NULL);

static struct i2c_driver lc898219xi_i2c_driver = {
	.driver = {
		.name = LC898219XI_NAME,
		.pm = pm_ptr(&lc898219xi_pm_ops),
		.of_match_table = lc898219xi_of_table,
	},
	.probe = lc898219xi_probe,
	.remove = lc898219xi_remove,
};
module_i2c_driver(lc898219xi_i2c_driver);

MODULE_AUTHOR("Frieder Hannenheim <git@fhannenheim.net>");
MODULE_DESCRIPTION("Onsemi LC898219XI VCM driver");
MODULE_LICENSE("GPL");
