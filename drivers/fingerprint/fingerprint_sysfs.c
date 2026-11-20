// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung fingerprint sysfs class (/sys/class/fingerprint)
 *
 * Ported from Samsung MSM8976 3.10 kernel (drivers/fingerprint/fingerprint_sysfs.c).
 *
 * Copyright (C) 2013 Samsung Electronics. All rights reserved.
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/module.h>

#include "fingerprint.h"

static struct class *fingerprint_class;

int fingerprint_register(struct device **dev, void *drvdata,
			 struct device_attribute *attributes[],
			 const char *name)
{
	struct device *d;
	int i;

	if (!fingerprint_class)
		return -ENODEV;

	d = device_create(fingerprint_class, NULL, 0, drvdata, "%s", name);
	if (IS_ERR(d))
		return PTR_ERR(d);

	for (i = 0; attributes && attributes[i]; i++) {
		if (device_create_file(d, attributes[i]) < 0)
			pr_err("fingerprint: failed to create attr %s\n",
			       attributes[i]->attr.name);
	}

	if (dev)
		*dev = d;

	return 0;
}
EXPORT_SYMBOL_GPL(fingerprint_register);

void fingerprint_unregister(struct device *dev,
			    struct device_attribute *attributes[])
{
	int i;

	if (!dev)
		return;

	for (i = 0; attributes && attributes[i]; i++)
		device_remove_file(dev, attributes[i]);

	device_unregister(dev);
}
EXPORT_SYMBOL_GPL(fingerprint_unregister);

static int __init fingerprint_class_init(void)
{
	fingerprint_class = class_create("fingerprint");
	if (IS_ERR(fingerprint_class)) {
		int ret = PTR_ERR(fingerprint_class);

		fingerprint_class = NULL;
		return ret;
	}

	return 0;
}

static void __exit fingerprint_class_exit(void)
{
	if (fingerprint_class) {
		class_destroy(fingerprint_class);
		fingerprint_class = NULL;
	}
}

subsys_initcall(fingerprint_class_init);
module_exit(fingerprint_class_exit);

MODULE_DESCRIPTION("Samsung fingerprint sysfs class");
MODULE_LICENSE("GPL");
