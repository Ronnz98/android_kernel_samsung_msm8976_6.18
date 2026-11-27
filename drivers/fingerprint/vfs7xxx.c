// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Validity/Synaptics VFS7xxx fingerprint sensor driver
 *
 * Ported from Samsung MSM8976 3.10 kernel (drivers/fingerprint/vfs7xxx.c)
 * to Linux 6.18.
 *
 * On Galaxy Tab S2 (gts210vewifi), the fingerprint sensor runs in TrustZone
 * secure SPI mode (CONFIG_SENSORS_FPRINT_SECURE=y): TrustZone owns the
 * BLSP1 QUP4 SPI engine (0x078b8000), while this Linux driver provides
 * /dev/vfsspi for power (LDO), sleep/reset, DRDY IRQ signaling, BLSP SPI
 * clock gating/rate control, and /sys/class/fingerprint/fingerprint/ sysfs.
 *
 * Copyright (C) 2011-2013 Validity Sensors, Inc.
 */

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pid.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/rcupdate.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>

#include "fingerprint.h"
#include "vfs7xxx.h"

#define VALIDITY_PART_NAME	"validity_fingerprint"
#define VFS7XXX_VENDOR		"SYNAPTICS"
#define VFS7XXX_CHIP_ID		"VIPER"

static LIST_HEAD(vfsspi_device_list);
static DEFINE_MUTEX(vfsspi_device_list_mutex);
static struct class *vfsspi_device_class;

struct vfsspi_device_data {
	struct device *dev;
	struct spi_device *spi;
	dev_t devt;
	struct cdev cdev;
	struct list_head device_entry;

	struct mutex buffer_mutex;
	struct mutex kernel_lock;
	spinlock_t irq_lock;
	spinlock_t task_lock;

	unsigned int is_opened;
	unsigned char *buffer;
	unsigned char *null_buffer;

	struct gpio_desc *drdy_gpio;
	struct gpio_desc *sleep_gpio;
	struct gpio_desc *ldo_gpio;
	struct gpio_desc *ldo2_gpio;
	struct gpio_desc *ocp_en_gpio;
	int irq;

	struct clk *core_clk;
	struct clk *iface_clk;
	bool enabled_clk;
	unsigned int current_spi_speed;

	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_sleep;
	struct pinctrl_state *pins_idle;

	struct wakeup_source *wake_src;

	struct task_struct *user_task;
	int user_pid;
	int signal_id;
	atomic_t irq_enabled;
	bool irq_wake_enabled;

	bool ldo_onoff;
	bool tz_mode;
	bool lockscreen_mode;
	u32 ldocontrol;
	u32 min_cpufreq_limit;
	u32 orient;
	int sensortype;

	struct device *fp_device;
};

static void vfsspi_pin_control(struct vfsspi_device_data *data, bool active)
{
	struct pinctrl_state *state = active ? data->pins_idle : data->pins_sleep;
	int ret;

	if (!data->pinctrl || IS_ERR_OR_NULL(state))
		return;

	ret = pinctrl_select_state(data->pinctrl, state);
	if (ret)
		dev_err(data->dev, "failed to select pinctrl %s: %d\n",
			active ? "idle" : "sleep", ret);
}

static void vfsspi_clear_user_task(struct vfsspi_device_data *data)
{
	struct task_struct *old;
	unsigned long flags;

	spin_lock_irqsave(&data->task_lock, flags);
	old = data->user_task;
	data->user_task = NULL;
	data->user_pid = 0;
	data->signal_id = 0;
	spin_unlock_irqrestore(&data->task_lock, flags);

	if (old)
		put_task_struct(old);
}

static int vfsspi_send_drdy_signal(struct vfsspi_device_data *data)
{
	struct task_struct *task = NULL;
	unsigned long flags;
	int sig;
	int ret = 0;

	spin_lock_irqsave(&data->task_lock, flags);
	if (data->user_task && data->signal_id > 0) {
		task = get_task_struct(data->user_task);
		sig = data->signal_id;
	}
	spin_unlock_irqrestore(&data->task_lock, flags);

	if (!task)
		return -ENODEV;

	ret = send_sig_info(sig, SEND_SIG_PRIV, task);
	if (ret < 0)
		dev_err(data->dev, "failed to send DRDY signal %d: %d\n", sig, ret);

	put_task_struct(task);
	return ret;
}

static int vfsspi_enable_irq(struct vfsspi_device_data *data)
{
	unsigned long flags;

	spin_lock_irqsave(&data->irq_lock, flags);
	if (atomic_read(&data->irq_enabled) == DRDY_IRQ_ENABLE) {
		spin_unlock_irqrestore(&data->irq_lock, flags);
		return -EINVAL;
	}
	atomic_set(&data->irq_enabled, DRDY_IRQ_ENABLE);
	spin_unlock_irqrestore(&data->irq_lock, flags);

	vfsspi_pin_control(data, true);
	enable_irq(data->irq);
	return 0;
}

static int vfsspi_disable_irq(struct vfsspi_device_data *data)
{
	unsigned long flags;

	spin_lock_irqsave(&data->irq_lock, flags);
	if (atomic_read(&data->irq_enabled) == DRDY_IRQ_DISABLE) {
		spin_unlock_irqrestore(&data->irq_lock, flags);
		return -EINVAL;
	}
	disable_irq_nosync(data->irq);
	atomic_set(&data->irq_enabled, DRDY_IRQ_DISABLE);
	spin_unlock_irqrestore(&data->irq_lock, flags);

	vfsspi_pin_control(data, false);
	return 0;
}

static irqreturn_t vfsspi_irq(int irq, void *context)
{
	struct vfsspi_device_data *data = context;
	unsigned long flags;
	bool notify = false;

	if (gpiod_get_value(data->drdy_gpio) == DRDY_ACTIVE_STATUS) {
		spin_lock_irqsave(&data->irq_lock, flags);
		if (atomic_read(&data->irq_enabled) == DRDY_IRQ_ENABLE) {
			disable_irq_nosync(data->irq);
			atomic_set(&data->irq_enabled, DRDY_IRQ_DISABLE);
			notify = true;
		}
		spin_unlock_irqrestore(&data->irq_lock, flags);

		if (notify) {
			if (data->wake_src)
				__pm_wakeup_event(data->wake_src, 3000);
			vfsspi_pin_control(data, false);
			vfsspi_send_drdy_signal(data);
		}
	}

	return IRQ_HANDLED;
}

static void vfsspi_regulator_onoff(struct vfsspi_device_data *data, bool onoff)
{
	if (!data->ldo_gpio || !data->ldocontrol)
		return;

	if (onoff) {
		if (data->ocp_en_gpio) {
			gpiod_set_value_cansleep(data->ocp_en_gpio, 1);
			usleep_range(2950, 3000);
		}
		if (data->ldo2_gpio)
			gpiod_set_value_cansleep(data->ldo2_gpio, 1);
		gpiod_set_value_cansleep(data->ldo_gpio, 1);
	} else {
		gpiod_set_value_cansleep(data->ldo_gpio, 0);
		if (data->ldo2_gpio)
			gpiod_set_value_cansleep(data->ldo2_gpio, 0);
		if (data->ocp_en_gpio)
			gpiod_set_value_cansleep(data->ocp_en_gpio, 0);
	}

	data->ldo_onoff = onoff;
	dev_dbg(data->dev, "power %s\n", onoff ? "on" : "off");
}

static void vfsspi_hard_reset(struct vfsspi_device_data *data)
{
	gpiod_set_value_cansleep(data->sleep_gpio, 0);
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(data->sleep_gpio, 1);
	usleep_range(10000, 11000);
}

static void vfsspi_suspend_hw(struct vfsspi_device_data *data)
{
	gpiod_set_value_cansleep(data->sleep_gpio, 0);
}

static void vfsspi_ioctl_power_on(struct vfsspi_device_data *data)
{
	if (data->ldocontrol && !data->ldo_onoff)
		vfsspi_regulator_onoff(data, true);
}

static void vfsspi_ioctl_power_off(struct vfsspi_device_data *data)
{
	if (data->ldocontrol && data->ldo_onoff) {
		vfsspi_regulator_onoff(data, false);
		if (gpiod_get_value_cansleep(data->sleep_gpio))
			gpiod_set_value_cansleep(data->sleep_gpio, 0);
	}
}

static int vfsspi_spi_clock_enable(struct vfsspi_device_data *data)
{
	int ret;

	if (data->enabled_clk) {
		if (data->core_clk) {
			ret = clk_set_rate(data->core_clk, data->current_spi_speed);
			if (ret)
				dev_warn(data->dev, "failed to update core_clk rate %u: %d\n",
					 data->current_spi_speed, ret);
		}
		return 0;
	}

	if (data->core_clk) {
		ret = clk_set_rate(data->core_clk, data->current_spi_speed);
		if (ret)
			dev_warn(data->dev, "failed to set core_clk rate %u: %d\n",
				 data->current_spi_speed, ret);

		ret = clk_prepare_enable(data->core_clk);
		if (ret) {
			dev_err(data->dev, "failed to enable core_clk: %d\n", ret);
			return ret;
		}
	}

	if (data->iface_clk) {
		ret = clk_prepare_enable(data->iface_clk);
		if (ret) {
			dev_err(data->dev, "failed to enable iface_clk: %d\n", ret);
			if (data->core_clk)
				clk_disable_unprepare(data->core_clk);
			return ret;
		}
	}

	usleep_range(950, 1000);
	if (data->wake_src)
		__pm_stay_awake(data->wake_src);
	data->enabled_clk = true;
	return 0;
}

static int vfsspi_spi_clock_disable(struct vfsspi_device_data *data)
{
	if (!data->enabled_clk)
		return 0;

	if (data->iface_clk)
		clk_disable_unprepare(data->iface_clk);
	if (data->core_clk)
		clk_disable_unprepare(data->core_clk);

	usleep_range(950, 1000);
	if (data->wake_src)
		__pm_relax(data->wake_src);
	data->enabled_clk = false;
	return 0;
}

static int vfsspi_set_clk(struct vfsspi_device_data *data, unsigned long arg)
{
	unsigned short clock = 0;

	if (copy_from_user(&clock, (void __user *)arg, sizeof(clock)))
		return -EFAULT;

	switch (clock) {
	case 0:
		data->current_spi_speed = MAX_BAUD_RATE;
		break;
	case 0xFFFF:
		data->current_spi_speed = SLOW_BAUD_RATE;
		break;
	default:
		data->current_spi_speed = clock * BAUD_RATE_COEF;
		if (data->current_spi_speed > MAX_BAUD_RATE)
			data->current_spi_speed = MAX_BAUD_RATE;
		break;
	}

	if (data->spi)
		data->spi->max_speed_hz = data->current_spi_speed;

	if (data->tz_mode)
		return vfsspi_spi_clock_enable(data);

	return 0;
}

static int vfsspi_register_drdy_signal(struct vfsspi_device_data *data,
				       unsigned long arg)
{
	struct vfsspi_ioctl_register_signal usr_signal;
	struct task_struct *task, *old;
	struct pid *pid_struct;
	unsigned long flags;

	if (copy_from_user(&usr_signal, (void __user *)arg, sizeof(usr_signal)))
		return -EFAULT;

	rcu_read_lock();
	pid_struct = find_vpid(usr_signal.user_pid);
	task = pid_task(pid_struct, PIDTYPE_PID);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();

	if (!task)
		return -ENODEV;

	spin_lock_irqsave(&data->task_lock, flags);
	old = data->user_task;
	data->user_task = task;
	data->user_pid = usr_signal.user_pid;
	data->signal_id = usr_signal.signal_id;
	spin_unlock_irqrestore(&data->task_lock, flags);

	if (old)
		put_task_struct(old);

	return 0;
}

static int vfsspi_set_drdy_int(struct vfsspi_device_data *data,
			       unsigned long arg)
{
	unsigned short drdy_enable_flag = 0;

	if (copy_from_user(&drdy_enable_flag, (void __user *)arg,
			   sizeof(drdy_enable_flag)))
		return -EFAULT;

	if (drdy_enable_flag == 0) {
		vfsspi_disable_irq(data);
	} else {
		vfsspi_enable_irq(data);
		if (gpiod_get_value_cansleep(data->drdy_gpio) == DRDY_ACTIVE_STATUS)
			vfsspi_send_drdy_signal(data);
	}

	return 0;
}

#ifndef CONFIG_SENSORS_FPRINT_SECURE
static int vfsspi_xfer(struct vfsspi_device_data *data,
		       struct vfsspi_ioctl_transfer *tr)
{
	struct spi_message m;
	struct spi_transfer t = { };
	int status;

	if (!data->spi || !tr->len || tr->len > DEFAULT_BUFFER_SIZE)
		return -EMSGSIZE;

	if (tr->tx_buffer) {
		if (copy_from_user(data->null_buffer, tr->tx_buffer, tr->len))
			return -EFAULT;
	} else {
		memset(data->null_buffer, 0, tr->len);
	}

	spi_message_init(&m);
	t.tx_buf = data->null_buffer;
	t.rx_buf = data->buffer;
	t.len = tr->len;
	t.speed_hz = data->current_spi_speed;
	spi_message_add_tail(&t, &m);

	status = spi_sync(data->spi, &m);
	if (!status && tr->rx_buffer) {
		unsigned long missing = copy_to_user(tr->rx_buffer,
						     data->buffer, tr->len);
		if (missing)
			tr->len -= missing;
	}

	return status;
}

static int vfsspi_rw_spi_message(struct vfsspi_device_data *data,
				 unsigned long arg)
{
	struct vfsspi_ioctl_transfer tr;
	int err;

	if (copy_from_user(&tr, (void __user *)arg, sizeof(tr)))
		return -EFAULT;

	err = vfsspi_xfer(data, &tr);
	if (err)
		return err;

	if (copy_to_user((void __user *)arg, &tr, sizeof(tr)))
		return -EFAULT;

	return 0;
}
#endif

static ssize_t vfsspi_read(struct file *filp, char __user *buf,
			   size_t count, loff_t *fpos)
{
#ifdef CONFIG_SENSORS_FPRINT_SECURE
	return 0;
#else
	struct vfsspi_device_data *data = filp->private_data;
	struct spi_message m;
	struct spi_transfer t = { };
	ssize_t status;

	if (!count || count > DEFAULT_BUFFER_SIZE)
		return -EMSGSIZE;
	if (!data->spi)
		return -ENODEV;

	mutex_lock(&data->buffer_mutex);
	memset(data->null_buffer, 0, count);
	spi_message_init(&m);
	t.tx_buf = data->null_buffer;
	t.rx_buf = data->buffer;
	t.len = count;
	t.speed_hz = data->current_spi_speed;
	spi_message_add_tail(&t, &m);

	status = spi_sync(data->spi, &m);
	if (!status) {
		unsigned long missing = copy_to_user(buf, data->buffer, count);

		status = (missing == count) ? -EFAULT : (ssize_t)(count - missing);
	}
	mutex_unlock(&data->buffer_mutex);
	return status;
#endif
}

static ssize_t vfsspi_write(struct file *filp, const char __user *buf,
			    size_t count, loff_t *fpos)
{
#ifdef CONFIG_SENSORS_FPRINT_SECURE
	return 0;
#else
	struct vfsspi_device_data *data = filp->private_data;
	struct spi_message m;
	struct spi_transfer t = { };
	ssize_t status;

	if (!count || count > DEFAULT_BUFFER_SIZE)
		return -EMSGSIZE;
	if (!data->spi)
		return -ENODEV;

	mutex_lock(&data->buffer_mutex);
	if (copy_from_user(data->buffer, buf, count)) {
		mutex_unlock(&data->buffer_mutex);
		return -EFAULT;
	}

	spi_message_init(&m);
	t.tx_buf = data->buffer;
	t.rx_buf = data->null_buffer;
	t.len = count;
	t.speed_hz = data->current_spi_speed;
	spi_message_add_tail(&t, &m);

	status = spi_sync(data->spi, &m);
	if (!status)
		status = m.actual_length;
	mutex_unlock(&data->buffer_mutex);
	return status;
#endif
}

static long vfsspi_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct vfsspi_device_data *data = filp->private_data;
	int ret_val = 0;

	if (_IOC_TYPE(cmd) != VFSSPI_IOCTL_MAGIC)
		return -ENOTTY;

	mutex_lock(&data->buffer_mutex);

	switch (cmd) {
	case VFSSPI_IOCTL_DEVICE_RESET:
		vfsspi_hard_reset(data);
		break;
	case VFSSPI_IOCTL_DEVICE_SUSPEND:
		vfsspi_suspend_hw(data);
		break;
#ifndef CONFIG_SENSORS_FPRINT_SECURE
	case VFSSPI_IOCTL_RW_SPI_MESSAGE:
		ret_val = vfsspi_rw_spi_message(data, arg);
		break;
#endif
	case VFSSPI_IOCTL_SET_CLK:
		ret_val = vfsspi_set_clk(data, arg);
		break;
	case VFSSPI_IOCTL_REGISTER_DRDY_SIGNAL:
		ret_val = vfsspi_register_drdy_signal(data, arg);
		break;
	case VFSSPI_IOCTL_SET_DRDY_INT:
		ret_val = vfsspi_set_drdy_int(data, arg);
		break;
	case VFSSPI_IOCTL_POWER_ON:
		vfsspi_ioctl_power_on(data);
		break;
	case VFSSPI_IOCTL_POWER_OFF:
		vfsspi_ioctl_power_off(data);
		break;
	case VFSSPI_IOCTL_POWER_CONTROL:
		break;
	case VFSSPI_IOCTL_DISABLE_SPI_CLOCK:
		ret_val = vfsspi_spi_clock_disable(data);
		break;
	case VFSSPI_IOCTL_SET_SPI_CONFIGURATION:
	case VFSSPI_IOCTL_RESET_SPI_CONFIGURATION:
		break;
	case VFSSPI_IOCTL_CPU_SPEEDUP: {
		unsigned int onoff = 0;

		if (copy_from_user(&onoff, (void __user *)arg, sizeof(onoff))) {
			ret_val = -EFAULT;
			break;
		}
		dev_dbg(data->dev, "cpu speedup request: %u\n", onoff);
		break;
	}
	case VFSSPI_IOCTL_SET_SENSOR_TYPE: {
		int type_check = SENSOR_UNKNOWN;

		if (copy_from_user(&type_check, (void __user *)arg,
				   sizeof(type_check))) {
			ret_val = -EFAULT;
			break;
		}
		if (type_check >= SENSOR_UNKNOWN &&
		    type_check < (SENSOR_STATUS_SIZE - 1)) {
			data->sensortype = type_check;
			dev_info(data->dev, "sensor type set: %s\n",
				 fp_sensor_status[data->sensortype + 1]);
		} else {
			data->sensortype = SENSOR_UNKNOWN;
		}
		break;
	}
	case VFSSPI_IOCTL_SET_LOCKSCREEN: {
		unsigned int mode = 0;

		if (copy_from_user(&mode, (void __user *)arg, sizeof(mode))) {
			ret_val = -EFAULT;
			break;
		}
		data->lockscreen_mode = !!mode;
		break;
	}
	case VFSSPI_IOCTL_GET_SENSOR_ORIENT:
		if (copy_to_user((void __user *)arg, &data->orient,
				 sizeof(data->orient)))
			ret_val = -EFAULT;
		break;
	default:
		ret_val = -EFAULT;
		break;
	}

	mutex_unlock(&data->buffer_mutex);
	return ret_val;
}

static int vfsspi_open(struct inode *inode, struct file *filp)
{
	struct vfsspi_device_data *data = NULL, *iter;
	int status = -ENXIO;

	mutex_lock(&vfsspi_device_list_mutex);
	list_for_each_entry(iter, &vfsspi_device_list, device_entry) {
		if (iter->devt == inode->i_rdev) {
			data = iter;
			status = 0;
			break;
		}
	}

	if (status || !data) {
		mutex_unlock(&vfsspi_device_list_mutex);
		return -ENXIO;
	}

	if (!data->ldo_onoff) {
		vfsspi_regulator_onoff(data, true);
		msleep(100);
	}

	mutex_lock(&data->kernel_lock);
	if (data->is_opened) {
		status = -EBUSY;
		goto out_unlock;
	}

	vfsspi_clear_user_task(data);

	data->null_buffer = kmalloc(DEFAULT_BUFFER_SIZE, GFP_KERNEL);
	if (!data->null_buffer) {
		status = -ENOMEM;
		goto out_unlock;
	}

	data->buffer = kmalloc(DEFAULT_BUFFER_SIZE, GFP_KERNEL);
	if (!data->buffer) {
		kfree(data->null_buffer);
		data->null_buffer = NULL;
		status = -ENOMEM;
		goto out_unlock;
	}

	data->is_opened = 1;
	filp->private_data = data;
	nonseekable_open(inode, filp);

out_unlock:
	mutex_unlock(&data->kernel_lock);
	mutex_unlock(&vfsspi_device_list_mutex);
	return status;
}

static int vfsspi_release(struct inode *inode, struct file *filp)
{
	struct vfsspi_device_data *data = filp->private_data;

	if (!data)
		return 0;

	mutex_lock(&vfsspi_device_list_mutex);
	mutex_lock(&data->kernel_lock);

	filp->private_data = NULL;
	data->is_opened = 0;

	vfsspi_disable_irq(data);
	vfsspi_clear_user_task(data);
	vfsspi_spi_clock_disable(data);

	kfree(data->buffer);
	data->buffer = NULL;
	kfree(data->null_buffer);
	data->null_buffer = NULL;

	if (data->ldo_onoff)
		vfsspi_regulator_onoff(data, false);

	mutex_unlock(&data->kernel_lock);
	mutex_unlock(&vfsspi_device_list_mutex);
	return 0;
}

static const struct file_operations vfsspi_fops = {
	.owner = THIS_MODULE,
	.write = vfsspi_write,
	.read = vfsspi_read,
	.unlocked_ioctl = vfsspi_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.open = vfsspi_open,
	.release = vfsspi_release,
};

/* /sys/class/fingerprint/fingerprint/{type_check,vendor,name} */
static ssize_t type_check_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct vfsspi_device_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", data->sensortype);
}

static ssize_t vendor_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", VFS7XXX_VENDOR);
}

static ssize_t name_show(struct device *dev,
			 struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", VFS7XXX_CHIP_ID);
}

static DEVICE_ATTR_RO(type_check);
static DEVICE_ATTR_RO(vendor);
static DEVICE_ATTR_RO(name);

static struct device_attribute *vfsspi_fp_attrs[] = {
	&dev_attr_type_check,
	&dev_attr_vendor,
	&dev_attr_name,
	NULL,
};

static int vfsspi_parse_dt(struct vfsspi_device_data *data)
{
	struct device *dev = data->dev;
	struct device_node *np = dev->of_node;

	data->sleep_gpio = devm_gpiod_get(dev, "sleep", GPIOD_OUT_LOW);
	if (IS_ERR(data->sleep_gpio))
		return dev_err_probe(dev, PTR_ERR(data->sleep_gpio),
				     "failed to get sleep-gpios\n");

	data->drdy_gpio = devm_gpiod_get(dev, "drdy", GPIOD_IN);
	if (IS_ERR(data->drdy_gpio))
		return dev_err_probe(dev, PTR_ERR(data->drdy_gpio),
				     "failed to get drdy-gpios\n");

	data->ldo_gpio = devm_gpiod_get_optional(dev, "ldo", GPIOD_OUT_LOW);
	if (IS_ERR(data->ldo_gpio))
		return dev_err_probe(dev, PTR_ERR(data->ldo_gpio),
				     "failed to get ldo-gpios\n");

	data->ldo2_gpio = devm_gpiod_get_optional(dev, "ldo2", GPIOD_OUT_LOW);
	if (IS_ERR(data->ldo2_gpio))
		return dev_err_probe(dev, PTR_ERR(data->ldo2_gpio),
				     "failed to get ldo2-gpios\n");

	data->ocp_en_gpio = devm_gpiod_get_optional(dev, "ocp-en", GPIOD_OUT_LOW);
	if (IS_ERR(data->ocp_en_gpio))
		return dev_err_probe(dev, PTR_ERR(data->ocp_en_gpio),
				     "failed to get ocp-en-gpios\n");

	if (of_property_read_u32(np, "vfsspi-ldocontrol", &data->ldocontrol))
		data->ldocontrol = data->ldo_gpio ? 1 : 0;
	if (of_property_read_u32(np, "vfsspi-min_cpufeq_limit",
				 &data->min_cpufreq_limit))
		data->min_cpufreq_limit = 0;
	if (of_property_read_u32(np, "vfsspi-orient", &data->orient))
		data->orient = 0;

	data->core_clk = devm_clk_get_optional(dev, "core_clk");
	if (IS_ERR(data->core_clk))
		return dev_err_probe(dev, PTR_ERR(data->core_clk),
				     "failed to get core_clk\n");

	data->iface_clk = devm_clk_get_optional(dev, "iface_clk");
	if (IS_ERR(data->iface_clk))
		return dev_err_probe(dev, PTR_ERR(data->iface_clk),
				     "failed to get iface_clk\n");

	data->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(data->pinctrl)) {
		data->pinctrl = NULL;
	} else {
		data->pins_sleep = pinctrl_lookup_state(data->pinctrl,
							PINCTRL_STATE_SLEEP);
		data->pins_idle = pinctrl_lookup_state(data->pinctrl,
						       PINCTRL_STATE_IDLE);
	}

	return 0;
}

static int vfsspi_common_probe(struct device *dev, struct spi_device *spi)
{
	struct vfsspi_device_data *data;
	struct device *chrdev;
	int status;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->dev = dev;
	data->spi = spi;
	data->current_spi_speed = SLOW_BAUD_RATE;
	data->sensortype = SENSOR_UNKNOWN;
#ifdef CONFIG_SENSORS_FPRINT_SECURE
	data->tz_mode = true;
#endif

	mutex_init(&data->buffer_mutex);
	mutex_init(&data->kernel_lock);
	spin_lock_init(&data->irq_lock);
	spin_lock_init(&data->task_lock);
	INIT_LIST_HEAD(&data->device_entry);

	status = vfsspi_parse_dt(data);
	if (status)
		return status;

	data->irq = gpiod_to_irq(data->drdy_gpio);
	if (data->irq < 0) {
		dev_err(dev, "failed to get DRDY irq: %d\n", data->irq);
		return data->irq;
	}

	status = devm_request_threaded_irq(dev, data->irq, NULL, vfsspi_irq,
					   DRDY_IRQ_FLAG | IRQF_ONESHOT |
					   IRQF_NO_AUTOEN,
					   "vfsspi_irq", data);
	if (status) {
		dev_err(dev, "failed to request DRDY irq %d: %d\n",
			data->irq, status);
		return status;
	}

	data->wake_src = wakeup_source_register(dev, "vfsspi_wake_lock");
	device_init_wakeup(dev, true);

	mutex_lock(&vfsspi_device_list_mutex);
	status = alloc_chrdev_region(&data->devt, 0, 1, VALIDITY_PART_NAME);
	if (status < 0) {
		mutex_unlock(&vfsspi_device_list_mutex);
		goto err_ws;
	}

	cdev_init(&data->cdev, &vfsspi_fops);
	data->cdev.owner = THIS_MODULE;
	status = cdev_add(&data->cdev, data->devt, 1);
	if (status < 0) {
		unregister_chrdev_region(data->devt, 1);
		mutex_unlock(&vfsspi_device_list_mutex);
		goto err_ws;
	}

	if (!vfsspi_device_class) {
		vfsspi_device_class = class_create(VALIDITY_PART_NAME);
		if (IS_ERR(vfsspi_device_class)) {
			status = PTR_ERR(vfsspi_device_class);
			vfsspi_device_class = NULL;
			cdev_del(&data->cdev);
			unregister_chrdev_region(data->devt, 1);
			mutex_unlock(&vfsspi_device_list_mutex);
			goto err_ws;
		}
	}

	chrdev = device_create(vfsspi_device_class, dev, data->devt,
			       data, "vfsspi");
	if (IS_ERR(chrdev)) {
		status = PTR_ERR(chrdev);
		cdev_del(&data->cdev);
		unregister_chrdev_region(data->devt, 1);
		mutex_unlock(&vfsspi_device_list_mutex);
		goto err_ws;
	}

	list_add(&data->device_entry, &vfsspi_device_list);
	mutex_unlock(&vfsspi_device_list_mutex);

	dev_set_drvdata(dev, data);

	status = fingerprint_register(&data->fp_device, data,
				      vfsspi_fp_attrs, "fingerprint");
	if (status)
		dev_warn(dev, "fingerprint sysfs register failed: %d\n", status);

	vfsspi_pin_control(data, false);
	dev_info(dev, "VFS7xxx fingerprint driver probed (tz_mode=%d)\n",
		 data->tz_mode);
	return 0;

err_ws:
	if (data->wake_src)
		wakeup_source_unregister(data->wake_src);
	return status;
}

static void vfsspi_common_remove(struct device *dev)
{
	struct vfsspi_device_data *data = dev_get_drvdata(dev);

	if (!data)
		return;

	vfsspi_disable_irq(data);
	vfsspi_clear_user_task(data);
	vfsspi_spi_clock_disable(data);
	vfsspi_ioctl_power_off(data);

	fingerprint_unregister(data->fp_device, vfsspi_fp_attrs);

	mutex_lock(&vfsspi_device_list_mutex);
	list_del(&data->device_entry);
	device_destroy(vfsspi_device_class, data->devt);
	cdev_del(&data->cdev);
	unregister_chrdev_region(data->devt, 1);
	if (list_empty(&vfsspi_device_list) && vfsspi_device_class) {
		class_destroy(vfsspi_device_class);
		vfsspi_device_class = NULL;
	}
	mutex_unlock(&vfsspi_device_list_mutex);

	if (data->wake_src)
		wakeup_source_unregister(data->wake_src);
}

static int vfsspi_pm_suspend(struct device *dev)
{
	struct vfsspi_device_data *data = dev_get_drvdata(dev);

	if (data && data->tz_mode) {
		vfsspi_spi_clock_disable(data);
		if (atomic_read(&data->irq_enabled) == DRDY_IRQ_ENABLE &&
		    data->irq > 0) {
			if (!data->irq_wake_enabled &&
			    !enable_irq_wake(data->irq))
				data->irq_wake_enabled = true;
		} else {
			vfsspi_ioctl_power_off(data);
		}
	}
	return 0;
}

static int vfsspi_pm_resume(struct device *dev)
{
	struct vfsspi_device_data *data = dev_get_drvdata(dev);

	if (data && data->tz_mode) {
		if (data->irq_wake_enabled && data->irq > 0) {
			disable_irq_wake(data->irq);
			data->irq_wake_enabled = false;
		}
		if (data->lockscreen_mode && data->signal_id &&
		    atomic_read(&data->irq_enabled) == DRDY_IRQ_DISABLE)
			vfsspi_send_drdy_signal(data);
		if (!data->ldo_onoff)
			vfsspi_ioctl_power_on(data);
	}
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(vfsspi_pm_ops, vfsspi_pm_suspend, vfsspi_pm_resume);

static const struct of_device_id vfsspi_of_match[] = {
	{ .compatible = "vfsspi,vfs7xxx" },
	{ }
};
MODULE_DEVICE_TABLE(of, vfsspi_of_match);

#ifdef CONFIG_SENSORS_FPRINT_SECURE
static int vfsspi_platform_probe(struct platform_device *pdev)
{
	return vfsspi_common_probe(&pdev->dev, NULL);
}

static void vfsspi_platform_remove(struct platform_device *pdev)
{
	vfsspi_common_remove(&pdev->dev);
}

static struct platform_driver vfsspi_platform_driver = {
	.driver = {
		.name = VALIDITY_PART_NAME,
		.of_match_table = vfsspi_of_match,
		.pm = pm_sleep_ptr(&vfsspi_pm_ops),
	},
	.probe = vfsspi_platform_probe,
	.remove = vfsspi_platform_remove,
};
module_platform_driver(vfsspi_platform_driver);
#else
static int vfsspi_spi_probe(struct spi_device *spi)
{
	int status;

	spi->bits_per_word = BITS_PER_WORD;
	spi->max_speed_hz = SLOW_BAUD_RATE;
	spi->mode = SPI_MODE_0;
	status = spi_setup(spi);
	if (status)
		return status;

	return vfsspi_common_probe(&spi->dev, spi);
}

static void vfsspi_spi_remove(struct spi_device *spi)
{
	vfsspi_common_remove(&spi->dev);
}

static struct spi_driver vfsspi_spi_driver = {
	.driver = {
		.name = VALIDITY_PART_NAME,
		.of_match_table = vfsspi_of_match,
		.pm = pm_sleep_ptr(&vfsspi_pm_ops),
	},
	.probe = vfsspi_spi_probe,
	.remove = vfsspi_spi_remove,
};
module_spi_driver(vfsspi_spi_driver);
#endif

MODULE_DESCRIPTION("Validity/Synaptics VFS7xxx fingerprint sensor driver");
MODULE_LICENSE("GPL");
