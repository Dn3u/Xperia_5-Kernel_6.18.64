// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read sensor measurements exported by the Xperia 5 stock SLPI firmware.
 * The DSP owns the sensor buses. Each read uses a fresh SSC client so closing
 * the QRTR socket also drops the DSP subscription.
 */
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/unaligned.h>
#include <net/sock.h>

#define SSC_SERVICE		0x190
#define SSC_REQUEST		0x20
#define SSC_REPORT		0x21
#define SSC_JUMBO_REPORT	0x22
#define SSC_CONFIG		513
#define SSC_SAMPLE		1025
#define SSC_ERROR		130
#define SSC_TIMEOUT_MS		3000
#define SSC_MAX_PACKET		4096

struct ssc_temp {
	struct mutex lock;
	struct qmi_handle registry;
	struct sockaddr_qrtr server;
};

enum ssc_sensor_id {
	SSC_LSM6DSM_TEMP,
	SSC_BMP380_TEMP,
	SSC_BMP380_PRESSURE,
	SSC_LSM6DSM_GYRO,
};

struct ssc_sensor {
	u8 suid[18];
	u32 rate; /* IEEE-754 sample rate in Hz */
	unsigned int values;
	unsigned int multiplier;
};

static const struct ssc_sensor ssc_sensors[] = {
	[SSC_LSM6DSM_TEMP] = {
		.suid = { 0x09, 0x79, 0x32, 0xb8, 0x9c, 0xdc, 0x02, 0x40, 0xaf,
			  0x11, 0xa3, 0x8f, 0x80, 0xc0, 0xc0, 0x15, 0x36, 0x97 },
		.rate = 0x3f800000, /* 1 Hz */
		.values = 1,
		.multiplier = 1000, /* Celsius to millidegrees */
	},
	[SSC_BMP380_TEMP] = {
		.suid = { 0x09, 0x02, 0x68, 0x2a, 0x93, 0x17, 0xbc, 0x4d, 0xad,
			  0x11, 0xbb, 0xe8, 0xfe, 0x1d, 0x2e, 0xe1, 0xd2, 0x2b },
		.rate = 0x41200000, /* 10 Hz */
		.values = 1,
		.multiplier = 1000,
	},
	[SSC_BMP380_PRESSURE] = {
		.suid = { 0x09, 0xb1, 0x0c, 0xd5, 0xe4, 0x0d, 0xe4, 0x4e, 0x5c,
			  0x11, 0xa3, 0x64, 0xba, 0xbb, 0x95, 0x29, 0x57, 0x00 },
		.rate = 0x41200000,
		.values = 1,
		.multiplier = 100000, /* hPa to micro-kPa */
	},
	[SSC_LSM6DSM_GYRO] = {
		.suid = { 0x09, 0xc1, 0x11, 0x15, 0x49, 0x10, 0x8a, 0x41, 0xb9,
			  0x11, 0xa0, 0x72, 0xf9, 0x69, 0x89, 0xc4, 0xd3, 0x97 },
		.rate = 0x41200000,
		.values = 3,
		.multiplier = 1000000, /* rad/s to microrad/s */
	},
};

struct ssc_sample {
	const struct ssc_sensor *sensor;
	unsigned int axis;
	int value;
};

struct ssc_buf {
	const u8 *data;
	size_t len;
};

struct ssc_field {
	unsigned int number;
	unsigned int wire;
	u64 integer;
	struct ssc_buf bytes;
};

static int ssc_varint(struct ssc_buf *buf, u64 *value)
{
	unsigned int shift;

	*value = 0;
	for (shift = 0; shift < 64 && buf->len; shift += 7) {
		u8 byte = *buf->data++;

		buf->len--;
		if (shift == 63 && byte > 1)
			break;
		*value |= (u64)(byte & 0x7f) << shift;
		if (!(byte & 0x80))
			return 0;
	}

	return -EBADMSG;
}

static int ssc_next_field(struct ssc_buf *buf, struct ssc_field *field)
{
	u64 tag, len;
	int ret;

	ret = ssc_varint(buf, &tag);
	if (ret || !(tag >> 3) || tag > U32_MAX)
		return -EBADMSG;

	*field = (struct ssc_field){ .number = tag >> 3, .wire = tag & 7 };
	switch (field->wire) {
	case 0:
		return ssc_varint(buf, &field->integer);
	case 1:
		len = 8;
		break;
	case 2:
		if (ssc_varint(buf, &len))
			return -EBADMSG;
		break;
	case 5:
		len = 4;
		break;
	default:
		return -EBADMSG;
	}

	if (len > buf->len)
		return -EBADMSG;
	field->bytes = (struct ssc_buf){ buf->data, len };
	buf->data += len;
	buf->len -= len;
	return 0;
}

/* Convert IEEE-754 single precision to a scaled integer without using FP. */
static int ssc_scale_value(u32 bits, struct ssc_sample *sample)
{
	unsigned int exponent = (bits >> 23) & 0xff;
	u64 magnitude;

	/* All expected sensor values are well below 2^23. */
	if (exponent >= 150)
		return -ERANGE;

	magnitude = ((bits & GENMASK(22, 0)) | BIT(23)) *
		    (u64)sample->sensor->multiplier;
	magnitude = exponent > 86 ? magnitude >> (150 - exponent) : 0;
	if (magnitude > INT_MAX)
		return -ERANGE;
	sample->value = bits & BIT(31) ? -(int)magnitude : (int)magnitude;
	return 0;
}

static int ssc_decode_sample(struct ssc_buf data, struct ssc_sample *sample)
{
	struct ssc_field field;
	unsigned int count = 0;
	bool valid_status = false;
	u32 bits = 0;

	while (data.len) {
		if (ssc_next_field(&data, &field))
			return -EBADMSG;

		if (field.number == 1 && (field.wire == 2 || field.wire == 5)) {
			if (field.bytes.len % sizeof(u32) ||
			    field.bytes.len / sizeof(u32) > sample->sensor->values - count)
				return -EBADMSG;

			while (field.bytes.len) {
				if (count++ == sample->axis)
					bits = get_unaligned_le32(field.bytes.data);
				field.bytes.data += sizeof(u32);
				field.bytes.len -= sizeof(u32);
			}
		}
		if (field.number == 2 && field.wire == 0)
			valid_status = field.integer >= 1 && field.integer <= 3;
	}

	if (count != sample->sensor->values || !valid_status)
		return -EAGAIN;

	return ssc_scale_value(bits, sample);
}

static int ssc_decode_event(struct ssc_buf event, struct ssc_sample *sample)
{
	struct ssc_buf payload = { };
	struct ssc_field field;
	u32 id = 0;

	while (event.len) {
		if (ssc_next_field(&event, &field))
			return -EBADMSG;
		if (field.number == 1 && field.wire == 5)
			id = get_unaligned_le32(field.bytes.data);
		if (field.number == 3 && field.wire == 2)
			payload = field.bytes;
	}

	if (id == SSC_ERROR)
		return -EIO;
	if (id != SSC_SAMPLE)
		return -EAGAIN;

	return ssc_decode_sample(payload, sample);
}

static int ssc_decode_events(struct ssc_buf events, struct ssc_sample *sample)
{
	struct ssc_field field;
	int ret;

	while (events.len) {
		if (ssc_next_field(&events, &field))
			return -EBADMSG;

		if (field.number != 2 || field.wire != 2)
			continue;

		ret = ssc_decode_event(field.bytes, sample);
		if (ret != -EAGAIN)
			return ret;
	}
	return -EAGAIN;
}

static int ssc_decode_packet(const u8 *buf, size_t len, struct ssc_sample *sample)
{
	u16 message, tlv_len;
	u8 type, flag;

	if (len < 7 || get_unaligned_le16(buf + 5) != len - 7)
		return -EBADMSG;
	flag = buf[0];
	message = get_unaligned_le16(buf + 3);
	buf += 7;
	len -= 7;

	while (len >= 3) {
		type = buf[0];
		tlv_len = get_unaligned_le16(buf + 1);
		buf += 3;
		len -= 3;
		if (tlv_len > len)
			return -EBADMSG;

		if (type == 2 && flag == QMI_RESPONSE && message == SSC_REQUEST) {
			if (tlv_len != 4 || get_unaligned_le16(buf))
				return -EIO;
		}
		if (type == 2 && flag == QMI_INDICATION &&
		    (message == SSC_REPORT || message == SSC_JUMBO_REPORT)) {
			if (tlv_len < 2 || get_unaligned_le16(buf) != tlv_len - 2)
				return -EBADMSG;
			return ssc_decode_events((struct ssc_buf){ buf + 2, tlv_len - 2 },
						 sample);
		}
		buf += tlv_len;
		len -= tlv_len;
	}

	return len ? -EBADMSG : -EAGAIN;
}

static int ssc_request_sample(struct socket *sock, struct sockaddr_qrtr *server,
			      const struct ssc_sensor *sensor)
{
	u8 request[] = {
		/* QMI request, transaction 1, SSC request message and TLV. */
		0, 1, 0, SSC_REQUEST, 0, 45, 0, 1, 42, 0, 40, 0,
		/* Protobuf SUID, followed by a fixed32 message ID. */
		0x0a, 18, [32] = 0x15, SSC_CONFIG & 0xff, SSC_CONFIG >> 8, 0, 0,
		/* Wakeup delivery, AP client, streaming sample rate. */
		0x1a, 4, 8, 1, 16, 0, 0x22, 7, 0x12, 5, 0x0d, 0, 0, 0, 0,
	};
	struct msghdr msg = { .msg_name = server, .msg_namelen = sizeof(*server) };
	struct kvec iov = { .iov_base = request, .iov_len = sizeof(request) };
	int ret;

	memcpy(request + 14, sensor->suid, sizeof(sensor->suid));
	put_unaligned_le32(sensor->rate, request + sizeof(request) - 4);
	ret = kernel_sendmsg(sock, &msg, &iov, 1, sizeof(request));
	if (ret < 0)
		return ret;
	return ret == sizeof(request) ? 0 : -EIO;
}

static int ssc_get_sample(struct socket *sock, struct sockaddr_qrtr *server,
			  struct ssc_sample *sample)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(SSC_TIMEOUT_MS);
	int ret;

	u8 *buf __free(kfree) = kmalloc(SSC_MAX_PACKET, GFP_KERNEL);

	if (!buf)
		return -ENOMEM;

	while (time_before(jiffies, deadline)) {
		struct sockaddr_qrtr source = { };
		struct msghdr msg = { .msg_name = &source, .msg_namelen = sizeof(source) };
		struct kvec iov = { .iov_base = buf, .iov_len = SSC_MAX_PACKET };
		long remaining = deadline - jiffies;

		if (remaining <= 0)
			break;
		sock->sk->sk_rcvtimeo = remaining;
		ret = kernel_recvmsg(sock, &msg, &iov, 1, SSC_MAX_PACKET, 0);
		if (ret < 0)
			return ret == -EAGAIN ? -ETIMEDOUT : ret;
		if (source.sq_node != server->sq_node || source.sq_port != server->sq_port)
			continue;
		if (msg.msg_flags & MSG_TRUNC)
			return -EMSGSIZE;
		ret = ssc_decode_packet(buf, ret, sample);
		if (ret != -EAGAIN)
			return ret;
	}
	return -ETIMEDOUT;
}

static int ssc_temp_read_raw(struct iio_dev *indio_dev,
			     const struct iio_chan_spec *chan,
			     int *val, int *val2, long mask)
{
	struct ssc_temp *ssc = iio_priv(indio_dev);
	struct ssc_sample sample = { .sensor = &ssc_sensors[chan->address] };
	struct sockaddr_qrtr server;
	struct socket *sock;
	int ret;

	if (mask != IIO_CHAN_INFO_PROCESSED)
		return -EINVAL;

	scoped_guard(mutex, &ssc->lock)
		server = ssc->server;
	if (!server.sq_port)
		return -ENODEV;

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM, 0, &sock);
	if (ret)
		return ret;

	ret = ssc_request_sample(sock, &server, sample.sensor);
	if (!ret) {
		if (chan->modified)
			sample.axis = chan->channel2 - IIO_MOD_X;
		ret = ssc_get_sample(sock, &server, &sample);
	}
	sock_release(sock);

	if (ret)
		return ret;
	if (chan->type == IIO_TEMP) {
		*val = sample.value;
		return IIO_VAL_INT;
	}
	*val = sample.value / 1000000;
	*val2 = sample.value % 1000000;
	return IIO_VAL_INT_PLUS_MICRO;
}

static int ssc_temp_read_label(struct iio_dev *indio_dev,
			       const struct iio_chan_spec *chan, char *label)
{
	return sysfs_emit(label, "%s\n", chan->datasheet_name);
}

static const struct iio_info ssc_temp_info = {
	.read_raw = ssc_temp_read_raw,
	.read_label = ssc_temp_read_label,
};

#define SSC_GYRO_CHANNEL(axis) {					\
	.type = IIO_ANGL_VEL,					\
	.modified = 1,						\
	.channel2 = IIO_MOD_##axis,				\
	.address = SSC_LSM6DSM_GYRO,				\
	.datasheet_name = "lsm6dsm",				\
	.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),	\
}

static const struct iio_chan_spec ssc_temp_channels[] = {
	{
		.type = IIO_TEMP,
		.indexed = 1,
		.channel = 0,
		.address = SSC_LSM6DSM_TEMP,
		.datasheet_name = "lsm6dsm",
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	}, {
		.type = IIO_TEMP,
		.indexed = 1,
		.channel = 1,
		.address = SSC_BMP380_TEMP,
		.datasheet_name = "bmp380",
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	}, {
		.type = IIO_PRESSURE,
		.address = SSC_BMP380_PRESSURE,
		.datasheet_name = "bmp380",
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED),
	},
	SSC_GYRO_CHANNEL(X),
	SSC_GYRO_CHANNEL(Y),
	SSC_GYRO_CHANNEL(Z),
};

static int ssc_temp_new_server(struct qmi_handle *handle, struct qmi_service *svc)
{
	struct ssc_temp *ssc = container_of(handle, struct ssc_temp, registry);

	if (svc->version != 1 || svc->instance)
		return -ENODEV;

	guard(mutex)(&ssc->lock);
	ssc->server = (struct sockaddr_qrtr) {
		.sq_family = AF_QIPCRTR, .sq_node = svc->node, .sq_port = svc->port,
	};
	return 0;
}

static void ssc_temp_del_server(struct qmi_handle *handle, struct qmi_service *svc)
{
	struct ssc_temp *ssc = container_of(handle, struct ssc_temp, registry);

	guard(mutex)(&ssc->lock);
	if (ssc->server.sq_node == svc->node && ssc->server.sq_port == svc->port)
		ssc->server.sq_port = 0;
}

static const struct qmi_ops ssc_temp_qmi_ops = {
	.new_server = ssc_temp_new_server,
	.del_server = ssc_temp_del_server,
};

static void ssc_temp_release_qmi(void *handle)
{
	qmi_handle_release(handle);
}

static int ssc_temp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct iio_dev *indio_dev;
	struct ssc_temp *ssc;
	int ret;

	indio_dev = devm_iio_device_alloc(dev, sizeof(*ssc));
	if (!indio_dev)
		return -ENOMEM;
	ssc = iio_priv(indio_dev);
	mutex_init(&ssc->lock);

	ret = qmi_handle_init(&ssc->registry, 0, &ssc_temp_qmi_ops, NULL);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, ssc_temp_release_qmi, &ssc->registry);
	if (ret)
		return ret;
	ret = qmi_add_lookup(&ssc->registry, SSC_SERVICE, 1, 0);
	if (ret)
		return ret;

	indio_dev->name = "xperia5-ssc-temperature";
	indio_dev->info = &ssc_temp_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = ssc_temp_channels;
	indio_dev->num_channels = ARRAY_SIZE(ssc_temp_channels);

	return devm_iio_device_register(dev, indio_dev);
}

static const struct of_device_id ssc_temp_of_match[] = {
	{ .compatible = "sony,bahamut-ssc-temperature" },
	{ }
};
MODULE_DEVICE_TABLE(of, ssc_temp_of_match);

static struct platform_driver ssc_temp_driver = {
	.probe = ssc_temp_probe,
	.driver = {
		.name = "xperia5-ssc-temperature",
		.of_match_table = ssc_temp_of_match,
	},
};
module_platform_driver(ssc_temp_driver);

MODULE_DESCRIPTION("Sony Xperia 5 SSC pressure, angular velocity and die temperatures");
MODULE_LICENSE("GPL");
