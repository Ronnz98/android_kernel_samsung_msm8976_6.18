/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Validity/Synaptics VFS7xxx fingerprint sensor driver header
 *
 * Keeps exact /dev/vfsspi ioctl ABI from stock Samsung MSM8976 3.10 kernel.
 *
 * Copyright (C) 2011-2013 Validity Sensors, Inc.
 */

#ifndef _VFS7XXX_H_
#define _VFS7XXX_H_

#include <linux/ioctl.h>

#define SLOW_BAUD_RATE		4800000
#define MAX_BAUD_RATE		9600000
#define BAUD_RATE_COEF		1000
#define DRDY_TIMEOUT_MS		40
#define DRDY_ACTIVE_STATUS	1
#define BITS_PER_WORD		8
#define DRDY_IRQ_FLAG		IRQF_TRIGGER_RISING
#define DEFAULT_BUFFER_SIZE	(4096 * 6)
#define DRDY_IRQ_ENABLE		1
#define DRDY_IRQ_DISABLE	0

/* IOCTL magic and commands (ABI-identical to stock 3.10) */
#define VFSSPI_IOCTL_MAGIC			'k'

#define VFSSPI_IOCTL_RW_SPI_MESSAGE		_IOWR(VFSSPI_IOCTL_MAGIC, 1, unsigned int)
#define VFSSPI_IOCTL_DEVICE_RESET		_IO(VFSSPI_IOCTL_MAGIC,   2)
#define VFSSPI_IOCTL_SET_CLK			_IOW(VFSSPI_IOCTL_MAGIC,  3, unsigned int)
#define VFSSPI_IOCTL_CHECK_DRDY			_IO(VFSSPI_IOCTL_MAGIC,   4)
#define VFSSPI_IOCTL_REGISTER_DRDY_SIGNAL	_IOW(VFSSPI_IOCTL_MAGIC,  5, unsigned int)
#define VFSSPI_IOCTL_SET_DRDY_INT		_IOW(VFSSPI_IOCTL_MAGIC,  8, unsigned int)
#define VFSSPI_IOCTL_DEVICE_SUSPEND		_IO(VFSSPI_IOCTL_MAGIC,   9)
#define VFSSPI_IOCTL_STREAM_READ_START		_IOW(VFSSPI_IOCTL_MAGIC,  10, unsigned int)
#define VFSSPI_IOCTL_STREAM_READ_STOP		_IO(VFSSPI_IOCTL_MAGIC,   11)
#define VFSSPI_IOCTL_POWER_ON			_IO(VFSSPI_IOCTL_MAGIC,   13)
#define VFSSPI_IOCTL_POWER_OFF			_IO(VFSSPI_IOCTL_MAGIC,   14)
#define VFSSPI_IOCTL_DISABLE_SPI_CLOCK		_IO(VFSSPI_IOCTL_MAGIC,   15)
#define VFSSPI_IOCTL_SET_SPI_CONFIGURATION	_IO(VFSSPI_IOCTL_MAGIC,   16)
#define VFSSPI_IOCTL_RESET_SPI_CONFIGURATION	_IO(VFSSPI_IOCTL_MAGIC,   17)
#define VFSSPI_IOCTL_GET_SENSOR_ORIENT		_IOR(VFSSPI_IOCTL_MAGIC,  18, unsigned int)
#define VFSSPI_IOCTL_CPU_SPEEDUP		_IOW(VFSSPI_IOCTL_MAGIC,  19, unsigned int)
#define VFSSPI_IOCTL_SET_SENSOR_TYPE		_IOW(VFSSPI_IOCTL_MAGIC,  20, unsigned int)
#define VFSSPI_IOCTL_SET_LOCKSCREEN		_IOW(VFSSPI_IOCTL_MAGIC,  22, unsigned int)
#define VFSSPI_IOCTL_POWER_CONTROL		_IOW(VFSSPI_IOCTL_MAGIC,  23, unsigned int)

struct vfsspi_ioctl_transfer {
	unsigned char __user *rx_buffer;
	unsigned char __user *tx_buffer;
	unsigned int len;
};

struct vfsspi_ioctl_register_signal {
	int user_pid;
	int signal_id;
};

#endif /* _VFS7XXX_H_ */
