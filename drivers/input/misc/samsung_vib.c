// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung GP-clock PWM haptic vibrator driver (ISA1000 / LRA)
 *
 * Ported from Samsung MSM8976 3.10 kernel (drivers/motor/ss_vibrator.c)
 * to Linux 6.18.
 *
 * Exposes:
 *  - /sys/class/timed_output/vibrator/{enable,intensity} for LineageOS
 *    Samsung vibrator HAL (android.hardware.vibrator-service.samsung)
 *  - /sys/class/leds/vibrator/{brightness,duration,activate,state} for
 *    generic Android LED vibrator HALs
 *  - Standard Linux FF_RUMBLE input device ("samsung_vib")
 *  - /sys/class/sec/vib/vib_tuning via sec_sysfs
 *
 * Copyright (C) 2016 Samsung Electronics / The Linux Foundation
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/input.h>
#include <linux/io.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_qos.h>
#include <linux/pm_wakeup.h>
#include <linux/sec_sysfs.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define VIB_DEFAULT_TIMEOUT_MS	10000
#define VIB_MAX_INTENSITY	10000
#define VIB_DEFAULT_GP_CLK	0x01854000
#define VIB_GP_CLK_SIZE		0x28

#define GP_CLK_M_DEFAULT	3
#define GP_CLK_N_DEFAULT	137
#define MOTOR_STRENGTH_DEFAULT	96
#define MOTOR_MIN_STRENGTH_PCT	54
#define PM_QOS_NONIDLE_VALUE	300

/* GCC CAMSS GP0 / GPx register offsets */
#define GP_CMD_RCGR		0x00
#define GP_CFG_RCGR		0x04
#define GP_M_REG		0x08
#define GP_N_REG		0x0c
#define GP_D_REG		0x10
#define GP_CBCR			0x18

#define GP_CMD_UPDATE		BIT(0)
#define GP_CMD_ROOT_EN		BIT(1)
#define GP_CBCR_CLK_ENABLE	BIT(0)

#define GP_CFG_SRC_DIV_MASK	GENMASK(4, 0)
#define GP_CFG_SRC_SEL_MASK	GENMASK(10, 8)
#define GP_CFG_MODE_MASK	GENMASK(13, 12)
#define GP_MND_MASK		GENMASK(7, 0)

struct samsung_vib {
	struct device *dev;
	void __iomem *gp_base;
	u32 gp_clk_addr;

	struct gpio_desc *en_gpio;
	struct gpio_desc *pwm_gpio;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_active;
	struct pinctrl_state *pins_suspend;

	struct hrtimer vib_timer;
	struct work_struct work;
	struct workqueue_struct *wq;
	struct mutex lock;

	struct wakeup_source *wake_src;
	struct pm_qos_request pm_qos_req;

	struct class *timed_class;
	struct device *timed_dev;
	struct device *sec_vib_dev;
	struct led_classdev led_cdev;
	struct input_dev *input_dev;

	u32 chip_model;
	u32 gp_m;
	u32 gp_n;
	u32 gp_d;
	u32 gp_pwm_mul;
	u32 motor_strength;
	u32 motor_min_strength;

	int state;
	int timevalue_ms;
	int intensity;
	int led_duration_ms;
	int led_state;
	bool active;
};

static void gp_reg_update(void __iomem *base, u32 offset, u32 mask, u32 val)
{
	u32 cur = readl(base + offset);

	cur = (cur & ~mask) | (val & mask);
	writel(cur, base + offset);
}

static void samsung_vib_pwm_onoff(struct samsung_vib *vib, bool on)
{
	if (!vib->gp_base)
		return;

	if (on) {
		gp_reg_update(vib->gp_base, GP_CMD_RCGR, GP_CMD_UPDATE, GP_CMD_UPDATE);
		gp_reg_update(vib->gp_base, GP_CMD_RCGR, GP_CMD_ROOT_EN, GP_CMD_ROOT_EN);
		gp_reg_update(vib->gp_base, GP_CBCR, GP_CBCR_CLK_ENABLE, GP_CBCR_CLK_ENABLE);
	} else {
		gp_reg_update(vib->gp_base, GP_CMD_RCGR, GP_CMD_UPDATE, 0);
		gp_reg_update(vib->gp_base, GP_CMD_RCGR, GP_CMD_ROOT_EN, 0);
		gp_reg_update(vib->gp_base, GP_CBCR, GP_CBCR_CLK_ENABLE, 0);
	}
}

static void samsung_vib_set_pwm_freq(struct samsung_vib *vib, int level)
{
	s32 calc_d;

	if (!vib->gp_base)
		return;

	/* SRC_SEL = 0 (CXO), SRC_DIV = 31 (Div 16), MODE = 2 (dual-edge MND) */
	gp_reg_update(vib->gp_base, GP_CFG_RCGR, GP_CFG_SRC_SEL_MASK, 0 << 8);
	gp_reg_update(vib->gp_base, GP_CFG_RCGR, GP_CFG_SRC_DIV_MASK, 31);
	gp_reg_update(vib->gp_base, GP_CFG_RCGR, GP_CFG_MODE_MASK, 2 << 12);

	gp_reg_update(vib->gp_base, GP_M_REG, GP_MND_MASK, vib->gp_m);

	if (level > 0) {
		calc_d = (s32)vib->gp_n - ((level * (s32)vib->gp_pwm_mul) >> 8);
		calc_d = calc_d * (s32)vib->motor_strength / 100;
		if (calc_d < (s32)vib->motor_min_strength)
			calc_d = (s32)vib->motor_min_strength;
	} else {
		s32 max_delta = (s32)vib->gp_n * (s32)vib->motor_strength / 100;

		calc_d = ((level * (s32)vib->gp_pwm_mul) >> 8) + (s32)vib->gp_d;
		if ((s32)vib->gp_n - calc_d > max_delta)
			calc_d = (s32)vib->gp_n - max_delta;
	}

	gp_reg_update(vib->gp_base, GP_D_REG, GP_MND_MASK,
		      (u32)(~((s16)calc_d << 1)));
	gp_reg_update(vib->gp_base, GP_N_REG, GP_MND_MASK,
		      (u32)(~(vib->gp_n - vib->gp_m)));
}

static void samsung_vib_apply_intensity(struct samsung_vib *vib, int intensity)
{
	int level;

	if (intensity <= 0) {
		samsung_vib_pwm_onoff(vib, false);
		return;
	}

	if (intensity >= VIB_MAX_INTENSITY)
		level = 1;
	else
		level = (VIB_MAX_INTENSITY - intensity) / 79;

	samsung_vib_set_pwm_freq(vib, level);
	samsung_vib_pwm_onoff(vib, true);
}

static void samsung_vib_set_hw(struct samsung_vib *vib, bool on, int duration_ms)
{
	if (on && vib->intensity > 0) {
		if (!vib->active) {
			if (vib->wake_src)
				__pm_stay_awake(vib->wake_src);
			cpu_latency_qos_update_request(&vib->pm_qos_req,
						       PM_QOS_NONIDLE_VALUE);
			if (vib->pinctrl && !IS_ERR_OR_NULL(vib->pins_active))
				pinctrl_select_state(vib->pinctrl, vib->pins_active);
			samsung_vib_apply_intensity(vib, vib->intensity);
			if (vib->en_gpio)
				gpiod_set_value_cansleep(vib->en_gpio, 1);
			vib->active = true;
		} else {
			samsung_vib_apply_intensity(vib, vib->intensity);
		}

		if (duration_ms > 0) {
			hrtimer_start(&vib->vib_timer,
				      ms_to_ktime(duration_ms),
				      HRTIMER_MODE_REL);
		}
	} else {
		if (vib->active) {
			if (vib->en_gpio)
				gpiod_set_value_cansleep(vib->en_gpio, 0);
			samsung_vib_pwm_onoff(vib, false);
			if (vib->pinctrl && !IS_ERR_OR_NULL(vib->pins_suspend))
				pinctrl_select_state(vib->pinctrl, vib->pins_suspend);
			if (vib->pwm_gpio)
				gpiod_set_value_cansleep(vib->pwm_gpio, 0);
			cpu_latency_qos_update_request(&vib->pm_qos_req,
						       PM_QOS_DEFAULT_VALUE);
			if (vib->wake_src)
				__pm_relax(vib->wake_src);
			vib->active = false;
		}
	}
}

static void samsung_vib_work(struct work_struct *work)
{
	struct samsung_vib *vib = container_of(work, struct samsung_vib, work);

	mutex_lock(&vib->lock);
	samsung_vib_set_hw(vib, !!vib->state, vib->timevalue_ms);
	mutex_unlock(&vib->lock);
}

static enum hrtimer_restart samsung_vib_timer_func(struct hrtimer *timer)
{
	struct samsung_vib *vib = container_of(timer, struct samsung_vib, vib_timer);

	vib->state = 0;
	vib->timevalue_ms = 0;
	queue_work(vib->wq, &vib->work);

	return HRTIMER_NORESTART;
}

static void samsung_vib_schedule(struct samsung_vib *vib, int duration_ms)
{
	mutex_lock(&vib->lock);
	hrtimer_cancel(&vib->vib_timer);

	if (duration_ms <= 0) {
		vib->state = 0;
		vib->timevalue_ms = 0;
	} else {
		if (duration_ms > VIB_DEFAULT_TIMEOUT_MS)
			duration_ms = VIB_DEFAULT_TIMEOUT_MS;
		vib->state = 1;
		vib->timevalue_ms = duration_ms;
	}
	mutex_unlock(&vib->lock);

	queue_work(vib->wq, &vib->work);
}

/* /sys/class/timed_output/vibrator/{enable,intensity} */
static ssize_t enable_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct samsung_vib *vib = dev_get_drvdata(dev);
	int remaining_ms = 0;

	if (hrtimer_active(&vib->vib_timer))
		remaining_ms = ktime_to_ms(hrtimer_get_remaining(&vib->vib_timer));

	return sysfs_emit(buf, "%d\n", remaining_ms);
}

static ssize_t enable_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct samsung_vib *vib = dev_get_drvdata(dev);
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;

	samsung_vib_schedule(vib, val);
	return count;
}

static ssize_t intensity_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct samsung_vib *vib = dev_get_drvdata(dev);

	return sysfs_emit(buf, "intensity: %u\n", vib->intensity);
}

static ssize_t intensity_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct samsung_vib *vib = dev_get_drvdata(dev);
	int val, ret;

	ret = kstrtoint(buf, 0, &val);
	if (ret)
		return ret;

	if (val < 0 || val > VIB_MAX_INTENSITY)
		return -EINVAL;

	mutex_lock(&vib->lock);
	vib->intensity = val;
	if (vib->active)
		samsung_vib_apply_intensity(vib, val);
	mutex_unlock(&vib->lock);

	return count;
}

static DEVICE_ATTR_RW(enable);
static DEVICE_ATTR_RW(intensity);

static struct attribute *timed_vib_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_intensity.attr,
	NULL,
};
ATTRIBUTE_GROUPS(timed_vib);

/* /sys/class/sec/vib/vib_tuning */
static ssize_t vib_tuning_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct samsung_vib *vib = dev_get_drvdata(dev);

	return sysfs_emit(buf,
			  "gp_m %u, gp_n %u, gp_d %u, pwm_mul %u, strength %u, min_str %u\n",
			  vib->gp_m, vib->gp_n, vib->gp_d,
			  vib->gp_pwm_mul, vib->motor_strength,
			  vib->motor_min_strength);
}

static ssize_t vib_tuning_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct samsung_vib *vib = dev_get_drvdata(dev);
	u32 temp_m, temp_n, temp_str;

	if (sscanf(buf, "%u %u %u", &temp_m, &temp_n, &temp_str) != 3)
		return -EINVAL;

	mutex_lock(&vib->lock);
	vib->gp_m = temp_m;
	vib->gp_n = temp_n;
	vib->gp_d = temp_n / 2;
	vib->gp_pwm_mul = temp_n;
	vib->motor_strength = temp_str;
	vib->motor_min_strength = temp_n * MOTOR_MIN_STRENGTH_PCT / 100;
	mutex_unlock(&vib->lock);

	return count;
}

static DEVICE_ATTR_RW(vib_tuning);

/* /sys/class/leds/vibrator/{brightness,duration,activate,state} */
static void samsung_vib_led_set(struct led_classdev *cdev,
				enum led_brightness value)
{
	struct samsung_vib *vib = container_of(cdev, struct samsung_vib, led_cdev);

	if (value == LED_OFF)
		samsung_vib_schedule(vib, 0);
	else
		samsung_vib_schedule(vib, vib->led_duration_ms ?: 10);
}

static ssize_t duration_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct samsung_vib *vib = container_of(cdev, struct samsung_vib, led_cdev);

	return sysfs_emit(buf, "%d\n", vib->led_duration_ms);
}

static ssize_t duration_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct samsung_vib *vib = container_of(cdev, struct samsung_vib, led_cdev);
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret || val < 0)
		return -EINVAL;

	vib->led_duration_ms = min(val, VIB_DEFAULT_TIMEOUT_MS);
	return count;
}

static ssize_t activate_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct samsung_vib *vib = container_of(cdev, struct samsung_vib, led_cdev);

	return sysfs_emit(buf, "%d\n", vib->active ? 1 : 0);
}

static ssize_t activate_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct samsung_vib *vib = container_of(cdev, struct samsung_vib, led_cdev);
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;

	samsung_vib_schedule(vib, val ? vib->led_duration_ms : 0);
	return count;
}

static ssize_t state_show(struct device *dev,
			  struct device_attribute *attr, char *buf)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct samsung_vib *vib = container_of(cdev, struct samsung_vib, led_cdev);

	return sysfs_emit(buf, "%d\n", vib->led_state);
}

static ssize_t state_store(struct device *dev,
			   struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct led_classdev *cdev = dev_get_drvdata(dev);
	struct samsung_vib *vib = container_of(cdev, struct samsung_vib, led_cdev);
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;

	vib->led_state = !!val;
	if (!vib->led_state)
		samsung_vib_schedule(vib, 0);
	return count;
}

static DEVICE_ATTR_RW(duration);
static DEVICE_ATTR_RW(activate);
static DEVICE_ATTR_RW(state);

static struct attribute *led_vib_attrs[] = {
	&dev_attr_duration.attr,
	&dev_attr_activate.attr,
	&dev_attr_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(led_vib);

/* Standard Linux FF_RUMBLE input device */
static int samsung_vib_ff_play(struct input_dev *dev, void *data,
			       struct ff_effect *effect)
{
	struct samsung_vib *vib = input_get_drvdata(dev);
	u32 level;

	level = max(effect->u.rumble.strong_magnitude,
		    effect->u.rumble.weak_magnitude);
	if (level) {
		int duration = effect->replay.length ? effect->replay.length : 100;

		vib->intensity = (level * VIB_MAX_INTENSITY) / 0xffff;
		if (vib->intensity < 1)
			vib->intensity = 1;
		samsung_vib_schedule(vib, duration);
	} else {
		samsung_vib_schedule(vib, 0);
	}

	return 0;
}

static void samsung_vib_input_close(struct input_dev *dev)
{
	struct samsung_vib *vib = input_get_drvdata(dev);

	samsung_vib_schedule(vib, 0);
}

static int samsung_vib_parse_dt(struct samsung_vib *vib)
{
	struct device *dev = vib->dev;
	struct device_node *np = dev->of_node;

	vib->en_gpio = devm_gpiod_get_optional(dev, "vib-en", GPIOD_OUT_LOW);
	if (IS_ERR(vib->en_gpio))
		return dev_err_probe(dev, PTR_ERR(vib->en_gpio),
				     "failed to get vib-en-gpios\n");

	vib->pwm_gpio = devm_gpiod_get_optional(dev, "vib-pwm", GPIOD_ASIS);
	if (IS_ERR(vib->pwm_gpio))
		return dev_err_probe(dev, PTR_ERR(vib->pwm_gpio),
				     "failed to get vib-pwm-gpios\n");

	if (of_property_read_u32(np, "samsung,chip_model", &vib->chip_model))
		vib->chip_model = 2;
	if (of_property_read_u32(np, "samsung,gp_clk", &vib->gp_clk_addr))
		vib->gp_clk_addr = VIB_DEFAULT_GP_CLK;
	if (of_property_read_u32(np, "samsung,m_default", &vib->gp_m))
		vib->gp_m = GP_CLK_M_DEFAULT;
	if (of_property_read_u32(np, "samsung,n_default", &vib->gp_n))
		vib->gp_n = GP_CLK_N_DEFAULT;
	if (of_property_read_u32(np, "samsung,motor_strength", &vib->motor_strength))
		vib->motor_strength = MOTOR_STRENGTH_DEFAULT;

	vib->gp_d = vib->gp_n / 2;
	vib->gp_pwm_mul = vib->gp_n;
	vib->motor_min_strength = vib->gp_n * MOTOR_MIN_STRENGTH_PCT / 100;

	vib->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(vib->pinctrl)) {
		vib->pinctrl = NULL;
	} else {
		vib->pins_active = pinctrl_lookup_state(vib->pinctrl,
							"tlmm_motor_active");
		vib->pins_suspend = pinctrl_lookup_state(vib->pinctrl,
							 "tlmm_motor_suspend");
	}

	return 0;
}

static int samsung_vib_probe(struct platform_device *pdev)
{
	struct samsung_vib *vib;
	int ret;

	vib = devm_kzalloc(&pdev->dev, sizeof(*vib), GFP_KERNEL);
	if (!vib)
		return -ENOMEM;

	vib->dev = &pdev->dev;
	vib->intensity = VIB_MAX_INTENSITY;
	vib->led_duration_ms = 10;
	vib->led_state = 1;
	mutex_init(&vib->lock);
	INIT_WORK(&vib->work, samsung_vib_work);
	hrtimer_setup(&vib->vib_timer, samsung_vib_timer_func,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	ret = samsung_vib_parse_dt(vib);
	if (ret)
		return ret;

	/*
	 * Map the GCC CAMSS GP0 M/N/D clock registers directly (0x01854000)
	 * without requesting the enclosing GCC memory region.
	 */
	vib->gp_base = devm_ioremap(&pdev->dev, vib->gp_clk_addr, VIB_GP_CLK_SIZE);
	if (!vib->gp_base)
		return -ENOMEM;

	vib->wq = alloc_ordered_workqueue("samsung_vib", 0);
	if (!vib->wq)
		return -ENOMEM;

	vib->wake_src = wakeup_source_register(&pdev->dev, "vib_present");
	cpu_latency_qos_add_request(&vib->pm_qos_req, PM_QOS_DEFAULT_VALUE);
	platform_set_drvdata(pdev, vib);

	/* Ensure motor starts off */
	samsung_vib_pwm_onoff(vib, false);
	if (vib->pinctrl && !IS_ERR_OR_NULL(vib->pins_suspend))
		pinctrl_select_state(vib->pinctrl, vib->pins_suspend);

	/* 1. Legacy Android/Samsung timed_output sysfs */
	vib->timed_class = class_create("timed_output");
	if (!IS_ERR(vib->timed_class)) {
		vib->timed_dev = device_create_with_groups(vib->timed_class,
							   &pdev->dev, 0, vib,
							   timed_vib_groups,
							   "vibrator");
		if (IS_ERR(vib->timed_dev)) {
			dev_warn(&pdev->dev, "failed to create timed_output/vibrator\n");
			vib->timed_dev = NULL;
		}
	} else {
		vib->timed_class = NULL;
	}

	/* 2. Samsung factory tuning sysfs (/sys/class/sec/vib/vib_tuning) */
	vib->sec_vib_dev = sec_device_create(vib, "vib");
	if (!IS_ERR(vib->sec_vib_dev)) {
		if (device_create_file(vib->sec_vib_dev, &dev_attr_vib_tuning))
			dev_warn(&pdev->dev, "failed to create vib_tuning attr\n");
	} else {
		vib->sec_vib_dev = NULL;
	}

	/* 3. Standard Android LED vibrator class (/sys/class/leds/vibrator) */
	vib->led_cdev.name = "vibrator";
	vib->led_cdev.max_brightness = LED_FULL;
	vib->led_cdev.brightness_set = samsung_vib_led_set;
	vib->led_cdev.groups = led_vib_groups;
	ret = devm_led_classdev_register(&pdev->dev, &vib->led_cdev);
	if (ret)
		dev_warn(&pdev->dev, "failed to register vibrator LED class: %d\n", ret);

	/* 4. Standard Linux FF_RUMBLE input device */
	vib->input_dev = devm_input_allocate_device(&pdev->dev);
	if (vib->input_dev) {
		vib->input_dev->name = "samsung_vib";
		vib->input_dev->id.bustype = BUS_HOST;
		vib->input_dev->close = samsung_vib_input_close;
		input_set_drvdata(vib->input_dev, vib);
		input_set_capability(vib->input_dev, EV_FF, FF_RUMBLE);

		ret = input_ff_create_memless(vib->input_dev, NULL,
					      samsung_vib_ff_play);
		if (!ret) {
			ret = input_register_device(vib->input_dev);
			if (ret)
				dev_warn(&pdev->dev,
					 "failed to register FF input dev: %d\n", ret);
		}
	}

	dev_info(&pdev->dev,
		 "Samsung GP-clock vibrator probed (gp=0x%08x, M=%u, N=%u, str=%u)\n",
		 vib->gp_clk_addr, vib->gp_m, vib->gp_n, vib->motor_strength);
	return 0;
}

static void samsung_vib_remove(struct platform_device *pdev)
{
	struct samsung_vib *vib = platform_get_drvdata(pdev);

	hrtimer_cancel(&vib->vib_timer);
	cancel_work_sync(&vib->work);

	mutex_lock(&vib->lock);
	samsung_vib_set_hw(vib, false, 0);
	mutex_unlock(&vib->lock);

	if (vib->sec_vib_dev) {
		device_remove_file(vib->sec_vib_dev, &dev_attr_vib_tuning);
		sec_device_destroy(vib->sec_vib_dev->devt);
	}
	if (vib->timed_dev)
		device_unregister(vib->timed_dev);
	if (vib->timed_class)
		class_destroy(vib->timed_class);

	cpu_latency_qos_remove_request(&vib->pm_qos_req);
	if (vib->wake_src)
		wakeup_source_unregister(vib->wake_src);
	destroy_workqueue(vib->wq);
}

static int samsung_vib_suspend(struct device *dev)
{
	struct samsung_vib *vib = dev_get_drvdata(dev);

	hrtimer_cancel(&vib->vib_timer);
	cancel_work_sync(&vib->work);

	mutex_lock(&vib->lock);
	vib->state = 0;
	vib->timevalue_ms = 0;
	samsung_vib_set_hw(vib, false, 0);
	mutex_unlock(&vib->lock);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(samsung_vib_pm_ops, samsung_vib_suspend, NULL);

static const struct of_device_id samsung_vib_of_match[] = {
	{ .compatible = "samsung_vib" },
	{ .compatible = "samsung,isa1000-vib" },
	{ }
};
MODULE_DEVICE_TABLE(of, samsung_vib_of_match);

static struct platform_driver samsung_vib_driver = {
	.driver = {
		.name = "samsung_vib",
		.of_match_table = samsung_vib_of_match,
		.pm = pm_sleep_ptr(&samsung_vib_pm_ops),
	},
	.probe = samsung_vib_probe,
	.remove = samsung_vib_remove,
};
module_platform_driver(samsung_vib_driver);

MODULE_AUTHOR("Samsung Electronics");
MODULE_DESCRIPTION("Samsung GP-clock PWM haptic vibrator driver");
MODULE_LICENSE("GPL");
