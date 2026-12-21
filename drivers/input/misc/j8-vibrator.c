// SPDX-License-Identifier: GPL-2.0
/* Galaxy J8 GPIO motor and Samsung timed_output interface. */
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

struct j8_motor {
	struct pinctrl *pins;
	struct pinctrl_state *on, *off;
	struct delayed_work stop;
	struct mutex lock;
	unsigned long expires;
	bool suspended;
};

static void j8_motor_stop(struct work_struct *work)
{
	struct j8_motor *m = container_of(to_delayed_work(work),
					  struct j8_motor, stop);

	if (pinctrl_select_state(m->pins, m->off))
		pr_err_ratelimited("j8-vibrator: failed to switch off\n");
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct j8_motor *m = dev_get_drvdata(dev);
	unsigned long now;
	unsigned int remaining = 0;

	mutex_lock(&m->lock);
	now = jiffies;
	if (delayed_work_pending(&m->stop) && time_after(m->expires, now))
		remaining = jiffies_to_msecs(m->expires - now);
	mutex_unlock(&m->lock);
	return sprintf(buf, "%u\n", remaining);
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct j8_motor *m = dev_get_drvdata(dev);
	unsigned int ms;
	unsigned long delay;
	int ret = kstrtouint(buf, 10, &ms);

	if (ret)
		return ret;
	mutex_lock(&m->lock);
	if (m->suspended && ms) {
		ret = -EBUSY;
		goto out;
	}
	cancel_delayed_work_sync(&m->stop);
	ret = pinctrl_select_state(m->pins, ms ? m->on : m->off);
	if (!ret && ms) {
		delay = msecs_to_jiffies(min(ms, 10000U));
		m->expires = jiffies + delay;
		schedule_delayed_work(&m->stop, delay);
	}
out:
	mutex_unlock(&m->lock);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_RW(enable);

static struct attribute *motor_attrs[] = {
	&dev_attr_enable.attr,
	NULL,
};
ATTRIBUTE_GROUPS(motor);

static int j8_motor_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev, *vib;
	struct class *cls;
	struct j8_motor *m;
	int ret;

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->pins = devm_pinctrl_get(dev);
	if (IS_ERR(m->pins))
		return PTR_ERR(m->pins);
	m->off = pinctrl_lookup_state(m->pins, "tlmm_motor_suspend");
	if (IS_ERR(m->off))
		return PTR_ERR(m->off);
	m->on = pinctrl_lookup_state(m->pins, "tlmm_motor_active");
	if (IS_ERR(m->on))
		return PTR_ERR(m->on);
	ret = pinctrl_select_state(m->pins, m->off);
	if (ret)
		return ret;
	mutex_init(&m->lock);
	INIT_DELAYED_WORK(&m->stop, j8_motor_stop);
	platform_set_drvdata(pdev, m);
	cls = class_create(THIS_MODULE, "timed_output");
	if (IS_ERR(cls))
		return PTR_ERR(cls);
	vib = device_create_with_groups(cls, dev, 0, m, motor_groups, "vibrator");
	if (IS_ERR(vib)) {
		class_destroy(cls);
		return PTR_ERR(vib);
	}
	return 0;
}

static int j8_motor_suspend(struct device *dev)
{
	struct j8_motor *m = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&m->lock);
	cancel_delayed_work_sync(&m->stop);
	ret = pinctrl_select_state(m->pins, m->off);
	m->suspended = !ret;
	mutex_unlock(&m->lock);
	return ret;
}

static int j8_motor_resume(struct device *dev)
{
	struct j8_motor *m = dev_get_drvdata(dev);

	mutex_lock(&m->lock);
	m->suspended = false;
	mutex_unlock(&m->lock);
	return 0;
}

static void j8_motor_shutdown(struct platform_device *pdev)
{
	j8_motor_suspend(&pdev->dev);
}

static SIMPLE_DEV_PM_OPS(j8_motor_pm, j8_motor_suspend, j8_motor_resume);
static const struct of_device_id j8_motor_match[] = {
	{ .compatible = "vibrator" }, {}
};

static struct platform_driver j8_motor_driver = {
	.driver = {
		.name = "j8-vibrator",
		.of_match_table = j8_motor_match,
		.pm = &j8_motor_pm,
		.suppress_bind_attrs = true,
	},
	.probe = j8_motor_probe,
	.shutdown = j8_motor_shutdown,
};
builtin_platform_driver(j8_motor_driver);
MODULE_LICENSE("GPL v2");
