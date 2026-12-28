// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung "SEC_TS" touch controller of the Galaxy S7 (herolte), an S6SA552.
 *
 * An older command set than the S6SY761's: one 8-byte event per read, other
 * command numbers. Commands and event layout from Samsung's GPL sec_ts driver.
 * The controller's firmware is never written.
 */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>

#define SEC_TS_SENSE_ON			0x40
#define SEC_TS_READ_DEVICE_ID		0x52
#define SEC_TS_READ_SUB_ID		0x53
#define SEC_TS_READ_BOOT_STATUS		0x55
#define SEC_TS_CLEAR_EVENT_STACK	0x60
#define SEC_TS_SET_TOUCHFUNCTION	0x63
#define SEC_TS_READ_ONE_EVENT		0x71

#define SEC_TS_BOOT_STATUS_APP		0x20
#define SEC_TS_FUNC_TOUCH		BIT(0)

#define SEC_TS_EVENT_SIZE		8
#define SEC_TS_MAX_EVENTS		32
#define SEC_TS_RETRIES			5
#define SEC_TS_MAX_FINGERS		10
#define SEC_TS_MAX_COORD		4095

/* byte 0 */
#define SEC_TS_EVENT_STATE		GENMASK(2, 0)
#define SEC_TS_EVENT_TYPE		GENMASK(5, 3)
#define SEC_TS_EVENT_ID			GENMASK(7, 6)
#define SEC_TS_ID_STATUS		0
#define SEC_TS_ID_COORD			1
/* byte 1 */
#define SEC_TS_EVENT_TID		GENMASK(3, 0)
/* byte 4 */
#define SEC_TS_EVENT_Y_LOW		GENMASK(3, 0)
#define SEC_TS_EVENT_X_LOW		GENMASK(7, 4)

#define SEC_TS_STATE_PRESS		1
#define SEC_TS_STATE_MOVE		2
#define SEC_TS_STATE_RELEASE		3

#define SEC_TS_TYPE_NORMAL		0
#define SEC_TS_TYPE_GLOVE		3
#define SEC_TS_TYPE_PALM		6

/* status events: byte 0, byte 1 */
#define SEC_TS_STATUS_ACK		1
#define SEC_TS_STATUS_ERR		2
#define SEC_TS_ACK_BOOT_COMPLETE	0x0c
#define SEC_TS_ERR_QUEUE_FULL		0x29

struct sec_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct touchscreen_properties prop;
	struct regulator_bulk_data supplies[2];
};

/* The controller does not acknowledge while it is busy: try again a bit later */
static int sec_ts_send(struct sec_ts *ts, const u8 *buf, int len)
{
	int i, ret;

	for (i = 0; i < SEC_TS_RETRIES; i++) {
		if (i)
			usleep_range(10000, 11000);
		ret = i2c_master_send(ts->client, buf, len);
		if (ret == len)
			return 0;
	}
	return ret < 0 ? ret : -EIO;
}

static int sec_ts_cmd(struct sec_ts *ts, u8 cmd)
{
	return sec_ts_send(ts, &cmd, 1);
}

static int sec_ts_read(struct sec_ts *ts, u8 cmd, u8 *buf, int len)
{
	int ret;

	/* two transfers with a pause, as Samsung does: no repeated start */
	ret = sec_ts_cmd(ts, cmd);
	if (ret)
		return ret;
	usleep_range(100, 200);
	ret = i2c_master_recv(ts->client, buf, len);
	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

static void sec_ts_release_all(struct sec_ts *ts)
{
	int i;

	for (i = 0; i < SEC_TS_MAX_FINGERS; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_inactive(ts->input);
	}
}

static void sec_ts_coord_event(struct sec_ts *ts, const u8 *ev)
{
	unsigned int state = FIELD_GET(SEC_TS_EVENT_STATE, ev[0]);
	unsigned int type = FIELD_GET(SEC_TS_EVENT_TYPE, ev[0]);
	unsigned int tid = FIELD_GET(SEC_TS_EVENT_TID, ev[1]);
	unsigned int x, y;

	if (!tid || tid > SEC_TS_MAX_FINGERS)
		return;
	if (type != SEC_TS_TYPE_NORMAL && type != SEC_TS_TYPE_GLOVE && type != SEC_TS_TYPE_PALM)
		return;

	input_mt_slot(ts->input, tid - 1);
	if (state == SEC_TS_STATE_RELEASE) {
		input_mt_report_slot_inactive(ts->input);
		return;
	}
	if (state != SEC_TS_STATE_PRESS && state != SEC_TS_STATE_MOVE)
		return;

	x = ev[2] << 4 | FIELD_GET(SEC_TS_EVENT_X_LOW, ev[4]);
	y = ev[3] << 4 | FIELD_GET(SEC_TS_EVENT_Y_LOW, ev[4]);
	input_mt_report_slot_state(ts->input,
				   type == SEC_TS_TYPE_PALM ? MT_TOOL_PALM : MT_TOOL_FINGER, true);
	touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
	input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, ev[6]);
	input_report_abs(ts->input, ABS_MT_TOUCH_MINOR, ev[7]);
}

static int sec_ts_sense_on(struct sec_ts *ts)
{
	static const u8 func[] = { SEC_TS_SET_TOUCHFUNCTION, SEC_TS_FUNC_TOUCH };
	int ret;

	ret = sec_ts_send(ts, func, sizeof(func));
	if (ret)
		return ret;
	return sec_ts_cmd(ts, SEC_TS_SENSE_ON);
}

static irqreturn_t sec_ts_irq(int irq, void *data)
{
	struct sec_ts *ts = data;
	u8 ev[SEC_TS_EVENT_SIZE];
	int i, ret;

	for (i = 0; i < SEC_TS_MAX_EVENTS; i++) {
		ret = sec_ts_read(ts, SEC_TS_READ_ONE_EVENT, ev, sizeof(ev));
		if (ret) {
			dev_err_ratelimited(&ts->client->dev, "cannot read an event: %d\n", ret);
			/* the line stays low while an event waits */
			msleep(20);
			break;
		}
		if (FIELD_GET(SEC_TS_EVENT_ID, ev[0]) == SEC_TS_ID_COORD) {
			sec_ts_coord_event(ts, ev);
			continue;
		}
		if (!ev[0] || FIELD_GET(SEC_TS_EVENT_ID, ev[0]) != SEC_TS_ID_STATUS)
			break;

		dev_dbg(&ts->client->dev, "status %8ph\n", ev);
		if (ev[0] == SEC_TS_STATUS_ACK && ev[1] == SEC_TS_ACK_BOOT_COMPLETE) {
			/* it restarted by itself */
			sec_ts_release_all(ts);
			sec_ts_sense_on(ts);
		} else if (ev[0] == SEC_TS_STATUS_ERR && ev[1] == SEC_TS_ERR_QUEUE_FULL) {
			sec_ts_release_all(ts);
		}
	}
	if (i == SEC_TS_MAX_EVENTS)
		sec_ts_cmd(ts, SEC_TS_CLEAR_EVENT_STACK);

	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;
}

static int sec_ts_power_on(struct sec_ts *ts)
{
	u8 status = 0;
	int ret, i;

	ret = regulator_bulk_enable(ARRAY_SIZE(ts->supplies), ts->supplies);
	if (ret)
		return ret;

	msleep(65);
	for (i = 0; i < 20; i++) {
		ret = sec_ts_read(ts, SEC_TS_READ_BOOT_STATUS, &status, 1);
		if (!ret && status == SEC_TS_BOOT_STATUS_APP)
			break;
		msleep(20);
	}
	if (!ret && status != SEC_TS_BOOT_STATUS_APP) {
		dev_err(&ts->client->dev, "not ready, boot status 0x%02x\n", status);
		ret = -ENODEV;
	}
	if (!ret)
		ret = sec_ts_sense_on(ts);
	if (ret)
		regulator_bulk_disable(ARRAY_SIZE(ts->supplies), ts->supplies);
	return ret;
}

static void sec_ts_power_off(void *data)
{
	struct sec_ts *ts = data;

	regulator_bulk_disable(ARRAY_SIZE(ts->supplies), ts->supplies);
}

static int sec_ts_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct sec_ts *ts;
	u8 id[3] = {}, sub[5] = {};
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	i2c_set_clientdata(client, ts);

	ts->supplies[0].supply = "vdd";
	ts->supplies[1].supply = "avdd";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ts->supplies), ts->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "no supplies\n");

	ret = sec_ts_power_on(ts);
	if (ret)
		return dev_err_probe(dev, ret, "cannot start the controller\n");
	ret = devm_add_action_or_reset(dev, sec_ts_power_off, ts);
	if (ret)
		return ret;

	if (!sec_ts_read(ts, SEC_TS_READ_DEVICE_ID, id, sizeof(id)) &&
	    !sec_ts_read(ts, SEC_TS_READ_SUB_ID, sub, sizeof(sub)))
		dev_info(dev, "device ID %3ph, sub ID %5ph\n", id, sub);

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;
	ts->input->name = "Samsung SEC_TS touchscreen";
	ts->input->id.bustype = BUS_I2C;
	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, SEC_TS_MAX_COORD, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, SEC_TS_MAX_COORD, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOOL_TYPE, 0, MT_TOOL_PALM, 0, 0);
	touchscreen_parse_properties(ts->input, true, &ts->prop);
	ret = input_mt_init_slots(ts->input, SEC_TS_MAX_FINGERS, INPUT_MT_DIRECT);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, client->irq, NULL, sec_ts_irq, IRQF_ONESHOT,
					"sec_ts", ts);
	if (ret)
		return dev_err_probe(dev, ret, "cannot get the interrupt\n");

	return input_register_device(ts->input);
}

static int sec_ts_suspend(struct device *dev)
{
	struct sec_ts *ts = dev_get_drvdata(dev);

	disable_irq(ts->client->irq);
	regulator_bulk_disable(ARRAY_SIZE(ts->supplies), ts->supplies);
	sec_ts_release_all(ts);
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return 0;
}

static int sec_ts_resume(struct device *dev)
{
	struct sec_ts *ts = dev_get_drvdata(dev);
	int ret = sec_ts_power_on(ts);

	if (ret) {
		dev_err(dev, "cannot restart the controller: %d\n", ret);
		/* keep the supply count balanced for the next suspend */
		return regulator_bulk_enable(ARRAY_SIZE(ts->supplies), ts->supplies) ?: ret;
	}
	enable_irq(ts->client->irq);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sec_ts_pm_ops, sec_ts_suspend, sec_ts_resume);

static const struct of_device_id sec_ts_of_match[] = {
	{ .compatible = "samsung,herolte-touchscreen" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_ts_of_match);

static struct i2c_driver sec_ts_driver = {
	.driver = {
		.name = "sec_ts_s7",
		.of_match_table = sec_ts_of_match,
		.pm = pm_sleep_ptr(&sec_ts_pm_ops),
	},
	.probe = sec_ts_probe,
};
module_i2c_driver(sec_ts_driver);

MODULE_DESCRIPTION("Samsung SEC_TS touchscreen driver (Galaxy S7)");
MODULE_LICENSE("GPL");
