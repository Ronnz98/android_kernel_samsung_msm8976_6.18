// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lite-On CS5032 RGB + Clear ambient light sensor IIO driver
 *
 * Ported from Samsung MSM8976 3.10 kernel (drivers/iio/light/cs5032.c)
 * to Linux 6.18.
 *
 * Copyright (C) 2015 Samsung Electronics. All rights reserved.
 */

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/iio/buffer.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/trigger.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>
#include <linux/sensor/sensors_core.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define CS5032_VENDOR_NAME		"LITEON"
#define CS5032_MODEL_NAME		"CS5032"
#define CS5032_MODULE_NAME		"light_sensor"
#define CS5032_LIGHT_NAME		"cs5032_light"

#define CS5032_DEFAULT_DELAY_MS		200
#define CS5032_DEFAULT_ALTIME		0x30

#define CS5032_ALS_GAIN_1		0x0
#define CS5032_ALS_GAIN_4		0x1
#define CS5032_ALS_GAIN_16		0x2
#define CS5032_ALS_GAIN_64		0x3

#define CS5032_SYS_DEV_DOWN		0x0
#define CS5032_SYS_ALS_ENABLE		0x1
#define CS5032_SYS_RST_ENABLE		0x4

#define CS5032_REG_SYS_CON		0x00
#define CS5032_REG_SYS_INTSTATUS	0x01
#define CS5032_REG_INT_FLAG_ERR		0x20
#define CS5032_REG_ALS_CON		0x07
#define CS5032_REG_ALS_ALGAIN_MASK	0x03
#define CS5032_REG_ALS_TIME		0x0A
#define CS5032_REG_RED_DATA_LOW		0x28
#define CS5032_REG_LUM_COEFR		0x54
#define CS5032_REG_LUM_COEFG		0x55
#define CS5032_REG_LUM_COEFB		0x56

/* Fixed-point lux conversion coefficients (Q10, scaled by 1024) */
#define CS5032_FIXED_POINT		1024
#define CS5032_MIN_THRES		(65535 >> 3)
#define CS5032_MAX_THRES		((65535 * 3) >> 2)
#define CS5032_ALPHA_Y			415	/*  0.405494566177106 * 1024 */
#define CS5032_BETA_Y			4728	/*  4.61732789097300  * 1024 */
#define CS5032_GAMMA_Y			79	/*  0.0777847281810487 * 1024 */
#define CS5032_DELTA_Y			(-8173)	/* -7.98189792275903  * 1024 */

enum cs5032_scan_index {
	CS5032_SCAN_LIGHT_CH_RED = 0,
	CS5032_SCAN_LIGHT_CH_GREEN,
	CS5032_SCAN_LIGHT_CH_BLUE,
	CS5032_SCAN_LIGHT_CH_CLEAR,
	CS5032_SCAN_LIGHT_CH_LUX,
	CS5032_SCAN_LIGHT_TIMESTAMP,
};

#define CS5032_COLOR_CHANNEL(_color, _idx)				\
{									\
	.type = IIO_LIGHT,						\
	.modified = 1,							\
	.channel2 = IIO_MOD_LIGHT_##_color,				\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
	.scan_index = (_idx),						\
	.scan_type = {							\
		.sign = 's',						\
		.realbits = 32,						\
		.storagebits = 32,					\
		.shift = 0,						\
	},								\
}

static const struct iio_event_spec cs5032_stub_event = {
	.type = IIO_EV_TYPE_THRESH,
	.dir = IIO_EV_DIR_EITHER,
	.mask_separate = 0,
};

static const struct iio_chan_spec cs5032_light_channels[] = {
	CS5032_COLOR_CHANNEL(RED, CS5032_SCAN_LIGHT_CH_RED),
	CS5032_COLOR_CHANNEL(GREEN, CS5032_SCAN_LIGHT_CH_GREEN),
	CS5032_COLOR_CHANNEL(BLUE, CS5032_SCAN_LIGHT_CH_BLUE),
	CS5032_COLOR_CHANNEL(CLEAR, CS5032_SCAN_LIGHT_CH_CLEAR),
	{
		.type = IIO_LIGHT,
		.extend_name = "lux",
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.scan_index = CS5032_SCAN_LIGHT_CH_LUX,
		.scan_type = {
			.sign = 's',
			.realbits = 32,
			.storagebits = 32,
			.shift = 0,
		},
		.event_spec = &cs5032_stub_event,
		.num_event_specs = 1,
	},
	IIO_CHAN_SOFT_TIMESTAMP(CS5032_SCAN_LIGHT_TIMESTAMP),
};

struct cs5032_data {
	struct i2c_client *client;
	struct iio_dev *indio_dev;
	struct iio_trigger *trig;
	struct device *light_dev;
	struct delayed_work work;
	struct mutex lock;
	struct mutex data_lock;

	atomic_t trig_enabled;
	int delay_ms;
	int sampling_freq_hz;
	int auto_gain;
	u16 color[4];
	s32 lux;
	int log_count;
	bool enabled;
};

static int cs5032_reg_read(struct cs5032_data *data, u8 reg, u8 *val)
{
	struct i2c_msg msg[2] = {
		{
			.addr = data->client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = data->client->addr,
			.flags = I2C_M_RD,
			.len = 1,
			.buf = val,
		},
	};
	int ret;

	ret = i2c_transfer(data->client->adapter, msg, 2);
	if (ret < 0)
		return ret;
	return ret == 2 ? 0 : -EIO;
}

static int cs5032_reg_read_block(struct cs5032_data *data, u8 reg, u8 *buf, u8 len)
{
	struct i2c_msg msg[2] = {
		{
			.addr = data->client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		},
		{
			.addr = data->client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(data->client->adapter, msg, 2);
	if (ret < 0)
		return ret;
	return ret == 2 ? 0 : -EIO;
}

static int cs5032_reg_write(struct cs5032_data *data, u8 reg, u8 val)
{
	u8 w_buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = data->client->addr,
		.flags = 0,
		.len = 2,
		.buf = w_buf,
	};
	int ret;

	ret = i2c_transfer(data->client->adapter, &msg, 1);
	if (ret < 0)
		return ret;
	return ret == 1 ? 0 : -EIO;
}

static int cs5032_set_algain(struct cs5032_data *data, u8 algain)
{
	u8 val;
	int ret;

	ret = cs5032_reg_read(data, CS5032_REG_ALS_CON, &val);
	if (ret < 0)
		return ret;

	val &= ~CS5032_REG_ALS_ALGAIN_MASK;
	val |= algain & CS5032_REG_ALS_ALGAIN_MASK;
	return cs5032_reg_write(data, CS5032_REG_ALS_CON, val);
}

static int cs5032_get_algain(struct cs5032_data *data)
{
	u8 val;
	int ret;

	ret = cs5032_reg_read(data, CS5032_REG_ALS_CON, &val);
	if (ret < 0)
		return ret;

	return val & CS5032_REG_ALS_ALGAIN_MASK;
}

static int cs5032_set_mode(struct cs5032_data *data, u8 mode)
{
	if (mode == CS5032_SYS_ALS_ENABLE) {
		cs5032_reg_write(data, CS5032_REG_ALS_TIME, CS5032_DEFAULT_ALTIME);
		cs5032_reg_write(data, CS5032_REG_LUM_COEFR, 0);
		cs5032_reg_write(data, CS5032_REG_LUM_COEFG, 0);
		cs5032_reg_write(data, CS5032_REG_LUM_COEFB, 0);
		cs5032_reg_write(data, 0x02, 0xcc);
		cs5032_reg_write(data, 0x08, 0x00);
		cs5032_reg_write(data, CS5032_REG_SYS_INTSTATUS, 0x00);
	}

	return cs5032_reg_write(data, CS5032_REG_SYS_CON, mode);
}

static int cs5032_get_als_value(struct cs5032_data *data)
{
	u8 buf[8];
	u8 int_status = 0;
	u16 r_val, g_val, b_val, c_val;
	s64 max_val, lux_val;
	int gain, ret;

	ret = cs5032_reg_read_block(data, CS5032_REG_RED_DATA_LOW,
				    buf, sizeof(buf));
	if (ret < 0)
		return ret;

	r_val = (u16)(buf[1] << 8 | buf[0]);
	g_val = (u16)(buf[3] << 8 | buf[2]);
	b_val = (u16)(buf[5] << 8 | buf[4]);
	c_val = (u16)(buf[7] << 8 | buf[6]);

	max_val = max3(r_val, g_val, b_val);

	gain = cs5032_get_algain(data);
	if (gain < 0)
		return gain;
	data->auto_gain = gain;

	cs5032_reg_read(data, CS5032_REG_SYS_INTSTATUS, &int_status);
	int_status &= CS5032_REG_INT_FLAG_ERR;

	if (max_val <= CS5032_MIN_THRES && !int_status) {
		if (data->auto_gain != CS5032_ALS_GAIN_64)
			cs5032_set_algain(data, data->auto_gain + 1);
	} else if (max_val >= CS5032_MAX_THRES || int_status) {
		if (data->auto_gain != CS5032_ALS_GAIN_1)
			cs5032_set_algain(data, data->auto_gain - 1);
	}

	data->color[0] = r_val;
	data->color[1] = g_val;
	data->color[2] = b_val;
	data->color[3] = c_val;

	lux_val = ((s64)r_val * CS5032_ALPHA_Y +
		   (s64)g_val * CS5032_BETA_Y +
		   (s64)b_val * CS5032_GAMMA_Y +
		   (s64)c_val * CS5032_DELTA_Y) / CS5032_FIXED_POINT;
	lux_val >>= (data->auto_gain * 2);
	data->lux = lux_val < 0 ? 0 : (s32)lux_val;

	cs5032_reg_write(data, CS5032_REG_SYS_INTSTATUS, 0x00);

	if (data->log_count < 3) {
		dev_dbg(&data->client->dev,
			"sample#%d: R=%u G=%u B=%u C=%u lux=%d gain=%d\n",
			data->log_count, r_val, g_val, b_val, c_val,
			data->lux, data->auto_gain);
		data->log_count++;
	}
	return 0;
}

static int cs5032_enable_locked(struct cs5032_data *data)
{
	int ret;

	if (data->enabled)
		return 0;

	data->log_count = 0;
	ret = cs5032_set_mode(data, CS5032_SYS_ALS_ENABLE);
	if (ret < 0)
		return ret;

	data->enabled = true;
	schedule_delayed_work(&data->work, msecs_to_jiffies(CS5032_DEFAULT_DELAY_MS));
	return 0;
}

static int cs5032_disable_locked(struct cs5032_data *data)
{
	int ret;

	if (!data->enabled)
		return 0;

	data->enabled = false;
	cancel_delayed_work_sync(&data->work);
	ret = cs5032_set_mode(data, CS5032_SYS_DEV_DOWN);
	return ret;
}

/* Samsung sensors_core sysfs attributes (/sys/class/sensors/light_sensor/) */
static ssize_t name_show(struct device *dev,
			 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", CS5032_MODEL_NAME);
}

static ssize_t vendor_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", CS5032_VENDOR_NAME);
}

static ssize_t raw_data_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct cs5032_data *data = dev_get_drvdata(dev);

	mutex_lock(&data->data_lock);
	if (!data->enabled)
		cs5032_get_als_value(data);
	mutex_unlock(&data->data_lock);

	return sysfs_emit(buf, "%u,%u,%u,%u\n",
			  data->color[0], data->color[1],
			  data->color[2], data->color[3]);
}

static DEVICE_ATTR_RO(name);
static DEVICE_ATTR_RO(vendor);
static DEVICE_ATTR(lux, 0444, raw_data_show, NULL);
static DEVICE_ATTR_RO(raw_data);

static struct device_attribute *cs5032_sensor_attrs[] = {
	&dev_attr_name,
	&dev_attr_vendor,
	&dev_attr_lux,
	&dev_attr_raw_data,
	NULL,
};

/* IIO sysfs sampling_frequency */
static ssize_t cs5032_sampling_frequency_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct cs5032_data *data = iio_priv(indio_dev);

	return sysfs_emit(buf, "%d\n", data->sampling_freq_hz);
}

static ssize_t cs5032_sampling_frequency_store(struct device *dev,
					       struct device_attribute *attr,
					       const char *buf, size_t count)
{
	struct iio_dev *indio_dev = dev_to_iio_dev(dev);
	struct cs5032_data *data = iio_priv(indio_dev);
	int freq, delay_ms, ret;

	ret = kstrtoint(buf, 10, &freq);
	if (ret || freq <= 0)
		return count;

	mutex_lock(&data->lock);
	data->sampling_freq_hz = freq;
	delay_ms = MSEC_PER_SEC / freq;
	if (delay_ms < CS5032_DEFAULT_DELAY_MS)
		delay_ms = CS5032_DEFAULT_DELAY_MS;
	data->delay_ms = delay_ms;
	mutex_unlock(&data->lock);

	return count;
}

static IIO_DEVICE_ATTR(sampling_frequency, 0644,
		       cs5032_sampling_frequency_show,
		       cs5032_sampling_frequency_store, 0);

static struct attribute *cs5032_iio_attributes[] = {
	&iio_dev_attr_sampling_frequency.dev_attr.attr,
	NULL,
};

static const struct attribute_group cs5032_iio_attr_group = {
	.attrs = cs5032_iio_attributes,
};

static void cs5032_work_func(struct work_struct *work)
{
	struct cs5032_data *data = container_of(work, struct cs5032_data, work.work);
	int ret;

	mutex_lock(&data->data_lock);
	ret = cs5032_get_als_value(data);
	mutex_unlock(&data->data_lock);
	if (ret < 0)
		dev_err(&data->client->dev, "failed to read ALS data: %d\n", ret);

	iio_trigger_poll_nested(data->trig);

	if (data->enabled)
		schedule_delayed_work(&data->work, msecs_to_jiffies(data->delay_ms));
}

static irqreturn_t cs5032_pollfunc_boottime(int irq, void *p)
{
	struct iio_poll_func *pf = p;

	pf->timestamp = ktime_get_boottime_ns();
	return IRQ_WAKE_THREAD;
}

static irqreturn_t cs5032_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct cs5032_data *data = iio_priv(indio_dev);
	struct {
		s32 chans[5];
		s64 ts __aligned(8);
	} scan = { };
	int i, j = 0;

	mutex_lock(&data->data_lock);
	for (i = 0; i < 4; i++) {
		if (test_bit(i, indio_dev->active_scan_mask))
			scan.chans[j++] = data->color[i];
	}
	if (test_bit(CS5032_SCAN_LIGHT_CH_LUX, indio_dev->active_scan_mask))
		scan.chans[j++] = data->lux;
	mutex_unlock(&data->data_lock);

	iio_push_to_buffers_with_timestamp(indio_dev, &scan,
					   ktime_get_boottime_ns());
	iio_trigger_notify_done(indio_dev->trig);

	return IRQ_HANDLED;
}

static int cs5032_trigger_set_state(struct iio_trigger *trig, bool state)
{
	struct iio_dev *indio_dev = iio_trigger_get_drvdata(trig);
	struct cs5032_data *data = iio_priv(indio_dev);
	int ret = 0;

	if (state) {
		if (!atomic_cmpxchg(&data->trig_enabled, 0, 1)) {
			mutex_lock(&data->lock);
			ret = cs5032_enable_locked(data);
			mutex_unlock(&data->lock);
		}
	} else {
		if (atomic_cmpxchg(&data->trig_enabled, 1, 0)) {
			mutex_lock(&data->lock);
			ret = cs5032_disable_locked(data);
			mutex_unlock(&data->lock);
		}
	}

	return ret;
}

static const struct iio_trigger_ops cs5032_trigger_ops = {
	.set_trigger_state = cs5032_trigger_set_state,
};

static int cs5032_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct cs5032_data *data = iio_priv(indio_dev);
	int ret = -EINVAL;

	if (chan->type != IIO_LIGHT)
		return -EINVAL;

	mutex_lock(&data->lock);
	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!data->enabled) {
			mutex_lock(&data->data_lock);
			cs5032_get_als_value(data);
			mutex_unlock(&data->data_lock);
		}
		switch (chan->scan_index) {
		case CS5032_SCAN_LIGHT_CH_RED:
		case CS5032_SCAN_LIGHT_CH_GREEN:
		case CS5032_SCAN_LIGHT_CH_BLUE:
		case CS5032_SCAN_LIGHT_CH_CLEAR:
			*val = data->color[chan->scan_index];
			ret = IIO_VAL_INT;
			break;
		case CS5032_SCAN_LIGHT_CH_LUX:
			*val = data->lux;
			ret = IIO_VAL_INT;
			break;
		default:
			break;
		}
		break;
	case IIO_CHAN_INFO_SCALE:
		*val = 0;
		*val2 = 1000;
		ret = IIO_VAL_INT_PLUS_MICRO;
		break;
	default:
		break;
	}
	mutex_unlock(&data->lock);

	return ret;
}

static const struct iio_info cs5032_iio_info = {
	.read_raw = cs5032_read_raw,
	.attrs = &cs5032_iio_attr_group,
};

static int cs5032_probe(struct i2c_client *client)
{
	struct iio_dev *indio_dev;
	struct cs5032_data *data;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EIO;

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	data->indio_dev = indio_dev;
	data->sampling_freq_hz = 5;
	data->delay_ms = CS5032_DEFAULT_DELAY_MS;
	data->auto_gain = CS5032_ALS_GAIN_1;
	mutex_init(&data->lock);
	mutex_init(&data->data_lock);
	INIT_DELAYED_WORK(&data->work, cs5032_work_func);
	i2c_set_clientdata(client, data);

	ret = devm_regulator_get_enable_optional(&client->dev, "vdd");
	if (ret < 0 && ret != -ENODEV)
		return dev_err_probe(&client->dev, ret,
				     "failed to get vdd supply\n");

	/* Soft-reset chip to verify I2C communication */
	ret = cs5032_set_mode(data, CS5032_SYS_RST_ENABLE);
	if (ret < 0) {
		dev_err(&client->dev, "failed to reset CS5032: %d\n", ret);
		return ret;
	}

	indio_dev->name = CS5032_LIGHT_NAME;
	indio_dev->info = &cs5032_iio_info;
	indio_dev->channels = cs5032_light_channels;
	indio_dev->num_channels = ARRAY_SIZE(cs5032_light_channels);
	indio_dev->modes = INDIO_DIRECT_MODE;

	ret = devm_iio_triggered_buffer_setup(&client->dev, indio_dev,
					      cs5032_pollfunc_boottime,
					      cs5032_trigger_handler, NULL);
	if (ret)
		return ret;

	data->trig = devm_iio_trigger_alloc(&client->dev, "%s-dev%d",
					    indio_dev->name,
					    iio_device_id(indio_dev));
	if (!data->trig)
		return -ENOMEM;

	data->trig->ops = &cs5032_trigger_ops;
	iio_trigger_set_drvdata(data->trig, indio_dev);

	ret = devm_iio_trigger_register(&client->dev, data->trig);
	if (ret)
		return ret;

	indio_dev->trig = iio_trigger_get(data->trig);
	iio_device_set_clock(indio_dev, CLOCK_BOOTTIME);

	ret = iio_device_register(indio_dev);
	if (ret)
		return ret;

	sensors_register(&data->light_dev, data, cs5032_sensor_attrs,
			 CS5032_MODULE_NAME);
	sensors_create_symlink(&indio_dev->dev.kobj, CS5032_MODULE_NAME);

	dev_info(&client->dev, "CS5032 ambient light sensor probed\n");
	return 0;
}

static void cs5032_remove(struct i2c_client *client)
{
	struct cs5032_data *data = i2c_get_clientdata(client);

	sensors_remove_symlink(&data->indio_dev->dev.kobj, CS5032_MODULE_NAME);
	sensors_unregister(data->light_dev, cs5032_sensor_attrs);
	iio_device_unregister(data->indio_dev);

	mutex_lock(&data->lock);
	cs5032_disable_locked(data);
	mutex_unlock(&data->lock);
}

static void cs5032_shutdown(struct i2c_client *client)
{
	struct cs5032_data *data = i2c_get_clientdata(client);

	mutex_lock(&data->lock);
	cs5032_disable_locked(data);
	mutex_unlock(&data->lock);
}

static int cs5032_suspend(struct device *dev)
{
	struct cs5032_data *data = dev_get_drvdata(dev);

	if (data->enabled)
		cancel_delayed_work_sync(&data->work);
	return 0;
}

static int cs5032_resume(struct device *dev)
{
	struct cs5032_data *data = dev_get_drvdata(dev);

	if (data->enabled)
		schedule_delayed_work(&data->work, msecs_to_jiffies(data->delay_ms));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cs5032_pm_ops, cs5032_suspend, cs5032_resume);

static const struct i2c_device_id cs5032_id[] = {
	{ "cs5032", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, cs5032_id);

static const struct of_device_id cs5032_of_match[] = {
	{ .compatible = "liteon,cs5032" },
	{ .compatible = "cs5032" },
	{ }
};
MODULE_DEVICE_TABLE(of, cs5032_of_match);

static struct i2c_driver cs5032_driver = {
	.driver = {
		.name = CS5032_MODEL_NAME,
		.of_match_table = cs5032_of_match,
		.pm = pm_sleep_ptr(&cs5032_pm_ops),
	},
	.probe = cs5032_probe,
	.remove = cs5032_remove,
	.shutdown = cs5032_shutdown,
	.id_table = cs5032_id,
};
module_i2c_driver(cs5032_driver);

MODULE_AUTHOR("Samsung Electronics");
MODULE_DESCRIPTION("Lite-On CS5032 RGB ambient light sensor IIO driver");
MODULE_LICENSE("GPL");
