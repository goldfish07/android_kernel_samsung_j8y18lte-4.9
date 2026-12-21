// SPDX-License-Identifier: GPL-2.0
/*
 * Galaxy J8 ET516 controls for Samsung's 32-bit secure fingerprint HAL.
 * ABI and power sequencing based on Samsung's GPL ET5xx driver.
 * The TEE handles SPI, sensor identification, matching and enrollment.
 */
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/wakelock.h>

struct egis_ioc32 {
	__u32 tx, rx, len, speed_hz;
	__u16 delay_us;
	__u8 bits, cs_change, opcode, pad[3];
};

enum {
	FP_SENSOR_RESET = 0x04, FP_POWER_CONTROL = 0x05,
	FP_SET_SPI_CLOCK = 0x06, FP_RESET_SET = 0x07,
	FP_DISABLE_SPI_CLOCK = 0x10, FP_CPU_SPEEDUP = 0x11,
	FP_SET_SENSOR_TYPE = 0x14, FP_SET_LOCKSCREEN = 0x16,
	FP_SET_WAKE_UP_SIGNAL = 0x17, FP_POWER_CONTROL_ET5XX = 0x18,
	FP_SENSOR_ORIENT = 0x19, FP_SPI_VALUE = 0x1a,
	INT_TRIGGER_INIT = 0xa4, INT_TRIGGER_CLOSE = 0xa5,
	INT_TRIGGER_ABORT = 0xa8,
};

struct et516 {
	struct miscdevice misc;
	struct gpio_desc *power, *reset, *drdy;
	struct pinctrl *pins;
	struct pinctrl_state *off, *on;
	struct mutex lock;
	struct wake_lock io_lock, irq_lock;
	wait_queue_head_t wait;
	atomic_t event, irq_count;
	int irq, sensor_type, resets;
	unsigned int users, speed;
	bool armed, can_wake, active;
};

static struct et516 *fp_from_file(struct file *file)
{
	return container_of(file->private_data, struct et516, misc);
}

static int fp_power(struct et516 *fp, bool on)
{
	int ret;

	if (on) {
		gpiod_set_value_cansleep(fp->power, 1);
		usleep_range(1100, 1150);
		gpiod_set_value_cansleep(fp->reset, 1);
		ret = pinctrl_select_state(fp->pins, fp->on);
		if (!ret) {
			usleep_range(10000, 10050);
			/* Check the control lines only during sensor discovery. */
			if (fp->sensor_type == -1)
				dev_info_ratelimited(fp->misc.parent,
					"startup: power=%d reset=%d drdy=%d\n",
					gpiod_get_value_cansleep(fp->power),
					gpiod_get_value_cansleep(fp->reset),
					gpiod_get_value_cansleep(fp->drdy));
			return 0;
		}
	} else {
		ret = pinctrl_select_state(fp->pins, fp->off);
	}
	gpiod_set_value_cansleep(fp->reset, 0);
	gpiod_set_value_cansleep(fp->power, 0);
	return ret;
}

static irqreturn_t fp_interrupt(int irq, void *data)
{
	struct et516 *fp = data;

	disable_irq_nosync(irq);
	atomic_inc(&fp->irq_count);
	atomic_set(&fp->event, 1);
	wake_lock_timeout(&fp->irq_lock, HZ);
	wake_up_interruptible(&fp->wait);
	return IRQ_HANDLED;
}

static void fp_disarm(struct et516 *fp)
{
	if (fp->armed) {
		if (fp->can_wake)
			disable_irq_wake(fp->irq);
		free_irq(fp->irq, fp);
		fp->armed = false;
	}
	atomic_set(&fp->event, 0);
}

static int fp_arm(struct et516 *fp, unsigned int flags)
{
	int ret;

	if (fp->armed)
		return 0;
	ret = request_irq(fp->irq, fp_interrupt, flags & IRQF_TRIGGER_MASK,
			  "etspi_irq", fp);
	if (ret)
		return ret;
	fp->can_wake = !enable_irq_wake(fp->irq);
	fp->armed = true;
	return 0;
}

static unsigned int fp_poll(struct file *file, poll_table *wait)
{
	struct et516 *fp = fp_from_file(file);

	poll_wait(file, &fp->wait, wait);
	return atomic_xchg(&fp->event, 0) ? POLLIN | POLLRDNORM : 0;
}

static void fp_end_session(struct et516 *fp)
{
	if (fp->active) {
		wake_unlock(&fp->io_lock);
		fp->active = false;
	}
}

static int fp_command(struct et516 *fp, struct egis_ioc32 *msg)
{
	switch (msg->opcode) {
	case FP_SENSOR_RESET:
		gpiod_set_value_cansleep(fp->reset, 0);
		usleep_range(1050, 1100);
		gpiod_set_value_cansleep(fp->reset, 1);
		fp->resets++;
		return 0;
	case FP_POWER_CONTROL:
	case FP_POWER_CONTROL_ET5XX:
		if (msg->len > 1)
			return -EINVAL;
		return fp_power(fp, msg->len);
	case FP_SET_SPI_CLOCK:
		/* Like the stock secure driver, keep awake while TZ owns SPI. */
		fp->speed = msg->speed_hz;
		if (!fp->active) {
			wake_lock(&fp->io_lock);
			fp->active = true;
		}
		return 0;
	case FP_DISABLE_SPI_CLOCK:
		fp_end_session(fp);
		return 0;
	case FP_SENSOR_ORIENT:
		return put_user((u8)0, (u8 __user *)compat_ptr(msg->rx));
	case FP_SET_SENSOR_TYPE:
		if ((s32)msg->len < -2 || (s32)msg->len > 6)
			return -EINVAL;
		fp->sensor_type = (s32)msg->len;
		dev_info_ratelimited(fp->misc.parent, "HAL sensor type %d\n",
				     fp->sensor_type);
		return 0;
	case INT_TRIGGER_INIT:
		return fp_arm(fp, msg->pad[0]);
	case INT_TRIGGER_CLOSE:
		fp_disarm(fp);
		return 0;
	case INT_TRIGGER_ABORT:
		wake_up_interruptible(&fp->wait);
		return 0;
	case FP_SET_WAKE_UP_SIGNAL:
	case FP_CPU_SPEEDUP:
	case FP_RESET_SET:
	case FP_SET_LOCKSCREEN:
	case FP_SPI_VALUE:
		/* Optional legacy hints, no hardware operation. */
		return 0;
	default:
		/* No raw sensor reads or SPI transfers from Linux. */
		return -ENOTTY;
	}
}

static long fp_ioctl32(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct et516 *fp = fp_from_file(file);
	struct egis_ioc32 msg;
	int ret;

	BUILD_BUG_ON(sizeof(msg) != 24);
	if (cmd != _IOW('k', 0, struct egis_ioc32))
		return -ENOTTY;
	if (copy_from_user(&msg, compat_ptr(arg), sizeof(msg)))
		return -EFAULT;
	mutex_lock(&fp->lock);
	if (fp->sensor_type == -1)
		dev_info_ratelimited(fp->misc.parent, "startup: op=%#x active=%d\n",
				     msg.opcode, fp->active);
	ret = fp_command(fp, &msg);
	mutex_unlock(&fp->lock);
	if (ret)
		dev_warn_ratelimited(fp->misc.parent, "command %#x failed: %d\n",
				     msg.opcode, ret);
	return ret;
}

static int fp_open(struct inode *inode, struct file *file)
{
	struct et516 *fp = fp_from_file(file);

	mutex_lock(&fp->lock);
	fp->users++;
	mutex_unlock(&fp->lock);
	return nonseekable_open(inode, file);
}

static int fp_release(struct inode *inode, struct file *file)
{
	struct et516 *fp = fp_from_file(file);

	mutex_lock(&fp->lock);
	if (!--fp->users) {
		fp_disarm(fp);
		fp_end_session(fp);
		fp_power(fp, false);
	}
	mutex_unlock(&fp->lock);
	return 0;
}

static const struct file_operations fp_ops = {
	.owner = THIS_MODULE,
	.open = fp_open,
	.release = fp_release,
	.compat_ioctl = fp_ioctl32,
	.poll = fp_poll,
	.llseek = no_llseek,
};

static ssize_t fp_show(struct device *dev, struct device_attribute *attr,
		       char *buf)
{
	struct et516 *fp = dev_get_drvdata(dev);
	const char *name = attr->attr.name;

	if (!strcmp(name, "name"))
		return sprintf(buf, "ET516\n");
	if (!strcmp(name, "vendor"))
		return sprintf(buf, "EGISTEC\n");
	if (!strcmp(name, "adm"))
		return sprintf(buf, "1\n");
	if (!strcmp(name, "type_check"))
		return sprintf(buf, "%d\n", READ_ONCE(fp->sensor_type));
	if (!strcmp(name, "intcnt"))
		return sprintf(buf, "%d\n", atomic_read(&fp->irq_count));
	if (!strcmp(name, "resetcnt"))
		return sprintf(buf, "%d\n", READ_ONCE(fp->resets));
	return sprintf(buf, "\"FP_SPICLK\":\"%u\"\n", READ_ONCE(fp->speed));
}

static DEVICE_ATTR(name, 0444, fp_show, NULL);
static DEVICE_ATTR(vendor, 0444, fp_show, NULL);
static DEVICE_ATTR(adm, 0444, fp_show, NULL);
static DEVICE_ATTR(type_check, 0444, fp_show, NULL);
static DEVICE_ATTR(intcnt, 0444, fp_show, NULL);
static DEVICE_ATTR(resetcnt, 0444, fp_show, NULL);
static DEVICE_ATTR(bfs_values, 0444, fp_show, NULL);

static struct attribute *fp_attrs[] = {
	&dev_attr_name.attr, &dev_attr_vendor.attr, &dev_attr_adm.attr,
	&dev_attr_type_check.attr, &dev_attr_intcnt.attr, &dev_attr_resetcnt.attr,
	&dev_attr_bfs_values.attr, NULL,
};
ATTRIBUTE_GROUPS(fp);

static int et516_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev, *sysdev;
	struct class *cls;
	struct et516 *fp;
	int ret;

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp)
		return -ENOMEM;
	fp->pins = devm_pinctrl_get(dev);
	if (IS_ERR(fp->pins))
		return PTR_ERR(fp->pins);
	fp->off = pinctrl_lookup_state(fp->pins, "sleep");
	if (IS_ERR(fp->off))
		return PTR_ERR(fp->off);
	fp->on = pinctrl_lookup_state(fp->pins, "idle");
	if (IS_ERR(fp->on))
		return PTR_ERR(fp->on);
	fp->power = devm_gpiod_get(dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(fp->power))
		return PTR_ERR(fp->power);
	fp->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(fp->reset))
		return PTR_ERR(fp->reset);
	fp->drdy = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(fp->drdy))
		return PTR_ERR(fp->drdy);
	fp->irq = gpiod_to_irq(fp->drdy);
	if (fp->irq < 0)
		return fp->irq;

	mutex_init(&fp->lock);
	init_waitqueue_head(&fp->wait);
	fp->sensor_type = -1;
	fp->speed = 12500000;
	fp->misc.minor = MISC_DYNAMIC_MINOR;
	fp->misc.name = "esfp0";
	fp->misc.fops = &fp_ops;
	fp->misc.parent = dev;
	cls = class_create(THIS_MODULE, "fingerprint");
	if (IS_ERR(cls))
		return PTR_ERR(cls);
	sysdev = device_create_with_groups(cls, NULL, 0, fp, fp_groups, "fingerprint");
	if (IS_ERR(sysdev)) {
		class_destroy(cls);
		return PTR_ERR(sysdev);
	}
	wake_lock_init(&fp->io_lock, WAKE_LOCK_SUSPEND, "et516_io");
	wake_lock_init(&fp->irq_lock, WAKE_LOCK_SUSPEND, "et516_irq");
	ret = misc_register(&fp->misc);
	if (ret) {
		wake_lock_destroy(&fp->irq_lock);
		wake_lock_destroy(&fp->io_lock);
		device_unregister(sysdev);
		class_destroy(cls);
		return ret;
	}
	platform_set_drvdata(pdev, fp);
	dev_info(dev, "ET516 secure controls ready, IRQ %d\n", fp->irq);
	return 0;
}

static void et516_shutdown(struct platform_device *pdev)
{
	struct et516 *fp = platform_get_drvdata(pdev);

	mutex_lock(&fp->lock);
	fp_disarm(fp);
	fp_end_session(fp);
	fp_power(fp, false);
	mutex_unlock(&fp->lock);
}

static const struct of_device_id et516_match[] = {
	{ .compatible = "egistec,et516-secure" }, {}
};

/* Built in only. No dynamic unbinding with active HAL file descriptors. */
static struct platform_driver et516_driver = {
	.driver = {
		.name = "et516-secure",
		.of_match_table = et516_match,
		.suppress_bind_attrs = true,
	},
	.probe = et516_probe,
	.shutdown = et516_shutdown,
};
builtin_platform_driver(et516_driver);

MODULE_DESCRIPTION("Secure Egis ET516 fingerprint controls");
MODULE_LICENSE("GPL v2");
