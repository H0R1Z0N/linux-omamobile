// SPDX-License-Identifier: GPL-2.0
/*
 * Sony IMX363 image sensor driver, based on the IMX258 driver
 *
 * Copyright (C) 2018 Intel Corporation
 */

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define IMX363_REG_MODE_SELECT	CCI_REG8(0x0100)
#define IMX363_MODE_STANDBY		0x00
#define IMX363_MODE_STREAMING	0x01

#define IMX363_REG_RESET		CCI_REG8(0x0103)

/* Chip ID */
#define IMX363_REG_CHIP_ID		CCI_REG16(0x0016)
#define IMX363_CHIP_ID			0x0363

/* Frame length in lines */
#define IMX363_VTS_30FPS		3136
#define IMX363_VTS_30FPS_BIN		2308
#define IMX363_VTS_MAX			65525

/* HBLANK control - read only */
#define IMX363_PPL_DEFAULT		8832
#define IMX363_PPL_BIN			6000

/* Exposure control */
#define IMX363_REG_EXPOSURE		CCI_REG16(0x0202)
#define IMX363_EXPOSURE_OFFSET	10
#define IMX363_EXPOSURE_MIN		4
#define IMX363_EXPOSURE_STEP	1
#define IMX363_EXPOSURE_DEFAULT	0x640
#define IMX363_EXPOSURE_MAX		(IMX363_VTS_MAX - IMX363_EXPOSURE_OFFSET)

/* Analog gain control */
#define IMX363_REG_ANALOG_GAIN	CCI_REG16(0x0204)
#define IMX363_ANA_GAIN_MIN		0
#define IMX363_ANA_GAIN_MAX		480
#define IMX363_ANA_GAIN_STEP	1
#define IMX363_ANA_GAIN_DEFAULT	0x0

/* Digital gain control */
#define IMX363_REG_GR_DIGITAL_GAIN	CCI_REG16(0x020e)
#define IMX363_REG_R_DIGITAL_GAIN	CCI_REG16(0x0210)
#define IMX363_REG_B_DIGITAL_GAIN	CCI_REG16(0x0212)
#define IMX363_REG_GB_DIGITAL_GAIN	CCI_REG16(0x0214)
#define IMX363_DGTL_GAIN_MIN		0
#define IMX363_DGTL_GAIN_MAX		4095
#define IMX363_DGTL_GAIN_DEFAULT	1024
#define IMX363_DGTL_GAIN_STEP		1

#define IMX363_CLK_BLANK_STOP		CCI_REG8(0x4040)

/* Orientation */
#define REG_MIRROR_FLIP_CONTROL		CCI_REG8(0x0101)
#define REG_CONFIG_MIRROR_HFLIP		0x01
#define REG_CONFIG_MIRROR_VFLIP		0x02

/* IMX363 native and active pixel array size. */
#define IMX363_NATIVE_WIDTH			4048U
#define IMX363_NATIVE_HEIGHT		3168U
#define IMX363_PIXEL_ARRAY_LEFT		8U
#define IMX363_PIXEL_ARRAY_TOP		24U
#define IMX363_PIXEL_ARRAY_WIDTH	4032U
#define IMX363_PIXEL_ARRAY_HEIGHT	3024U

/* Clock input in MHz, 8.8 fixed point */
#define IMX363_REG_EXCK_FREQ		CCI_REG16(0x0136)
#define IMX363_REG_FRM_LENGTH_LINES	CCI_REG16(0x0340)

#define IMX363_XCLK_FREQ		24000000
#define IMX363_DATA_LANES		4

struct imx363_reg_list {
	u32 num_of_regs;
	const struct cci_reg_sequence *regs;
};

/* Resolution and everything that goes with it */
struct imx363_mode {
	/* Frame width */
	u32 width;
	/* Frame height */
	u32 height;

	/* V-timing */
	u32 vts_def;
	u32 vts_min;

	/* Pixels per line, with the blanking */
	u32 pixels_per_line;
	u32 pixel_rate;

	/* Index into link_freq_menu_items */
	u32 link_freq_index;
	/* Default register values */
	struct imx363_reg_list reg_list;

	/* Analog crop rectangle */
	struct v4l2_rect crop;
};

static const struct cci_reg_sequence mode_common_regs[] = {
	{ IMX363_REG_EXCK_FREQ, 0x1800 },
	{ CCI_REG8(0x0136), 0x18 },
	{ CCI_REG8(0x0137), 0x00 },
	{ CCI_REG8(0x31a3), 0x00 },
	{ CCI_REG8(0x64d4), 0x01 },
	{ CCI_REG8(0x64d5), 0xaa },
	{ CCI_REG8(0x64d6), 0x01 },
	{ CCI_REG8(0x64d7), 0xa9 },
	{ CCI_REG8(0x64d8), 0x01 },
	{ CCI_REG8(0x64d9), 0xa5 },
	{ CCI_REG8(0x64da), 0x01 },
	{ CCI_REG8(0x64db), 0xa1 },
	{ CCI_REG8(0x720a), 0x24 },
	{ CCI_REG8(0x720b), 0x89 },
	{ CCI_REG8(0x720c), 0x85 },
	{ CCI_REG8(0x720d), 0xa1 },
	{ CCI_REG8(0x720e), 0x6e },
	{ CCI_REG8(0x729c), 0x59 },
	{ CCI_REG8(0x817c), 0xff },
	{ CCI_REG8(0x817d), 0x80 },
	{ CCI_REG8(0x9348), 0x96 },
	{ CCI_REG8(0x934b), 0x8c },
	{ CCI_REG8(0x934c), 0x82 },
	{ CCI_REG8(0x9353), 0xaa },
	{ CCI_REG8(0x9354), 0xaa },
	{ CCI_REG8(0x4073), 0x30 },
};

/*
 * Full size.
 * Pixel array: 24 MHz / 4 * 210 / (2 * 3) * 4 = 840 Mpix/s
 * Link: 24 MHz / 4 * 223 = 1338 Mbit/s per lane
 */
static const struct cci_reg_sequence mode_4032x3024_regs[] = {
	{ CCI_REG8(0x0112), 0x0a },
	{ CCI_REG8(0x0113), 0x0a },
	{ CCI_REG8(0x0114), 0x03 },
	{ CCI_REG8(0x0220), 0x00 },
	{ CCI_REG8(0x0221), 0x11 },
	{ CCI_REG8(0x0340), 0x0c },
	{ CCI_REG8(0x0341), 0x62 },
	{ CCI_REG8(0x0342), 0x22 },
	{ CCI_REG8(0x0343), 0x80 },
	{ CCI_REG8(0x0381), 0x01 },
	{ CCI_REG8(0x0383), 0x01 },
	{ CCI_REG8(0x0385), 0x01 },
	{ CCI_REG8(0x0387), 0x01 },
	{ CCI_REG8(0x0900), 0x00 },
	{ CCI_REG8(0x0901), 0x11 },
	{ CCI_REG8(0x30f4), 0x02 },
	{ CCI_REG8(0x30f5), 0x80 },
	{ CCI_REG8(0x30f6), 0x00 },
	{ CCI_REG8(0x30f7), 0xc8 },
	{ CCI_REG8(0x31a0), 0x00 },
	{ CCI_REG8(0x31a5), 0x00 },
	{ CCI_REG8(0x31a6), 0x00 },
	{ CCI_REG8(0x560f), 0xbe },
	{ CCI_REG8(0x5856), 0x08 },
	{ CCI_REG8(0x58d0), 0x10 },
	{ CCI_REG8(0x734a), 0x01 },
	{ CCI_REG8(0x734f), 0x2b },
	{ CCI_REG8(0x7441), 0x55 },
	{ CCI_REG8(0x7914), 0x03 },
	{ CCI_REG8(0x7928), 0x04 },
	{ CCI_REG8(0x7929), 0x04 },
	{ CCI_REG8(0x793f), 0x03 },
	{ CCI_REG8(0xbc7b), 0x18 },
	{ CCI_REG8(0x0344), 0x00 },
	{ CCI_REG8(0x0345), 0x00 },
	{ CCI_REG8(0x0346), 0x00 },
	{ CCI_REG8(0x0347), 0x00 },
	{ CCI_REG8(0x0348), 0x0f },
	{ CCI_REG8(0x0349), 0xbf },
	{ CCI_REG8(0x034a), 0x0b },
	{ CCI_REG8(0x034b), 0xcf },
	{ CCI_REG8(0x034c), 0x0f },
	{ CCI_REG8(0x034d), 0xc0 },
	{ CCI_REG8(0x034e), 0x0b },
	{ CCI_REG8(0x034f), 0xd0 },
	{ CCI_REG8(0x0408), 0x00 },
	{ CCI_REG8(0x0409), 0x00 },
	{ CCI_REG8(0x040a), 0x00 },
	{ CCI_REG8(0x040b), 0x00 },
	{ CCI_REG8(0x040c), 0x0f },
	{ CCI_REG8(0x040d), 0xc0 },
	{ CCI_REG8(0x040e), 0x0b },
	{ CCI_REG8(0x040f), 0xd0 },
	{ CCI_REG8(0x0301), 0x03 },
	{ CCI_REG8(0x0303), 0x02 },
	{ CCI_REG8(0x0305), 0x04 },
	{ CCI_REG8(0x0306), 0x00 },
	{ CCI_REG8(0x0307), 0xd2 },
	{ CCI_REG8(0x0309), 0x0a },
	{ CCI_REG8(0x030b), 0x01 },
	{ CCI_REG8(0x030d), 0x04 },
	{ CCI_REG8(0x030e), 0x00 },
	{ CCI_REG8(0x030f), 0xdf },
	{ CCI_REG8(0x0310), 0x01 },
	{ CCI_REG8(0x0202), 0x0c },
	{ CCI_REG8(0x0203), 0x52 },
	{ CCI_REG8(0x0224), 0x06 },
	{ CCI_REG8(0x0225), 0x29 },
	{ CCI_REG8(0x0204), 0x00 },
	{ CCI_REG8(0x0205), 0x00 },
	{ CCI_REG8(0x0216), 0x00 },
	{ CCI_REG8(0x0217), 0x00 },
	{ CCI_REG8(0x020e), 0x01 },
	{ CCI_REG8(0x020f), 0x00 },
	{ CCI_REG8(0x0226), 0x01 },
	{ CCI_REG8(0x0227), 0x00 },
};

/*
 * 2x2 binned, cropped so that a line is a multiple of 16 bytes, which camss
 * needs. This is the full size table above with the standard registers changed
 * for binning, output size, digital crop, line length and frame length, and
 * with half the pixel clock, which gives less noise. The link and the registers
 * above 0x3000 are the same.
 * Pixel array: 24 MHz / 4 * 105 / (2 * 3) * 4 = 420 Mpix/s
 */
static const struct cci_reg_sequence mode_1984x1488_regs[] = {
	{ CCI_REG8(0x0112), 0x0a },
	{ CCI_REG8(0x0113), 0x0a },
	{ CCI_REG8(0x0114), 0x03 },
	{ CCI_REG8(0x0220), 0x00 },
	{ CCI_REG8(0x0221), 0x11 },
	{ CCI_REG8(0x0340), 0x09 },
	{ CCI_REG8(0x0341), 0x04 },
	{ CCI_REG8(0x0342), 0x17 },
	{ CCI_REG8(0x0343), 0x70 },
	{ CCI_REG8(0x0381), 0x01 },
	{ CCI_REG8(0x0383), 0x01 },
	{ CCI_REG8(0x0385), 0x01 },
	{ CCI_REG8(0x0387), 0x01 },
	{ CCI_REG8(0x0900), 0x01 },
	{ CCI_REG8(0x0901), 0x22 },
	{ CCI_REG8(0x30f4), 0x02 },
	{ CCI_REG8(0x30f5), 0x80 },
	{ CCI_REG8(0x30f6), 0x00 },
	{ CCI_REG8(0x30f7), 0xc8 },
	{ CCI_REG8(0x31a0), 0x00 },
	{ CCI_REG8(0x31a5), 0x00 },
	{ CCI_REG8(0x31a6), 0x00 },
	{ CCI_REG8(0x560f), 0xbe },
	{ CCI_REG8(0x5856), 0x08 },
	{ CCI_REG8(0x58d0), 0x10 },
	{ CCI_REG8(0x734a), 0x01 },
	{ CCI_REG8(0x734f), 0x2b },
	{ CCI_REG8(0x7441), 0x55 },
	{ CCI_REG8(0x7914), 0x03 },
	{ CCI_REG8(0x7928), 0x04 },
	{ CCI_REG8(0x7929), 0x04 },
	{ CCI_REG8(0x793f), 0x03 },
	{ CCI_REG8(0xbc7b), 0x18 },
	{ CCI_REG8(0x0344), 0x00 },
	{ CCI_REG8(0x0345), 0x00 },
	{ CCI_REG8(0x0346), 0x00 },
	{ CCI_REG8(0x0347), 0x00 },
	{ CCI_REG8(0x0348), 0x0f },
	{ CCI_REG8(0x0349), 0xbf },
	{ CCI_REG8(0x034a), 0x0b },
	{ CCI_REG8(0x034b), 0xcf },
	{ CCI_REG8(0x034c), 0x07 },
	{ CCI_REG8(0x034d), 0xc0 },
	{ CCI_REG8(0x034e), 0x05 },
	{ CCI_REG8(0x034f), 0xd0 },
	{ CCI_REG8(0x0408), 0x00 },
	{ CCI_REG8(0x0409), 0x10 },
	{ CCI_REG8(0x040a), 0x00 },
	{ CCI_REG8(0x040b), 0x0c },
	{ CCI_REG8(0x040c), 0x07 },
	{ CCI_REG8(0x040d), 0xc0 },
	{ CCI_REG8(0x040e), 0x05 },
	{ CCI_REG8(0x040f), 0xd0 },
	{ CCI_REG8(0x0301), 0x03 },
	{ CCI_REG8(0x0303), 0x02 },
	{ CCI_REG8(0x0305), 0x04 },
	{ CCI_REG8(0x0306), 0x00 },
	{ CCI_REG8(0x0307), 0x69 },
	{ CCI_REG8(0x0309), 0x0a },
	{ CCI_REG8(0x030b), 0x01 },
	{ CCI_REG8(0x030d), 0x04 },
	{ CCI_REG8(0x030e), 0x00 },
	{ CCI_REG8(0x030f), 0xdf },
	{ CCI_REG8(0x0310), 0x01 },
	{ CCI_REG8(0x0202), 0x0c },
	{ CCI_REG8(0x0203), 0x52 },
	{ CCI_REG8(0x0224), 0x06 },
	{ CCI_REG8(0x0225), 0x29 },
	{ CCI_REG8(0x0204), 0x00 },
	{ CCI_REG8(0x0205), 0x00 },
	{ CCI_REG8(0x0216), 0x00 },
	{ CCI_REG8(0x0217), 0x00 },
	{ CCI_REG8(0x020e), 0x01 },
	{ CCI_REG8(0x020f), 0x00 },
	{ CCI_REG8(0x0226), 0x01 },
	{ CCI_REG8(0x0227), 0x00 },
};

/*
 * The supported formats.
 * This table MUST contain 4 entries per format, to cover the various flip
 * combinations in the order
 * - no flip
 * - h flip
 * - v flip
 * - h&v flips
 */
static const u32 codes[] = {
	/* 10-bit modes. */
	MEDIA_BUS_FMT_SRGGB10_1X10,
	MEDIA_BUS_FMT_SGRBG10_1X10,
	MEDIA_BUS_FMT_SGBRG10_1X10,
	MEDIA_BUS_FMT_SBGGR10_1X10
};

/* regulator supplies */
static const char * const imx363_supply_name[] = {
	/* Supplies can be enabled in any order */
	"vana",  /* Analog (2.8V) supply */
	"vdig",  /* Digital Core (1.2V) supply */
	"vif",  /* IF (1.8V) supply */
};

#define IMX363_NUM_SUPPLIES ARRAY_SIZE(imx363_supply_name)

enum {
	IMX363_LINK_FREQ_1338MBPS,
};

static const s64 link_freq_menu_items[] = {
	[IMX363_LINK_FREQ_1338MBPS] = 669000000ULL,
};

/* Mode configs */
static const struct imx363_mode supported_modes[] = {
	{
		.width = 4032,
		.height = 3024,
		.vts_def = IMX363_VTS_30FPS,
		.vts_min = IMX363_VTS_30FPS,
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(mode_4032x3024_regs),
			.regs = mode_4032x3024_regs,
		},
		.pixels_per_line = IMX363_PPL_DEFAULT,
		.pixel_rate = 840000000,
		.link_freq_index = IMX363_LINK_FREQ_1338MBPS,
		.crop = {
			.left = IMX363_PIXEL_ARRAY_LEFT,
			.top = IMX363_PIXEL_ARRAY_TOP,
			.width = IMX363_PIXEL_ARRAY_WIDTH,
			.height = IMX363_PIXEL_ARRAY_HEIGHT,
		},
	},
	{
		.width = 1984,
		.height = 1488,
		.vts_def = IMX363_VTS_30FPS_BIN,
		.vts_min = IMX363_VTS_30FPS_BIN,
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(mode_1984x1488_regs),
			.regs = mode_1984x1488_regs,
		},
		.pixels_per_line = IMX363_PPL_BIN,
		.pixel_rate = 420000000,
		.link_freq_index = IMX363_LINK_FREQ_1338MBPS,
		.crop = {
			.left = IMX363_PIXEL_ARRAY_LEFT + 32,
			.top = IMX363_PIXEL_ARRAY_TOP + 24,
			.width = 1984 * 2,
			.height = 1488 * 2,
		},
	},
};

struct imx363 {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct regmap *regmap;

	struct v4l2_ctrl_handler ctrl_handler;
	/* V4L2 Controls */
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *hflip;
	struct v4l2_ctrl *vflip;

	/* Current mode */
	const struct imx363_mode *cur_mode;

	unsigned int csi2_flags;

	struct gpio_desc *reset_gpio;

	/*
	 * Mutex for serialized access:
	 * Protect sensor module set pad format and start/stop streaming safely.
	 */
	struct mutex mutex;

	struct clk *clk;
	struct regulator_bulk_data supplies[IMX363_NUM_SUPPLIES];
};

static inline struct imx363 *to_imx363(struct v4l2_subdev *_sd)
{
	return container_of(_sd, struct imx363, sd);
}

/* Get bayer order based on flip setting. */
static u32 imx363_get_format_code(const struct imx363 *imx363)
{
	unsigned int i;

	lockdep_assert_held(&imx363->mutex);

	i = (imx363->vflip->val ? 2 : 0) |
	    (imx363->hflip->val ? 1 : 0);

	return codes[i];
}

/* Open sub-device */
static int imx363_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct imx363 *imx363 = to_imx363(sd);
	struct v4l2_mbus_framefmt *try_fmt =
		v4l2_subdev_state_get_format(fh->state, 0);
	struct v4l2_rect *try_crop;

	/* Initialize try_fmt */
	try_fmt->width = supported_modes[0].width;
	try_fmt->height = supported_modes[0].height;
	try_fmt->code = imx363_get_format_code(imx363);
	try_fmt->field = V4L2_FIELD_NONE;

	/* Initialize try_crop */
	try_crop = v4l2_subdev_state_get_crop(fh->state, 0);
	try_crop->left = IMX363_PIXEL_ARRAY_LEFT;
	try_crop->top = IMX363_PIXEL_ARRAY_TOP;
	try_crop->width = IMX363_PIXEL_ARRAY_WIDTH;
	try_crop->height = IMX363_PIXEL_ARRAY_HEIGHT;

	return 0;
}

static int imx363_update_digital_gain(struct imx363 *imx363, u32 val)
{
	int ret = 0;

	cci_write(imx363->regmap, IMX363_REG_GR_DIGITAL_GAIN, val, &ret);
	cci_write(imx363->regmap, IMX363_REG_GB_DIGITAL_GAIN, val, &ret);
	cci_write(imx363->regmap, IMX363_REG_R_DIGITAL_GAIN, val, &ret);
	cci_write(imx363->regmap, IMX363_REG_B_DIGITAL_GAIN, val, &ret);

	return ret;
}

static void imx363_adjust_exposure_range(struct imx363 *imx363)
{
	int exposure_max, exposure_def;

	/* Honour the VBLANK limits when setting exposure. */
	exposure_max = imx363->cur_mode->height + imx363->vblank->val -
		       IMX363_EXPOSURE_OFFSET;
	exposure_def = min(exposure_max, imx363->exposure->val);
	__v4l2_ctrl_modify_range(imx363->exposure, imx363->exposure->minimum,
				 exposure_max, imx363->exposure->step,
				 exposure_def);
}

static int imx363_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx363 *imx363 =
		container_of(ctrl->handler, struct imx363, ctrl_handler);
	struct i2c_client *client = v4l2_get_subdevdata(&imx363->sd);
	int ret = 0;

	/*
	 * The VBLANK control may change the limits of usable exposure, so check
	 * and adjust if necessary.
	 */
	if (ctrl->id == V4L2_CID_VBLANK)
		imx363_adjust_exposure_range(imx363);

	/*
	 * Applying V4L2 control value only happens
	 * when power is up for streaming
	 */
	if (pm_runtime_get_if_in_use(&client->dev) == 0)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(imx363->regmap, IMX363_REG_ANALOG_GAIN,
				ctrl->val, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = cci_write(imx363->regmap, IMX363_REG_EXPOSURE,
				ctrl->val, NULL);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = imx363_update_digital_gain(imx363, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = cci_write(imx363->regmap, IMX363_REG_FRM_LENGTH_LINES,
				imx363->cur_mode->height + ctrl->val, NULL);
		break;
	case V4L2_CID_VFLIP:
	case V4L2_CID_HFLIP:
		ret = cci_write(imx363->regmap, REG_MIRROR_FLIP_CONTROL,
				(imx363->hflip->val ?
				 REG_CONFIG_MIRROR_HFLIP : 0) |
				(imx363->vflip->val ?
				 REG_CONFIG_MIRROR_VFLIP : 0),
				NULL);
		break;
	default:
		dev_info(&client->dev,
			 "ctrl(id:0x%x,val:0x%x) is not handled\n",
			 ctrl->id, ctrl->val);
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(&client->dev);

	return ret;
}

static const struct v4l2_ctrl_ops imx363_ctrl_ops = {
	.s_ctrl = imx363_set_ctrl,
};

static int imx363_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	struct imx363 *imx363 = to_imx363(sd);

	/* Only one bayer format (10 bit) is supported */
	if (code->index > 0)
		return -EINVAL;

	code->code = imx363_get_format_code(imx363);

	return 0;
}

static int imx363_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	struct imx363 *imx363 = to_imx363(sd);

	if (fse->index >= ARRAY_SIZE(supported_modes))
		return -EINVAL;

	if (fse->code != imx363_get_format_code(imx363))
		return -EINVAL;

	fse->min_width = supported_modes[fse->index].width;
	fse->max_width = fse->min_width;
	fse->min_height = supported_modes[fse->index].height;
	fse->max_height = fse->min_height;

	return 0;
}

static void imx363_update_pad_format(struct imx363 *imx363,
				     const struct imx363_mode *mode,
				     struct v4l2_subdev_format *fmt)
{
	fmt->format.width = mode->width;
	fmt->format.height = mode->height;
	fmt->format.code = imx363_get_format_code(imx363);
	fmt->format.field = V4L2_FIELD_NONE;
}

static int __imx363_get_pad_format(struct imx363 *imx363,
				   struct v4l2_subdev_state *sd_state,
				   struct v4l2_subdev_format *fmt)
{
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		fmt->format = *v4l2_subdev_state_get_format(sd_state,
							    fmt->pad);
	else
		imx363_update_pad_format(imx363, imx363->cur_mode, fmt);

	return 0;
}

static int imx363_get_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx363 *imx363 = to_imx363(sd);
	int ret;

	mutex_lock(&imx363->mutex);
	ret = __imx363_get_pad_format(imx363, sd_state, fmt);
	mutex_unlock(&imx363->mutex);

	return ret;
}

static int imx363_set_pad_format(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_format *fmt)
{
	struct imx363 *imx363 = to_imx363(sd);
	struct v4l2_mbus_framefmt *framefmt;
	const struct imx363_mode *mode;
	s32 vblank_def;
	s32 vblank_min;
	s64 h_blank;

	mutex_lock(&imx363->mutex);

	fmt->format.code = imx363_get_format_code(imx363);

	mode = v4l2_find_nearest_size(supported_modes,
				      ARRAY_SIZE(supported_modes),
				      width, height, fmt->format.width,
				      fmt->format.height);
	imx363_update_pad_format(imx363, mode, fmt);
	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		framefmt = v4l2_subdev_state_get_format(sd_state, fmt->pad);
		*framefmt = fmt->format;
	} else {
		imx363->cur_mode = mode;
		__v4l2_ctrl_s_ctrl(imx363->link_freq, mode->link_freq_index);

		__v4l2_ctrl_modify_range(imx363->pixel_rate, mode->pixel_rate,
					 mode->pixel_rate, 1, mode->pixel_rate);

		/* Update limits and set FPS to default */
		vblank_def = imx363->cur_mode->vts_def -
			     imx363->cur_mode->height;
		vblank_min = imx363->cur_mode->vts_min -
			     imx363->cur_mode->height;
		__v4l2_ctrl_modify_range(imx363->vblank, vblank_min,
					 IMX363_VTS_MAX - imx363->cur_mode->height, 1,
					 vblank_def);
		__v4l2_ctrl_s_ctrl(imx363->vblank, vblank_def);
		h_blank = mode->pixels_per_line - mode->width;
		__v4l2_ctrl_modify_range(imx363->hblank, h_blank,
					 h_blank, 1, h_blank);
	}

	mutex_unlock(&imx363->mutex);

	return 0;
}

static const struct v4l2_rect *
__imx363_get_pad_crop(struct imx363 *imx363,
		      struct v4l2_subdev_state *sd_state,
		      unsigned int pad, enum v4l2_subdev_format_whence which)
{
	switch (which) {
	case V4L2_SUBDEV_FORMAT_TRY:
		return v4l2_subdev_state_get_crop(sd_state, pad);
	case V4L2_SUBDEV_FORMAT_ACTIVE:
		return &imx363->cur_mode->crop;
	}

	return NULL;
}

static int imx363_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *sd_state,
				struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP: {
		struct imx363 *imx363 = to_imx363(sd);

		mutex_lock(&imx363->mutex);
		sel->r = *__imx363_get_pad_crop(imx363, sd_state, sel->pad,
						sel->which);
		mutex_unlock(&imx363->mutex);

		return 0;
	}

	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = IMX363_NATIVE_WIDTH;
		sel->r.height = IMX363_NATIVE_HEIGHT;

		return 0;

	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r.left = IMX363_PIXEL_ARRAY_LEFT;
		sel->r.top = IMX363_PIXEL_ARRAY_TOP;
		sel->r.width = IMX363_PIXEL_ARRAY_WIDTH;
		sel->r.height = IMX363_PIXEL_ARRAY_HEIGHT;

		return 0;
	}

	return -EINVAL;
}

/* Start streaming */
static int imx363_start_streaming(struct imx363 *imx363)
{
	struct i2c_client *client = v4l2_get_subdevdata(&imx363->sd);
	const struct imx363_reg_list *reg_list;
	int ret;

	ret = cci_write(imx363->regmap, IMX363_REG_RESET, 0x01, NULL);
	if (ret) {
		dev_err(&client->dev, "%s failed to reset sensor\n", __func__);
		return ret;
	}

	/* 12ms is required from poweron to standby */
	fsleep(12000);

	ret = cci_multi_reg_write(imx363->regmap, mode_common_regs,
				  ARRAY_SIZE(mode_common_regs), NULL);
	if (ret) {
		dev_err(&client->dev, "%s failed to set common regs\n", __func__);
		return ret;
	}

	ret = cci_write(imx363->regmap, IMX363_CLK_BLANK_STOP,
			!!(imx363->csi2_flags & V4L2_MBUS_CSI2_NONCONTINUOUS_CLOCK),
			NULL);
	if (ret) {
		dev_err(&client->dev, "%s failed to set clock lane mode\n", __func__);
		return ret;
	}

	/* Apply default values of current mode */
	reg_list = &imx363->cur_mode->reg_list;
	ret = cci_multi_reg_write(imx363->regmap, reg_list->regs, reg_list->num_of_regs, NULL);
	if (ret) {
		dev_err(&client->dev, "%s failed to set mode\n", __func__);
		return ret;
	}

	/* Apply customized values from user */
	ret = __v4l2_ctrl_handler_setup(imx363->sd.ctrl_handler);
	if (ret)
		return ret;

	/* set stream on register */
	return cci_write(imx363->regmap, IMX363_REG_MODE_SELECT,
			 IMX363_MODE_STREAMING, NULL);
}

/* Stop streaming */
static int imx363_stop_streaming(struct imx363 *imx363)
{
	struct i2c_client *client = v4l2_get_subdevdata(&imx363->sd);
	int ret;

	/* set stream off register */
	ret = cci_write(imx363->regmap, IMX363_REG_MODE_SELECT,
			IMX363_MODE_STANDBY, NULL);
	if (ret)
		dev_err(&client->dev, "%s failed to set stream\n", __func__);

	/*
	 * Return success even if it was an error, as there is nothing the
	 * caller can do about it.
	 */
	return 0;
}

static int imx363_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx363 *imx363 = to_imx363(sd);
	int ret;

	ret = regulator_bulk_enable(IMX363_NUM_SUPPLIES,
				    imx363->supplies);
	if (ret) {
		dev_err(dev, "%s: failed to enable regulators\n",
			__func__);
		return ret;
	}

	usleep_range(400, 600);

	gpiod_set_value_cansleep(imx363->reset_gpio, 0);

	ret = clk_prepare_enable(imx363->clk);
	if (ret) {
		dev_err(dev, "failed to enable clock\n");
		gpiod_set_value_cansleep(imx363->reset_gpio, 1);
		regulator_bulk_disable(IMX363_NUM_SUPPLIES, imx363->supplies);
		return ret;
	}

	usleep_range(1000, 1200);

	return 0;
}

static int imx363_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct imx363 *imx363 = to_imx363(sd);

	clk_disable_unprepare(imx363->clk);

	gpiod_set_value_cansleep(imx363->reset_gpio, 1);

	regulator_bulk_disable(IMX363_NUM_SUPPLIES, imx363->supplies);

	return 0;
}

static int imx363_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct imx363 *imx363 = to_imx363(sd);
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	int ret = 0;

	mutex_lock(&imx363->mutex);

	if (enable) {
		ret = pm_runtime_resume_and_get(&client->dev);
		if (ret < 0)
			goto err_unlock;

		/*
		 * Apply default & customized values
		 * and then start streaming.
		 */
		ret = imx363_start_streaming(imx363);
		if (ret)
			goto err_rpm_put;
	} else {
		imx363_stop_streaming(imx363);
		pm_runtime_put(&client->dev);
	}

	mutex_unlock(&imx363->mutex);

	return ret;

err_rpm_put:
	pm_runtime_put(&client->dev);
err_unlock:
	mutex_unlock(&imx363->mutex);

	return ret;
}

/* Verify chip ID */
static int imx363_identify_module(struct imx363 *imx363)
{
	struct i2c_client *client = v4l2_get_subdevdata(&imx363->sd);
	int ret;
	u64 val;

	ret = cci_read(imx363->regmap, IMX363_REG_CHIP_ID,
		       &val, NULL);
	if (ret) {
		dev_err(&client->dev, "failed to read chip id %x\n",
			IMX363_CHIP_ID);
		return ret;
	}

	if (val != IMX363_CHIP_ID) {
		dev_err(&client->dev, "chip id mismatch: %x!=%llx\n",
			IMX363_CHIP_ID, val);
		return -EIO;
	}

	return 0;
}

static const struct v4l2_subdev_video_ops imx363_video_ops = {
	.s_stream = imx363_set_stream,
};

static const struct v4l2_subdev_pad_ops imx363_pad_ops = {
	.enum_mbus_code = imx363_enum_mbus_code,
	.get_fmt = imx363_get_pad_format,
	.set_fmt = imx363_set_pad_format,
	.enum_frame_size = imx363_enum_frame_size,
	.get_selection = imx363_get_selection,
};

static const struct v4l2_subdev_ops imx363_subdev_ops = {
	.video = &imx363_video_ops,
	.pad = &imx363_pad_ops,
};

static const struct v4l2_subdev_internal_ops imx363_internal_ops = {
	.open = imx363_open,
};

/* Initialize control handlers */
static int imx363_init_controls(struct imx363 *imx363)
{
	struct i2c_client *client = v4l2_get_subdevdata(&imx363->sd);
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *ctrl_hdlr;
	s64 vblank_def;
	s64 vblank_min;
	s64 hblank;
	int ret;

	ctrl_hdlr = &imx363->ctrl_handler;
	ret = v4l2_ctrl_handler_init(ctrl_hdlr, 11);
	if (ret)
		return ret;

	mutex_init(&imx363->mutex);
	ctrl_hdlr->lock = &imx363->mutex;
	imx363->link_freq =
		v4l2_ctrl_new_int_menu(ctrl_hdlr, &imx363_ctrl_ops,
				       V4L2_CID_LINK_FREQ,
				       ARRAY_SIZE(link_freq_menu_items) - 1,
				       imx363->cur_mode->link_freq_index,
				       link_freq_menu_items);
	if (imx363->link_freq)
		imx363->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx363->hflip = v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops,
					  V4L2_CID_HFLIP, 0, 1, 1, 1);
	if (imx363->hflip)
		imx363->hflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;

	imx363->vflip = v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops,
					  V4L2_CID_VFLIP, 0, 1, 1, 1);
	if (imx363->vflip)
		imx363->vflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;

	/* By default, PIXEL_RATE is read only */
	imx363->pixel_rate =
		v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops,
				  V4L2_CID_PIXEL_RATE,
				  imx363->cur_mode->pixel_rate,
				  imx363->cur_mode->pixel_rate, 1,
				  imx363->cur_mode->pixel_rate);

	vblank_def = imx363->cur_mode->vts_def - imx363->cur_mode->height;
	vblank_min = imx363->cur_mode->vts_min - imx363->cur_mode->height;
	imx363->vblank =
		v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops,
				  V4L2_CID_VBLANK, vblank_min,
				  IMX363_VTS_MAX - imx363->cur_mode->height, 1,
				  vblank_def);

	hblank = imx363->cur_mode->pixels_per_line - imx363->cur_mode->width;
	imx363->hblank = v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops,
					   V4L2_CID_HBLANK, hblank, hblank, 1,
					   hblank);
	if (imx363->hblank)
		imx363->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	imx363->exposure = v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     IMX363_EXPOSURE_MIN,
					     IMX363_EXPOSURE_MAX,
					     IMX363_EXPOSURE_STEP,
					     IMX363_EXPOSURE_DEFAULT);

	v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  IMX363_ANA_GAIN_MIN, IMX363_ANA_GAIN_MAX,
			  IMX363_ANA_GAIN_STEP, IMX363_ANA_GAIN_DEFAULT);

	v4l2_ctrl_new_std(ctrl_hdlr, &imx363_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  IMX363_DGTL_GAIN_MIN, IMX363_DGTL_GAIN_MAX,
			  IMX363_DGTL_GAIN_STEP, IMX363_DGTL_GAIN_DEFAULT);

	if (ctrl_hdlr->error) {
		ret = ctrl_hdlr->error;
		dev_err(&client->dev, "%s control init failed (%d)\n",
			__func__, ret);
		goto error;
	}

	ret = v4l2_fwnode_device_parse(&client->dev, &props);
	if (ret)
		goto error;

	ret = v4l2_ctrl_new_fwnode_properties(ctrl_hdlr, &imx363_ctrl_ops,
					      &props);
	if (ret)
		goto error;

	imx363->sd.ctrl_handler = ctrl_hdlr;

	return 0;

error:
	v4l2_ctrl_handler_free(ctrl_hdlr);
	mutex_destroy(&imx363->mutex);

	return ret;
}

static void imx363_free_controls(struct imx363 *imx363)
{
	v4l2_ctrl_handler_free(imx363->sd.ctrl_handler);
	mutex_destroy(&imx363->mutex);
}

static int imx363_get_regulators(struct imx363 *imx363,
				 struct i2c_client *client)
{
	unsigned int i;

	for (i = 0; i < IMX363_NUM_SUPPLIES; i++)
		imx363->supplies[i].supply = imx363_supply_name[i];

	return devm_regulator_bulk_get(&client->dev, IMX363_NUM_SUPPLIES,
				       imx363->supplies);
}

static void imx363_unlink_lens(void *link)
{
	device_link_del(link);
}

/* The lens moves back when it loses power: keep it on while the sensor is. */
static int imx363_link_lens(struct i2c_client *client)
{
	struct device_node *np;
	struct device_link *link;
	struct i2c_client *lens;

	np = of_parse_phandle(client->dev.of_node, "lens-focus", 0);
	if (!np)
		return 0;

	if (!of_device_is_available(np)) {
		of_node_put(np);
		return 0;
	}

	/* On the same bus, the lens device can be created after the sensor */
	lens = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!lens)
		return -EPROBE_DEFER;

	link = device_link_add(&client->dev, &lens->dev,
			       DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME);
	put_device(&lens->dev);
	if (!link)
		return -EINVAL;

	return devm_add_action_or_reset(&client->dev, imx363_unlink_lens, link);
}

static int imx363_probe(struct i2c_client *client)
{
	struct imx363 *imx363;
	struct fwnode_handle *endpoint;
	struct v4l2_fwnode_endpoint ep = {
		.bus_type = V4L2_MBUS_CSI2_DPHY
	};
	unsigned long link_freq_bitmap;
	int ret;

	imx363 = devm_kzalloc(&client->dev, sizeof(*imx363), GFP_KERNEL);
	if (!imx363)
		return -ENOMEM;

	ret = imx363_link_lens(client);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to link the lens\n");

	imx363->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(imx363->regmap)) {
		ret = PTR_ERR(imx363->regmap);
		dev_err(&client->dev, "failed to initialize CCI: %d\n", ret);
		return ret;
	}

	ret = imx363_get_regulators(imx363, client);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to get regulators\n");

	imx363->clk = devm_clk_get(&client->dev, NULL);
	if (IS_ERR(imx363->clk))
		return dev_err_probe(&client->dev, PTR_ERR(imx363->clk),
				     "error getting clock\n");

	if (clk_get_rate(imx363->clk) != IMX363_XCLK_FREQ)
		return dev_err_probe(&client->dev, -EINVAL,
				     "input clock frequency of %lu not supported\n",
				     clk_get_rate(imx363->clk));

	endpoint = fwnode_graph_get_next_endpoint(dev_fwnode(&client->dev), NULL);
	if (!endpoint) {
		dev_err(&client->dev, "Endpoint node not found\n");
		return -EINVAL;
	}

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &ep);
	fwnode_handle_put(endpoint);
	if (ret) {
		dev_err(&client->dev, "Parsing endpoint node failed\n");
		return ret;
	}

	ret = v4l2_link_freq_to_bitmap(&client->dev,
				       ep.link_frequencies,
				       ep.nr_of_link_frequencies,
				       link_freq_menu_items,
				       ARRAY_SIZE(link_freq_menu_items),
				       &link_freq_bitmap);
	if (ret)
		goto error_endpoint_free;

	/* Each mode runs at its own link frequency */
	if (link_freq_bitmap != GENMASK(ARRAY_SIZE(link_freq_menu_items) - 1, 0)) {
		ret = dev_err_probe(&client->dev, -EINVAL,
				    "link-frequencies must have all modes\n");
		goto error_endpoint_free;
	}

	if (ep.bus.mipi_csi2.num_data_lanes != IMX363_DATA_LANES) {
		dev_err(&client->dev, "Invalid data lanes: %u\n",
			ep.bus.mipi_csi2.num_data_lanes);
		ret = -EINVAL;
		goto error_endpoint_free;
	}

	imx363->csi2_flags = ep.bus.mipi_csi2.flags;

	/* request optional reset pin */
	imx363->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(imx363->reset_gpio)) {
		ret = dev_err_probe(&client->dev, PTR_ERR(imx363->reset_gpio),
				    "failed to get the reset GPIO\n");
		goto error_endpoint_free;
	}

	/* Initialize subdev */
	v4l2_i2c_subdev_init(&imx363->sd, client, &imx363_subdev_ops);

	/* Will be powered off via pm_runtime_idle */
	ret = imx363_power_on(&client->dev);
	if (ret)
		goto error_endpoint_free;

	/* Check module identity */
	ret = imx363_identify_module(imx363);
	if (ret)
		goto error_identify;

	/* Set default mode to max resolution */
	imx363->cur_mode = &supported_modes[0];

	ret = imx363_init_controls(imx363);
	if (ret)
		goto error_identify;

	/* Initialize subdev */
	imx363->sd.internal_ops = &imx363_internal_ops;
	imx363->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	imx363->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	/* Initialize source pad */
	imx363->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&imx363->sd.entity, 1, &imx363->pad);
	if (ret)
		goto error_handler_free;

	pm_runtime_set_active(&client->dev);
	pm_runtime_enable(&client->dev);

	ret = v4l2_async_register_subdev_sensor(&imx363->sd);
	if (ret < 0)
		goto error_pm;

	pm_runtime_idle(&client->dev);
	v4l2_fwnode_endpoint_free(&ep);

	return 0;

error_pm:
	pm_runtime_disable(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	media_entity_cleanup(&imx363->sd.entity);

error_handler_free:
	imx363_free_controls(imx363);

error_identify:
	imx363_power_off(&client->dev);

error_endpoint_free:
	v4l2_fwnode_endpoint_free(&ep);

	return ret;
}

static void imx363_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct imx363 *imx363 = to_imx363(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	imx363_free_controls(imx363);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		imx363_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(imx363_pm_ops, imx363_power_off,
				 imx363_power_on, NULL);

static const struct of_device_id imx363_dt_ids[] = {
	{ .compatible = "sony,imx363" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, imx363_dt_ids);

static struct i2c_driver imx363_i2c_driver = {
	.driver = {
		.name = "imx363",
		.pm = pm_ptr(&imx363_pm_ops),
		.of_match_table = imx363_dt_ids,
	},
	.probe = imx363_probe,
	.remove = imx363_remove,
};
module_i2c_driver(imx363_i2c_driver);

MODULE_AUTHOR("Joel Selvaraj <foss@joelselvaraj.com>");
MODULE_DESCRIPTION("Sony IMX363 sensor driver");
MODULE_LICENSE("GPL");
