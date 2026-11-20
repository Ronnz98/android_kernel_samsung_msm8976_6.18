/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2013 Samsung Electronics. All rights reserved.
 */

#ifndef _FINGERPRINT_H_
#define _FINGERPRINT_H_

#include <linux/device.h>

enum fp_sensor_type {
	SENSOR_UNKNOWN = -1,
	SENSOR_FAILED = 0,
	SENSOR_VIPER,
	SENSOR_RAPTOR,
	SENSOR_EGIS,
};

#define SENSOR_STATUS_SIZE 5

static const char * const fp_sensor_status[SENSOR_STATUS_SIZE] = {
	"unknown",
	"failed",
	"viper",
	"raptor",
	"egis",
};

#ifdef CONFIG_SENSORS_FINGERPRINT_SYSFS
int fingerprint_register(struct device **dev, void *drvdata,
			 struct device_attribute *attributes[],
			 const char *name);
void fingerprint_unregister(struct device *dev,
			    struct device_attribute *attributes[]);
#else
static inline int fingerprint_register(struct device **dev, void *drvdata,
				       struct device_attribute *attributes[],
				       const char *name)
{
	if (dev)
		*dev = NULL;
	return 0;
}

static inline void fingerprint_unregister(struct device *dev,
					  struct device_attribute *attributes[])
{
}
#endif

#endif /* _FINGERPRINT_H_ */
