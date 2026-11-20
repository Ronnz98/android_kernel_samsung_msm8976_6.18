// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Samsung /sys/class/sec helper for legacy vendor HAL sysfs paths
 * (sec_touchkey, fingerprint, camera, battery, panel, etc.).
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kdev_t.h>
#include <linux/mutex.h>
#include <linux/sec_sysfs.h>

struct class *sec_class;
EXPORT_SYMBOL(sec_class);

static DEFINE_MUTEX(sec_class_lock);
static unsigned int sec_dev_minor;

static int sec_class_ensure(void)
{
	int ret = 0;

	mutex_lock(&sec_class_lock);
	if (!sec_class) {
		sec_class = class_create("sec");
		if (IS_ERR(sec_class)) {
			ret = PTR_ERR(sec_class);
			sec_class = NULL;
		}
	}
	mutex_unlock(&sec_class_lock);
	return ret;
}

struct device *sec_device_create(void *drvdata, const char *fmt)
{
	struct device *dev;
	dev_t devt;
	int ret;

	ret = sec_class_ensure();
	if (ret)
		return ERR_PTR(ret);

	mutex_lock(&sec_class_lock);
	devt = MKDEV(0, ++sec_dev_minor);
	mutex_unlock(&sec_class_lock);

	dev = device_create(sec_class, NULL, devt, drvdata, "%s", fmt);
	if (IS_ERR(dev))
		pr_err("sec_sysfs: failed to create device %s (%ld)\n",
		       fmt, PTR_ERR(dev));
	return dev;
}
EXPORT_SYMBOL(sec_device_create);

void sec_device_destroy(dev_t devt)
{
	if (sec_class)
		device_destroy(sec_class, devt);
}
EXPORT_SYMBOL(sec_device_destroy);

static int __init sec_class_init(void)
{
	return sec_class_ensure();
}
arch_initcall(sec_class_init);
