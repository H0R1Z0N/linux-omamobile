// SPDX-License-Identifier: GPL-2.0-only
/*
 * MEMSIC MMC3630KJ 3-axis magnetic sensor
 *
 * Each read takes one measurement after a SET pulse and one after a RESET
 * pulse. The pulses flip the sensing elements' polarity, so half the
 * difference is the field with the bridge offset removed.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#define MMC3630_REG_XOUT_L	0x00
#define MMC3630_REG_STATUS	0x07
#define MMC3630_STATUS_MEAS_M	BIT(0)
#define MMC3630_REG_CTRL0	0x08
#define MMC3630_CTRL0_TM_M	BIT(0)
#define MMC3630_CTRL0_SET	BIT(3)
#define MMC3630_CTRL0_RESET	BIT(4)
#define MMC3630_REG_CTRL1	0x09
#define MMC3630_CTRL1_SW_RST	BIT(7)
#define MMC3630_REG_ID		0x2f
#define MMC3630_CHIP_ID		0x0a

struct mmc3630 {
	struct regmap *regmap;
	struct mutex lock;	/* one measurement sequence at a time */
	struct iio_mount_matrix orientation;
};

static int mmc3630_measure(struct mmc3630 *data, unsigned int start,
			   unsigned int done)
{
	unsigned int status;
	int ret;

	ret = regmap_write(data->regmap, MMC3630_REG_CTRL0, start);
	if (ret)
		return ret;

	/* 100 Hz bandwidth (the reset default): about 8 ms per measurement */
	return regmap_read_poll_timeout(data->regmap, MMC3630_REG_STATUS,
					status, status & done, 2000, 50000);
}

static int mmc3630_read_xyz(struct mmc3630 *data, int xyz[3])
{
	__le16 set[3], reset[3];
	int diff[3];
	int ret, i;

	ret = regmap_write(data->regmap, MMC3630_REG_CTRL0, MMC3630_CTRL0_SET);
	if (ret)
		return ret;
	usleep_range(1000, 2000);
	ret = mmc3630_measure(data, MMC3630_CTRL0_TM_M, MMC3630_STATUS_MEAS_M);
	if (ret)
		return ret;
	ret = regmap_bulk_read(data->regmap, MMC3630_REG_XOUT_L, set,
			       sizeof(set));
	if (ret)
		return ret;

	ret = regmap_write(data->regmap, MMC3630_REG_CTRL0, MMC3630_CTRL0_RESET);
	if (ret)
		return ret;
	usleep_range(1000, 2000);
	ret = mmc3630_measure(data, MMC3630_CTRL0_TM_M, MMC3630_STATUS_MEAS_M);
	if (ret)
		return ret;
	ret = regmap_bulk_read(data->regmap, MMC3630_REG_XOUT_L, reset,
			       sizeof(reset));
	if (ret)
		return ret;

	for (i = 0; i < 3; i++)
		diff[i] = (int)le16_to_cpu(set[i]) - (int)le16_to_cpu(reset[i]);

	/* the second and third bridges sit at 45 degrees between Y and Z */
	xyz[0] = diff[0] / 2;
	xyz[1] = (diff[1] - diff[2]) / 2;
	xyz[2] = (diff[1] + diff[2]) / 2;

	return 0;
}

static int mmc3630_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan, int *val,
			    int *val2, long mask)
{
	struct mmc3630 *data = iio_priv(indio_dev);
	int xyz[3], ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		mutex_lock(&data->lock);
		ret = mmc3630_read_xyz(data, xyz);
		mutex_unlock(&data->lock);
		if (ret)
			return ret;
		*val = xyz[chan->scan_index];
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		/*
		 * 1024 counts per gauss; Z is nominally 1.35 times less
		 * sensitive. The chip also stores a small correction for Y and
		 * Z, not applied here: reading it back wasn't reliable.
		 */
		*val = chan->scan_index == 2 ? 135 : 100;
		*val2 = 100 * 1024;
		return IIO_VAL_FRACTIONAL;
	default:
		return -EINVAL;
	}
}

static const struct iio_mount_matrix *
mmc3630_get_mount_matrix(const struct iio_dev *indio_dev,
			 const struct iio_chan_spec *chan)
{
	struct mmc3630 *data = iio_priv(indio_dev);

	return &data->orientation;
}

static const struct iio_chan_spec_ext_info mmc3630_ext_info[] = {
	IIO_MOUNT_MATRIX(IIO_SHARED_BY_DIR, mmc3630_get_mount_matrix),
	{ }
};

#define MMC3630_CHANNEL(_axis, _index) {				\
	.type = IIO_MAGN,						\
	.modified = 1,							\
	.channel2 = IIO_MOD_##_axis,					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |			\
			      BIT(IIO_CHAN_INFO_SCALE),			\
	.scan_index = _index,						\
	.ext_info = mmc3630_ext_info,					\
}

static const struct iio_chan_spec mmc3630_channels[] = {
	MMC3630_CHANNEL(X, 0),
	MMC3630_CHANNEL(Y, 1),
	MMC3630_CHANNEL(Z, 2),
};

static const struct iio_info mmc3630_info = {
	.read_raw = mmc3630_read_raw,
};

static const struct regmap_config mmc3630_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = MMC3630_REG_ID,
	.cache_type = REGCACHE_NONE,
};

static int mmc3630_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct mmc3630 *data;
	unsigned int id;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	mutex_init(&data->lock);

	ret = devm_regulator_get_enable_optional(dev, "vdd");
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to enable vdd\n");

	data->regmap = devm_regmap_init_i2c(client, &mmc3630_regmap_config);
	if (IS_ERR(data->regmap))
		return dev_err_probe(dev, PTR_ERR(data->regmap),
				     "failed to init regmap\n");

	ret = regmap_read(data->regmap, MMC3630_REG_ID, &id);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read chip id\n");
	if (id != MMC3630_CHIP_ID)
		return dev_err_probe(dev, -ENODEV, "unknown chip id 0x%02x\n", id);

	ret = regmap_write(data->regmap, MMC3630_REG_CTRL1, MMC3630_CTRL1_SW_RST);
	if (ret)
		return dev_err_probe(dev, ret, "failed to reset the chip\n");
	/* the OTP reload after a software reset takes up to 5 ms */
	usleep_range(5000, 10000);

	ret = iio_read_mount_matrix(dev, &data->orientation);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read the mount matrix\n");

	indio_dev->name = "mmc3630";
	indio_dev->info = &mmc3630_info;
	indio_dev->channels = mmc3630_channels;
	indio_dev->num_channels = ARRAY_SIZE(mmc3630_channels);
	indio_dev->modes = INDIO_DIRECT_MODE;

	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id mmc3630_of_match[] = {
	{ .compatible = "memsic,mmc3630" },
	{ }
};
MODULE_DEVICE_TABLE(of, mmc3630_of_match);

static const struct i2c_device_id mmc3630_id[] = {
	{ "mmc3630" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mmc3630_id);

static struct i2c_driver mmc3630_driver = {
	.driver = {
		.name = "mmc3630",
		.of_match_table = mmc3630_of_match,
	},
	.probe = mmc3630_probe,
	.id_table = mmc3630_id,
};
module_i2c_driver(mmc3630_driver);

MODULE_DESCRIPTION("MEMSIC MMC3630KJ magnetic sensor driver");
MODULE_LICENSE("GPL");
