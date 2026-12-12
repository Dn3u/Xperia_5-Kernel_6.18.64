// SPDX-License-Identifier: GPL-2.0-only
/* AMS TCS3400 RGBC/IR color sensor, direct and triggered IIO reads. */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regulator/consumer.h>

#define TCS3400_ENABLE		0x80
#define TCS3400_ATIME		0x81
#define TCS3400_GAIN		0x8f
#define TCS3400_ID		0x92
#define TCS3400_STATUS		0x93
#define TCS3400_CLEAR		0x94
#define TCS3400_RED		0x96
#define TCS3400_GREEN		0x98
#define TCS3400_BLUE		0x9a
#define TCS3400_CHANNEL		0xc0

#define TCS3400_PON		BIT(0)
#define TCS3400_AEN		BIT(1)
#define TCS3400_AVALID		BIT(0)
#define TCS3400_IR		BIT(7)

#define TCS3400_ITIME_STEP_US	2780
#define TCS3400_ITIME_MAX_CYCLES	256
#define TCS3400_ITIME_DEFAULT	20

#define TCS3400_RGBC_CHANNELS	4
#define TCS3400_SCAN_CHANNELS	(TCS3400_RGBC_CHANNELS + 1)

struct tcs3400_data {
	struct i2c_client *client;
	struct regulator *vdd;
	struct regulator *vio;
	struct mutex lock;
	u8 gain_index;
	u16 integration_cycles;
};

static const int tcs3400_gains[] = { 1, 4, 16, 64 };
static const int tcs3400_integration_times[] = {
	0, TCS3400_ITIME_STEP_US,
	0, TCS3400_ITIME_STEP_US,
	0, TCS3400_ITIME_MAX_CYCLES * TCS3400_ITIME_STEP_US,
};

static int tcs3400_power_on(struct tcs3400_data *data)
{
	int ret;

	ret = regulator_enable(data->vdd);
	if (ret)
		return ret;

	ret = regulator_enable(data->vio);
	if (ret) {
		regulator_disable(data->vdd);
		return ret;
	}

	usleep_range(1000, 2000);
	return 0;
}

static int tcs3400_power_off(struct tcs3400_data *data, int result)
{
	int vio_ret, vdd_ret;

	vio_ret = regulator_disable(data->vio);
	vdd_ret = regulator_disable(data->vdd);
	if (result < 0)
		return result;

	return vio_ret ?: vdd_ret ?: result;
}

static int tcs3400_convert(struct tcs3400_data *data,
			   bool infrared, u8 reg, __le16 *values, size_t count)
{
	struct i2c_client *client = data->client;
	int ret, status, stop;
	unsigned int timeout_us;
	size_t i;

	/* Allow 2.93 ms per cycle at worst, plus converter startup margin. */
	timeout_us = max(120000, 2930 * data->integration_cycles + 20000);

	ret = i2c_smbus_write_byte_data(client, TCS3400_ENABLE, TCS3400_PON);
	if (ret)
		return ret;

	usleep_range(10000, 11000);
	ret = i2c_smbus_write_byte_data(client, TCS3400_ATIME,
					     TCS3400_ITIME_MAX_CYCLES - data->integration_cycles);
	if (ret)
		goto stop_measurement;
	ret = i2c_smbus_write_byte_data(client, TCS3400_GAIN, data->gain_index);
	if (ret)
		goto stop_measurement;
	ret = i2c_smbus_write_byte_data(client, TCS3400_CHANNEL,
				     infrared ? TCS3400_IR : 0);
	if (ret)
		goto stop_measurement;
	ret = i2c_smbus_write_byte_data(client, TCS3400_ENABLE, TCS3400_PON | TCS3400_AEN);
	if (ret)
		goto stop_measurement;

	ret = read_poll_timeout(i2c_smbus_read_byte_data, status,
				status < 0 || (status & TCS3400_AVALID),
				5000, timeout_us, true, client, TCS3400_STATUS);
	if (ret)
		goto stop_measurement;
	if (status < 0) {
		ret = status;
		goto stop_measurement;
	}

	if (count > 1) {
		/* Freeze the data registers before reading the words of one result. */
		ret = i2c_smbus_write_byte_data(client, TCS3400_ENABLE, TCS3400_PON);
		if (ret)
			goto stop_measurement;
	}

	for (i = 0; i < count; i++) {
		ret = i2c_smbus_read_word_data(client, reg + 2 * i);
		if (ret < 0)
			goto stop_measurement;
		values[i] = cpu_to_le16(ret);
	}
	ret = 0;

stop_measurement:
	stop = i2c_smbus_write_byte_data(client, TCS3400_ENABLE, 0);
	usleep_range(3000, 4000);
	return ret ?: stop;
}

static int tcs3400_read_channel(struct iio_dev *indio_dev,
				const struct iio_chan_spec *chan, int *val)
{
	struct tcs3400_data *data = iio_priv(indio_dev);
	__le16 sample;
	int ret;

	if (!iio_device_claim_direct(indio_dev))
		return -EBUSY;

	scoped_guard(mutex, &data->lock) {
		ret = tcs3400_power_on(data);
		if (!ret)
			ret = tcs3400_power_off(data,
				tcs3400_convert(data, chan->channel2 == IIO_MOD_LIGHT_IR,
						chan->address, &sample, 1));
	}
	iio_device_release_direct(indio_dev);
	if (ret)
		return ret;

	*val = le16_to_cpu(sample);
	return IIO_VAL_INT;
}

static int tcs3400_read_raw(struct iio_dev *indio_dev,
			    const struct iio_chan_spec *chan, int *val,
			    int *val2, long mask)
{
	struct tcs3400_data *data = iio_priv(indio_dev);

	if (mask == IIO_CHAN_INFO_RAW)
		return tcs3400_read_channel(indio_dev, chan, val);

	guard(mutex)(&data->lock);
	switch (mask) {
	case IIO_CHAN_INFO_CALIBSCALE:
		*val = tcs3400_gains[data->gain_index];
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_INT_TIME:
		*val = 0;
		*val2 = data->integration_cycles * TCS3400_ITIME_STEP_US;
		return IIO_VAL_INT_PLUS_MICRO;
	default:
		return -EINVAL;
	}
}

static int tcs3400_write_raw(struct iio_dev *indio_dev,
			     const struct iio_chan_spec *chan, int val,
			     int val2, long mask)
{
	struct tcs3400_data *data = iio_priv(indio_dev);
	unsigned int gain = 0;

	switch (mask) {
	case IIO_CHAN_INFO_INT_TIME:
		if (val || val2 < TCS3400_ITIME_STEP_US ||
		    val2 > TCS3400_ITIME_MAX_CYCLES * TCS3400_ITIME_STEP_US ||
		    val2 % TCS3400_ITIME_STEP_US)
			return -EINVAL;
		break;
	case IIO_CHAN_INFO_CALIBSCALE:
		if (val2)
			return -EINVAL;
		for (gain = 0; gain < ARRAY_SIZE(tcs3400_gains); gain++)
			if (val == tcs3400_gains[gain])
				break;
		if (gain == ARRAY_SIZE(tcs3400_gains))
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	if (!iio_device_claim_direct(indio_dev))
		return -EBUSY;
	scoped_guard(mutex, &data->lock) {
		if (mask == IIO_CHAN_INFO_INT_TIME)
			data->integration_cycles = val2 / TCS3400_ITIME_STEP_US;
		else
			data->gain_index = gain;
	}
	iio_device_release_direct(indio_dev);
	return 0;
}

static int tcs3400_read_avail(struct iio_dev *indio_dev,
			      const struct iio_chan_spec *chan,
			      const int **vals, int *type, int *length, long mask)
{
	if (mask == IIO_CHAN_INFO_INT_TIME) {
		*vals = tcs3400_integration_times;
		*type = IIO_VAL_INT_PLUS_MICRO;
		*length = ARRAY_SIZE(tcs3400_integration_times);
		return IIO_AVAIL_RANGE;
	}

	if (mask != IIO_CHAN_INFO_CALIBSCALE)
		return -EINVAL;

	*vals = tcs3400_gains;
	*type = IIO_VAL_INT;
	*length = ARRAY_SIZE(tcs3400_gains);
	return IIO_AVAIL_LIST;
}

#define TCS3400_CHAN(modifier, reg, index) {				\
	.type = IIO_INTENSITY,					\
	.modified = 1,						\
	.channel2 = IIO_MOD_LIGHT_##modifier,			\
	.scan_index = index,					\
	.scan_type = {						\
		.sign = 'u',					\
		.realbits = 16,					\
		.storagebits = 16,				\
		.endianness = IIO_LE,				\
	},							\
	.address = reg,						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),		\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_CALIBSCALE) | \
		BIT(IIO_CHAN_INFO_INT_TIME), \
	.info_mask_shared_by_type_available = BIT(IIO_CHAN_INFO_CALIBSCALE) | \
		BIT(IIO_CHAN_INFO_INT_TIME), \
}

static const struct iio_chan_spec tcs3400_channels[] = {
	TCS3400_CHAN(CLEAR, TCS3400_CLEAR, 0),
	TCS3400_CHAN(RED, TCS3400_RED, 1),
	TCS3400_CHAN(GREEN, TCS3400_GREEN, 2),
	TCS3400_CHAN(BLUE, TCS3400_BLUE, 3),
	TCS3400_CHAN(IR, TCS3400_CLEAR, 4),
	IIO_CHAN_SOFT_TIMESTAMP(TCS3400_SCAN_CHANNELS),
};

static const unsigned long tcs3400_scan_masks[] = {
	GENMASK(TCS3400_SCAN_CHANNELS - 1, 0), 0,
};

static irqreturn_t tcs3400_trigger_handler(int irq, void *private)
{
	struct iio_poll_func *pf = private;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct tcs3400_data *data = iio_priv(indio_dev);
	struct {
		__le16 channels[TCS3400_SCAN_CHANNELS];
		u8 padding[6];
		aligned_s64 timestamp;
	} scan = {};
	s64 timestamp = 0;
	int ret;

	scoped_guard(mutex, &data->lock) {
		ret = tcs3400_power_on(data);
		if (ret)
			break;

		ret = tcs3400_convert(data, false, TCS3400_CLEAR, scan.channels,
				      TCS3400_RGBC_CHANNELS);
		if (!ret) {
			/* Timestamp the RGBC result. IR uses the following integration. */
			timestamp = iio_get_time_ns(indio_dev);
			ret = tcs3400_convert(data, true, TCS3400_CLEAR,
					      &scan.channels[TCS3400_RGBC_CHANNELS], 1);
		}
		ret = tcs3400_power_off(data, ret);
	}

	if (!ret)
		iio_push_to_buffers_with_ts(indio_dev, &scan, sizeof(scan), timestamp);
	iio_trigger_notify_done(indio_dev->trig);
	return IRQ_HANDLED;
}

static const struct iio_info tcs3400_info = {
	.read_raw = tcs3400_read_raw,
	.write_raw = tcs3400_write_raw,
	.read_avail = tcs3400_read_avail,
};

static int tcs3400_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct iio_dev *indio_dev;
	struct tcs3400_data *data;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA |
				    I2C_FUNC_SMBUS_READ_WORD_DATA))
		return -EOPNOTSUPP;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	mutex_init(&data->lock);
	data->integration_cycles = TCS3400_ITIME_DEFAULT;

	data->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(data->vdd))
		return dev_err_probe(dev, PTR_ERR(data->vdd), "Failed to get vdd\n");

	data->vio = devm_regulator_get(dev, "vio");
	if (IS_ERR(data->vio))
		return dev_err_probe(dev, PTR_ERR(data->vio), "Failed to get vio\n");

	ret = tcs3400_power_on(data);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to power sensor\n");

	ret = tcs3400_power_off(data, i2c_smbus_read_byte_data(client, TCS3400_ID));
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to read chip ID\n");
	if (ret != 0x90 && ret != 0x93)
		return dev_err_probe(dev, -ENODEV, "Unexpected chip ID %#x\n", ret);

	dev_info(dev, "TCS3400 chip ID %#x\n", ret);
	indio_dev->name = "tcs3400";
	indio_dev->info = &tcs3400_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = tcs3400_channels;
	indio_dev->num_channels = ARRAY_SIZE(tcs3400_channels);
	indio_dev->available_scan_masks = tcs3400_scan_masks;

	ret = devm_iio_triggered_buffer_setup(dev, indio_dev, NULL,
					     tcs3400_trigger_handler, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to set up IIO buffer\n");

	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id tcs3400_of_match[] = {
	{ .compatible = "ams,tcs3400" },
	{ }
};
MODULE_DEVICE_TABLE(of, tcs3400_of_match);

static struct i2c_driver tcs3400_driver = {
	.driver = {
		.name = "tcs3400",
		.of_match_table = tcs3400_of_match,
	},
	.probe = tcs3400_probe,
};
module_i2c_driver(tcs3400_driver);

MODULE_DESCRIPTION("AMS TCS3400 color light sensor");
MODULE_LICENSE("GPL");
