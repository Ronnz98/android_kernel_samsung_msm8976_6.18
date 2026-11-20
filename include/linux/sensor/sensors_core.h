/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Samsung sensors_core sysfs/event compatibility interface
 */

#ifndef _LINUX_SENSOR_SENSORS_CORE_H
#define _LINUX_SENSOR_SENSORS_CORE_H

#include <linux/device.h>
#include <linux/kobject.h>
#include <linux/types.h>

#ifdef CONFIG_SENSORS_CORE
int sensors_create_symlink(struct kobject *target, const char *name);
void sensors_remove_symlink(struct kobject *target, const char *name);
int sensors_register(struct device **dev, void *drvdata,
		     struct device_attribute *attributes[], const char *name);
void sensors_unregister(struct device *dev,
			struct device_attribute *attributes[]);
#else
static inline int sensors_create_symlink(struct kobject *target, const char *name)
{
	return 0;
}

static inline void sensors_remove_symlink(struct kobject *target, const char *name)
{
}

static inline int sensors_register(struct device **dev, void *drvdata,
				   struct device_attribute *attributes[],
				   const char *name)
{
	if (dev)
		*dev = NULL;
	return 0;
}

static inline void sensors_unregister(struct device *dev,
				      struct device_attribute *attributes[])
{
}
#endif

#endif /* _LINUX_SENSOR_SENSORS_CORE_H */
