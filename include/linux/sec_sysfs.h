/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SEC_SYSFS_H
#define _LINUX_SEC_SYSFS_H

#include <linux/device.h>
#include <linux/sec_class.h>

#ifdef CONFIG_SEC_SYSFS
extern struct device *sec_device_create(void *drvdata, const char *fmt);
extern void sec_device_destroy(dev_t devt);
#else
static inline struct device *sec_device_create(void *drvdata, const char *fmt)
{
	return ERR_PTR(-ENODEV);
}
static inline void sec_device_destroy(dev_t devt)
{
}
#endif

#endif /* _LINUX_SEC_SYSFS_H */
