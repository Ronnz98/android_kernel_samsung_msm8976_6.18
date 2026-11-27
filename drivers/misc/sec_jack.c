// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung headset jack & button detection driver (sec_jack) for 6.18.
 *
 * Uses GPIO detect (gpio119 on gts210vewifi), optional send/end key GPIO
 * (gpio35), and an IIO VADC channel (PM8950 MPP2) to distinguish 3-pole
 * headphones vs 4-pole headsets and decode inline headset button presses.
 *
 * Reports via standard Linux input_dev (SW_HEADPHONE_INSERT,
 * SW_MICROPHONE_INSERT, KEY_MEDIA/VOICECOMMAND/VOLUMEUP/VOLUMEDOWN),
 * extcon (EXTCON_JACK_HEADPHONE, EXTCON_JACK_MICROPHONE), and Samsung
 * /sys/class/audio/earjack/{state,key_state,mic_adc}.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/extcon-provider.h>
#include <linux/gpio/consumer.h>
#include <linux/iio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <sound/rt5659.h>

#define SEC_JACK_NO_DEVICE	0
#define SEC_JACK_HEADSET_4POLE	1
#define SEC_JACK_HEADSET_3POLE	2

#define MAX_ZONES		8

struct sec_jack_det_zone {
	u32 adc_high;
	u32 delay_ms;
	u32 jack_type;
};

struct sec_jack_but_zone {
	u32 keycode;
	u32 adc_low;
	u32 adc_high;
};

struct sec_jack_data {
	struct device *dev;
	struct gpio_desc *det_gpio;
	struct gpio_desc *key_gpio;
	struct iio_channel *adc_chan;
	struct input_dev *input;
	struct extcon_dev *edev;
	struct class *audio_class;
	struct device *sysfs_dev;

	struct mutex lock;
	struct delayed_work det_work;
	struct delayed_work key_work;

	u32 det_dbtime_ms;
	u32 key_dbtime_ms;

	struct sec_jack_det_zone det_zones[MAX_ZONES];
	unsigned int num_det_zones;
	struct sec_jack_but_zone but_zones[MAX_ZONES];
	unsigned int num_but_zones;

	int det_irq;
	int key_irq;
	bool key_irq_enabled;

	int jack_type;
	bool key_pressed;
	u32 pressed_code;
	int last_adc_mv;
};

static const unsigned int sec_jack_extcon_cables[] = {
	EXTCON_JACK_HEADPHONE,
	EXTCON_JACK_MICROPHONE,
	EXTCON_NONE,
};

static struct sec_jack_data *sec_jack_global;

static void sec_jack_redetect_cb(void)
{
	struct sec_jack_data *data = sec_jack_global;

	if (data)
		mod_delayed_work(system_wq, &data->det_work,
				 msecs_to_jiffies(200));
}

static int sec_jack_read_adc_mv(struct sec_jack_data *data)
{
	struct gpio_desc *mux;
	int val = 0, ret;

	if (!data->adc_chan)
		return 0;

	/* Select EAR_ADC on shared MPP2 analog mux (GPIO 143 high) */
	mux = gpiod_get_optional(data->dev, "mux", GPIOD_OUT_HIGH);
	if (IS_ERR(mux))
		dev_warn(data->dev, "mux gpio unavailable (%ld), reading ADC anyway\n",
			 PTR_ERR(mux));
	else if (mux)
		usleep_range(2000, 3000);

	ret = iio_read_channel_processed(data->adc_chan, &val);

	if (!IS_ERR_OR_NULL(mux))
		gpiod_put(mux);

	if (ret < 0)
		return ret;

	/* QCOM SPMI VADC processed output is always in microvolts */
	val /= 1000;

	data->last_adc_mv = val;
	return val;
}

static void sec_jack_report_state(struct sec_jack_data *data, int jack_type)
{
	bool hp = (jack_type == SEC_JACK_HEADSET_3POLE ||
		   jack_type == SEC_JACK_HEADSET_4POLE);
	bool mic = (jack_type == SEC_JACK_HEADSET_4POLE);

	if (data->jack_type == jack_type)
		return;

	data->jack_type = jack_type;

	input_report_switch(data->input, SW_HEADPHONE_INSERT, hp);
	input_report_switch(data->input, SW_MICROPHONE_INSERT, mic);
	input_sync(data->input);

	extcon_set_state_sync(data->edev, EXTCON_JACK_HEADPHONE, hp);
	extcon_set_state_sync(data->edev, EXTCON_JACK_MICROPHONE, mic);

	if (data->key_irq > 0) {
		if (mic && !data->key_irq_enabled) {
			enable_irq(data->key_irq);
			data->key_irq_enabled = true;
		} else if (!mic && data->key_irq_enabled) {
			disable_irq_nosync(data->key_irq);
			data->key_irq_enabled = false;
			if (data->key_pressed) {
				input_report_key(data->input, data->pressed_code, 0);
				input_sync(data->input);
				data->key_pressed = false;
			}
		}
	}

	dev_info(data->dev, "jack state -> %d (hp=%d mic=%d adc=%dmV)\n",
		 jack_type, hp, mic, data->last_adc_mv);
}

static void sec_jack_det_work_fn(struct work_struct *work)
{
	struct sec_jack_data *data = container_of(work, struct sec_jack_data,
						  det_work.work);
	int inserted, adc, i;
	int jack_type = SEC_JACK_HEADSET_3POLE;

	mutex_lock(&data->lock);
	inserted = gpiod_get_value_cansleep(data->det_gpio);
	if (inserted <= 0) {
		rt5659_sec_jack_set_micbias(false);
		sec_jack_report_state(data, SEC_JACK_NO_DEVICE);
		mutex_unlock(&data->lock);
		return;
	}

	/* Power MICBIAS1 + LDO2 before sampling VADC so 4-pole headsets bias properly */
	rt5659_sec_jack_set_micbias(true);
	msleep(100);

	adc = sec_jack_read_adc_mv(data);
	if (adc >= 0 && data->num_det_zones) {
		for (i = 0; i < data->num_det_zones; i++) {
			if (adc <= data->det_zones[i].adc_high) {
				jack_type = data->det_zones[i].jack_type;
				break;
			}
		}
	}
	dev_info(data->dev, "detect sample: adc=%dmV -> jack_type=%d\n",
		 adc, jack_type);

	/* Keep MICBIAS1 enabled for 4-pole headsets (mic + inline buttons) */
	if (jack_type != SEC_JACK_HEADSET_4POLE)
		rt5659_sec_jack_set_micbias(false);

	sec_jack_report_state(data, jack_type);
	mutex_unlock(&data->lock);
}

static void sec_jack_key_work_fn(struct work_struct *work)
{
	struct sec_jack_data *data = container_of(work, struct sec_jack_data,
						  key_work.work);
	int pressed, adc, i;

	mutex_lock(&data->lock);
	if (data->jack_type != SEC_JACK_HEADSET_4POLE || !data->key_gpio) {
		mutex_unlock(&data->lock);
		return;
	}

	pressed = gpiod_get_value_cansleep(data->key_gpio);
	if (pressed > 0 && !data->key_pressed) {
		adc = sec_jack_read_adc_mv(data);
		if (adc >= 0) {
			for (i = 0; i < data->num_but_zones; i++) {
				if (adc >= data->but_zones[i].adc_low &&
				    adc <= data->but_zones[i].adc_high) {
					data->pressed_code = data->but_zones[i].keycode;
					data->key_pressed = true;
					input_report_key(data->input, data->pressed_code, 1);
					input_sync(data->input);
					break;
				}
			}
		}
	} else if (pressed <= 0 && data->key_pressed) {
		input_report_key(data->input, data->pressed_code, 0);
		input_sync(data->input);
		data->key_pressed = false;
	}
	mutex_unlock(&data->lock);
}

static irqreturn_t sec_jack_det_irq(int irq, void *dev_id)
{
	struct sec_jack_data *data = dev_id;

	mod_delayed_work(system_wq, &data->det_work,
			 msecs_to_jiffies(data->det_dbtime_ms));
	return IRQ_HANDLED;
}

static irqreturn_t sec_jack_key_irq(int irq, void *dev_id)
{
	struct sec_jack_data *data = dev_id;

	mod_delayed_work(system_wq, &data->key_work,
			 msecs_to_jiffies(data->key_dbtime_ms));
	return IRQ_HANDLED;
}

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct sec_jack_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", data->jack_type);
}
static DEVICE_ATTR_RO(state);

static ssize_t key_state_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct sec_jack_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", data->key_pressed ? 1 : 0);
}
static DEVICE_ATTR_RO(key_state);

static ssize_t mic_adc_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct sec_jack_data *data = dev_get_drvdata(dev);
	bool temp_bias;
	int adc;

	mutex_lock(&data->lock);
	temp_bias = (data->jack_type != SEC_JACK_HEADSET_4POLE);
	if (temp_bias) {
		rt5659_sec_jack_set_micbias(true);
		msleep(50);
	}
	adc = sec_jack_read_adc_mv(data);
	if (temp_bias)
		rt5659_sec_jack_set_micbias(false);
	mutex_unlock(&data->lock);

	return sysfs_emit(buf, "%d\n", adc < 0 ? 0 : adc);
}
static DEVICE_ATTR_RO(mic_adc);

static struct attribute *sec_jack_attrs[] = {
	&dev_attr_state.attr,
	&dev_attr_key_state.attr,
	&dev_attr_mic_adc.attr,
	NULL,
};
ATTRIBUTE_GROUPS(sec_jack);

static int sec_jack_parse_dt(struct sec_jack_data *data)
{
	struct device_node *np = data->dev->of_node;
	u32 vals[MAX_ZONES * 3];
	int count, i;

	data->det_dbtime_ms = 100;
	data->key_dbtime_ms = 30;
	of_property_read_u32(np, "samsung,det-dbtime-ms", &data->det_dbtime_ms);
	of_property_read_u32(np, "samsung,key-dbtime-ms", &data->key_dbtime_ms);

	count = of_property_count_u32_elems(np, "samsung,det-zones");
	if (count > 0 && (count % 3) == 0) {
		count = min(count, MAX_ZONES * 3);
		if (!of_property_read_u32_array(np, "samsung,det-zones", vals, count)) {
			data->num_det_zones = count / 3;
			for (i = 0; i < data->num_det_zones; i++) {
				data->det_zones[i].adc_high = vals[i * 3];
				data->det_zones[i].delay_ms = vals[i * 3 + 1];
				data->det_zones[i].jack_type = vals[i * 3 + 2];
			}
		}
	}

	count = of_property_count_u32_elems(np, "samsung,but-zones");
	if (count > 0 && (count % 3) == 0) {
		count = min(count, MAX_ZONES * 3);
		if (!of_property_read_u32_array(np, "samsung,but-zones", vals, count)) {
			data->num_but_zones = count / 3;
			for (i = 0; i < data->num_but_zones; i++) {
				data->but_zones[i].keycode = vals[i * 3];
				data->but_zones[i].adc_low = vals[i * 3 + 1];
				data->but_zones[i].adc_high = vals[i * 3 + 2];
			}
		}
	}

	return 0;
}

static int sec_jack_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sec_jack_data *data;
	int ret, i;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->dev = dev;
	mutex_init(&data->lock);
	INIT_DELAYED_WORK(&data->det_work, sec_jack_det_work_fn);
	INIT_DELAYED_WORK(&data->key_work, sec_jack_key_work_fn);
	platform_set_drvdata(pdev, data);

	sec_jack_parse_dt(data);

	data->det_gpio = devm_gpiod_get(dev, "detect", GPIOD_IN);
	if (IS_ERR(data->det_gpio))
		return dev_err_probe(dev, PTR_ERR(data->det_gpio),
				     "failed to get detect gpio\n");

	data->key_gpio = devm_gpiod_get_optional(dev, "key", GPIOD_IN);
	if (IS_ERR(data->key_gpio))
		return dev_err_probe(dev, PTR_ERR(data->key_gpio),
				     "failed to get key gpio\n");

	data->adc_chan = devm_iio_channel_get(dev, "mic_adc");
	if (IS_ERR(data->adc_chan)) {
		if (PTR_ERR(data->adc_chan) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		dev_warn(dev, "mic_adc channel unavailable (%ld), 3-pole fallback\n",
			 PTR_ERR(data->adc_chan));
		data->adc_chan = NULL;
	}

	data->input = devm_input_allocate_device(dev);
	if (!data->input)
		return -ENOMEM;

	data->input->name = "sec_jack";
	data->input->id.bustype = BUS_HOST;
	input_set_capability(data->input, EV_SW, SW_HEADPHONE_INSERT);
	input_set_capability(data->input, EV_SW, SW_MICROPHONE_INSERT);
	for (i = 0; i < data->num_but_zones; i++)
		input_set_capability(data->input, EV_KEY, data->but_zones[i].keycode);

	ret = input_register_device(data->input);
	if (ret)
		return ret;

	data->edev = devm_extcon_dev_allocate(dev, sec_jack_extcon_cables);
	if (IS_ERR(data->edev))
		return PTR_ERR(data->edev);

	ret = devm_extcon_dev_register(dev, data->edev);
	if (ret)
		return ret;

	data->det_irq = gpiod_to_irq(data->det_gpio);
	if (data->det_irq < 0)
		return data->det_irq;

	ret = devm_request_threaded_irq(dev, data->det_irq, NULL, sec_jack_det_irq,
					IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
					IRQF_ONESHOT, "sec_jack_det", data);
	if (ret)
		return ret;

	if (data->key_gpio) {
		data->key_irq = gpiod_to_irq(data->key_gpio);
		if (data->key_irq > 0) {
			ret = devm_request_threaded_irq(dev, data->key_irq, NULL,
							sec_jack_key_irq,
							IRQF_TRIGGER_RISING |
							IRQF_TRIGGER_FALLING |
							IRQF_ONESHOT | IRQF_NO_AUTOEN,
							"sec_jack_key", data);
			if (ret)
				return ret;
		}
	}

	data->audio_class = class_create("audio");
	if (!IS_ERR(data->audio_class)) {
		data->sysfs_dev = device_create_with_groups(data->audio_class, dev,
							    0, data, sec_jack_groups,
							    "earjack");
		if (IS_ERR(data->sysfs_dev))
			data->sysfs_dev = NULL;
	} else {
		data->audio_class = NULL;
	}

	sec_jack_global = data;
	rt5659_register_jack_redetect(sec_jack_redetect_cb);

	/* Run an initial detect pass for headsets plugged in at boot */
	schedule_delayed_work(&data->det_work, msecs_to_jiffies(data->det_dbtime_ms));
	return 0;
}

static void sec_jack_remove(struct platform_device *pdev)
{
	struct sec_jack_data *data = platform_get_drvdata(pdev);

	rt5659_register_jack_redetect(NULL);
	sec_jack_global = NULL;
	cancel_delayed_work_sync(&data->det_work);
	cancel_delayed_work_sync(&data->key_work);
	if (data->sysfs_dev)
		device_unregister(data->sysfs_dev);
	if (data->audio_class)
		class_destroy(data->audio_class);
}

static const struct of_device_id sec_jack_of_match[] = {
	{ .compatible = "samsung,sec-jack" },
	{ }
};
MODULE_DEVICE_TABLE(of, sec_jack_of_match);

static struct platform_driver sec_jack_driver = {
	.probe = sec_jack_probe,
	.remove = sec_jack_remove,
	.driver = {
		.name = "sec_jack",
		.of_match_table = sec_jack_of_match,
	},
};
module_platform_driver(sec_jack_driver);

MODULE_DESCRIPTION("Samsung headset jack detection driver");
MODULE_LICENSE("GPL");
