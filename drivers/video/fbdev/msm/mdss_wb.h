/* Copyright (c) 2013, The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#ifndef MDSS_WB_H
#define MDSS_WB_H

struct switch_dev {
	const char *name;
	int state;
};

static inline int switch_dev_register(struct switch_dev *sdev)
{
	return 0;
}

static inline void switch_dev_unregister(struct switch_dev *sdev)
{
}

static inline void switch_set_state(struct switch_dev *sdev, int state)
{
	if (sdev)
		sdev->state = state;
}

struct mdss_wb_ctrl {
	struct platform_device *pdev;
	struct mdss_panel_data pdata;
	struct switch_dev sdev;
};

#endif
