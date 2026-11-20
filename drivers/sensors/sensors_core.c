// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Samsung sensors_core compatibility helper for 6.18
 *
 * Provides /sys/class/sensors/<sensor_name>/, /sys/class/sensors/sensor_dev/flush,
 * /sys/class/sensor_event/symlink/<sensor_name>, and the meta_event input device
 * expected by Samsung's userspace sensor HAL (sensors.msm8952.so) and init.qcom.rc.
 *
 * Ported from Samsung MSM8976 3.10 kernel (drivers/sensors/sensors_core.c).
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/sensor/sensors_core.h>
#include <linux/sysfs.h>

static struct class *sensors_class;
static struct class *sensors_event_class;
static struct device *symlink_dev;
static struct device *sensor_dev;
static struct input_dev *meta_input_dev;
static atomic_t sensor_count = ATOMIC_INIT(0);

int sensors_create_symlink(struct kobject *target, const char *name)
{
	int err;

	if (!symlink_dev || !target || !name)
		return -EINVAL;

	err = sysfs_create_link(&symlink_dev->kobj, target, name);
	if (err < 0)
		pr_err("sensors_core: symlink %s failed (%d)\n", name, err);

	return err;
}
EXPORT_SYMBOL_GPL(sensors_create_symlink);

void sensors_remove_symlink(struct kobject *target, const char *name)
{
	if (!symlink_dev || !target || !name)
		return;

	sysfs_delete_link(&symlink_dev->kobj, target, name);
}
EXPORT_SYMBOL_GPL(sensors_remove_symlink);

static ssize_t flush_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t size)
{
	s64 val;
	u8 sensor_type;

	if (kstrtoll(buf, 10, &val) < 0)
		return -EINVAL;

	sensor_type = (u8)val;
	if (meta_input_dev) {
		input_report_rel(meta_input_dev, REL_DIAL, 1);
		input_report_rel(meta_input_dev, REL_HWHEEL, sensor_type + 1);
		input_sync(meta_input_dev);
	}

	return size;
}

static DEVICE_ATTR_WO(flush);

int sensors_register(struct device **dev, void *drvdata,
		     struct device_attribute *attributes[], const char *name)
{
	struct device *d;
	int i;

	if (!sensors_class)
		return -ENODEV;

	d = device_create(sensors_class, NULL, 0, drvdata, "%s", name);
	if (IS_ERR(d))
		return PTR_ERR(d);

	for (i = 0; attributes && attributes[i]; i++) {
		if (device_create_file(d, attributes[i]) < 0)
			pr_err("sensors_core: failed to create attr %s on %s\n",
			       attributes[i]->attr.name, name);
	}

	atomic_inc(&sensor_count);
	if (dev)
		*dev = d;

	return 0;
}
EXPORT_SYMBOL_GPL(sensors_register);

void sensors_unregister(struct device *dev,
			struct device_attribute *attributes[])
{
	int i;

	if (!dev)
		return;

	for (i = 0; attributes && attributes[i]; i++)
		device_remove_file(dev, attributes[i]);

	device_unregister(dev);
	atomic_dec(&sensor_count);
}
EXPORT_SYMBOL_GPL(sensors_unregister);

static int __init sensors_class_init(void)
{
	int ret;

	sensors_class = class_create("sensors");
	if (IS_ERR(sensors_class)) {
		ret = PTR_ERR(sensors_class);
		sensors_class = NULL;
		return ret;
	}

	sensor_dev = device_create(sensors_class, NULL, 0, NULL, "sensor_dev");
	if (IS_ERR(sensor_dev)) {
		ret = PTR_ERR(sensor_dev);
		sensor_dev = NULL;
		goto err_destroy_sensors_class;
	}

	ret = device_create_file(sensor_dev, &dev_attr_flush);
	if (ret < 0)
		pr_warn("sensors_core: failed to create flush attr (%d)\n", ret);

	sensors_event_class = class_create("sensor_event");
	if (IS_ERR(sensors_event_class)) {
		ret = PTR_ERR(sensors_event_class);
		sensors_event_class = NULL;
		goto err_destroy_sensor_dev;
	}

	symlink_dev = device_create(sensors_event_class, NULL, 0, NULL, "symlink");
	if (IS_ERR(symlink_dev)) {
		ret = PTR_ERR(symlink_dev);
		symlink_dev = NULL;
		goto err_destroy_event_class;
	}

	meta_input_dev = input_allocate_device();
	if (meta_input_dev) {
		meta_input_dev->name = "meta_event";
		input_set_capability(meta_input_dev, EV_REL, REL_HWHEEL);
		input_set_capability(meta_input_dev, EV_REL, REL_DIAL);
		ret = input_register_device(meta_input_dev);
		if (ret) {
			input_free_device(meta_input_dev);
			meta_input_dev = NULL;
		} else {
			sensors_create_symlink(&meta_input_dev->dev.kobj,
					       meta_input_dev->name);
		}
	}

	return 0;

err_destroy_event_class:
	class_destroy(sensors_event_class);
	sensors_event_class = NULL;
err_destroy_sensor_dev:
	device_remove_file(sensor_dev, &dev_attr_flush);
	device_unregister(sensor_dev);
	sensor_dev = NULL;
err_destroy_sensors_class:
	class_destroy(sensors_class);
	sensors_class = NULL;
	return ret;
}

static void __exit sensors_class_exit(void)
{
	if (meta_input_dev) {
		sensors_remove_symlink(&meta_input_dev->dev.kobj,
				       meta_input_dev->name);
		input_unregister_device(meta_input_dev);
		meta_input_dev = NULL;
	}

	if (symlink_dev) {
		device_unregister(symlink_dev);
		symlink_dev = NULL;
	}
	if (sensors_event_class) {
		class_destroy(sensors_event_class);
		sensors_event_class = NULL;
	}
	if (sensor_dev) {
		device_remove_file(sensor_dev, &dev_attr_flush);
		device_unregister(sensor_dev);
		sensor_dev = NULL;
	}
	if (sensors_class) {
		class_destroy(sensors_class);
		sensors_class = NULL;
	}
}

subsys_initcall(sensors_class_init);
module_exit(sensors_class_exit);

MODULE_DESCRIPTION("Samsung sensors_core sysfs compatibility helper");
MODULE_AUTHOR("Samsung Electronics");
MODULE_LICENSE("GPL");
