// SPDX-License-Identifier: GPL-2.0-only
/*
 * FPC1020 TrustZone-backed fingerprint sensor GPIO/IRQ driver for Google Pixel (sailfish)
 *
 * Exposes standard fpc1020_tee sysfs attributes (irq, hw_reset, clk_enable,
 * wakeup_enable, handle_wakelock, regulator_enable, compatible_all) used by
 * fpctzappfingerprint / fingerprint.sailfish.so.
 */

#define pr_fmt(fmt) "fpc1020_tee: " fmt

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/sysfs.h>

struct fpc1020_data {
	struct device *dev;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *irq_gpio;
	struct clk *iface_clk;
	struct clk *core_clk;
	struct kobject *soc_kobj;
	struct mutex lock;
	int irq;
	bool clocks_enabled;
	bool wakeup_enabled;
	bool wakelock_held;
};

static int fpc1020_set_clocks(struct fpc1020_data *fpc, bool enable)
{
	int ret = 0;

	if (fpc->clocks_enabled == enable)
		return 0;

	if (enable) {
		if (fpc->iface_clk) {
			ret = clk_prepare_enable(fpc->iface_clk);
			if (ret)
				return ret;
		}
		if (fpc->core_clk) {
			ret = clk_prepare_enable(fpc->core_clk);
			if (ret) {
				if (fpc->iface_clk)
					clk_disable_unprepare(fpc->iface_clk);
				return ret;
			}
		}
	} else {
		if (fpc->core_clk)
			clk_disable_unprepare(fpc->core_clk);
		if (fpc->iface_clk)
			clk_disable_unprepare(fpc->iface_clk);
	}
	fpc->clocks_enabled = enable;
	return 0;
}

static void fpc1020_hw_reset(struct fpc1020_data *fpc)
{
	if (!fpc->reset_gpio)
		return;
	gpiod_set_value_cansleep(fpc->reset_gpio, 1);
	usleep_range(3000, 3500);
	gpiod_set_value_cansleep(fpc->reset_gpio, 0);
	usleep_range(3000, 3500);
	gpiod_set_value_cansleep(fpc->reset_gpio, 1);
	usleep_range(1250, 1500);
}

static irqreturn_t fpc1020_irq_handler(int irq, void *handle)
{
	struct fpc1020_data *fpc = handle;

	pm_wakeup_event(fpc->dev, 1500);
	sysfs_notify(&fpc->dev->kobj, NULL, "irq");
	return IRQ_HANDLED;
}

static ssize_t irq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct fpc1020_data *fpc = dev_get_drvdata(dev);
	int val = fpc->irq_gpio ? gpiod_get_value_cansleep(fpc->irq_gpio) : 0;

	return sysfs_emit(buf, "%d\n", val ? 1 : 0);
}

static ssize_t irq_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	if (count > 0 && buf[0] == '1')
		sysfs_notify(&dev->kobj, NULL, "irq");
	return count;
}
static DEVICE_ATTR_RW(irq);

static ssize_t hw_reset_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct fpc1020_data *fpc = dev_get_drvdata(dev);

	mutex_lock(&fpc->lock);
	fpc1020_hw_reset(fpc);
	mutex_unlock(&fpc->lock);
	return count;
}
static DEVICE_ATTR_WO(hw_reset);

static ssize_t clk_enable_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct fpc1020_data *fpc = dev_get_drvdata(dev);
	bool en = (count > 0 && buf[0] == '1');

	mutex_lock(&fpc->lock);
	fpc1020_set_clocks(fpc, en);
	mutex_unlock(&fpc->lock);
	return count;
}
static DEVICE_ATTR_WO(clk_enable);

static ssize_t wakeup_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct fpc1020_data *fpc = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fpc->wakeup_enabled ? 1 : 0);
}

static ssize_t wakeup_enable_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct fpc1020_data *fpc = dev_get_drvdata(dev);
	bool en = (count > 0 && buf[0] == '1');

	mutex_lock(&fpc->lock);
	if (fpc->wakeup_enabled != en && fpc->irq > 0) {
		if (en)
			enable_irq_wake(fpc->irq);
		else
			disable_irq_wake(fpc->irq);
		fpc->wakeup_enabled = en;
	}
	mutex_unlock(&fpc->lock);
	return count;
}
static DEVICE_ATTR_RW(wakeup_enable);

static ssize_t handle_wakelock_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct fpc1020_data *fpc = dev_get_drvdata(dev);
	bool hold = (count > 0 && buf[0] == '1');

	mutex_lock(&fpc->lock);
	if (hold && !fpc->wakelock_held) {
		pm_stay_awake(fpc->dev);
		fpc->wakelock_held = true;
	} else if (!hold && fpc->wakelock_held) {
		pm_relax(fpc->dev);
		fpc->wakelock_held = false;
	}
	mutex_unlock(&fpc->lock);
	return count;
}
static DEVICE_ATTR_WO(handle_wakelock);

static ssize_t regulator_enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "1\n");
}

static ssize_t regulator_enable_store(struct device *dev, struct device_attribute *attr,
				      const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_RW(regulator_enable);

static ssize_t compatible_all_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_WO(compatible_all);

static struct attribute *fpc1020_attrs[] = {
	&dev_attr_irq.attr,
	&dev_attr_hw_reset.attr,
	&dev_attr_clk_enable.attr,
	&dev_attr_wakeup_enable.attr,
	&dev_attr_handle_wakelock.attr,
	&dev_attr_regulator_enable.attr,
	&dev_attr_compatible_all.attr,
	NULL,
};

static const struct attribute_group fpc1020_attr_group = {
	.attrs = fpc1020_attrs,
};

static int fpc1020_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fpc1020_data *fpc;
	int ret;

	fpc = devm_kzalloc(dev, sizeof(*fpc), GFP_KERNEL);
	if (!fpc)
		return -ENOMEM;

	fpc->dev = dev;
	mutex_init(&fpc->lock);
	platform_set_drvdata(pdev, fpc);

	fpc->reset_gpio = devm_gpiod_get_optional(dev, "fpc,reset", GPIOD_OUT_HIGH);
	if (IS_ERR(fpc->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(fpc->reset_gpio), "failed to get reset gpio\n");

	fpc->irq_gpio = devm_gpiod_get_optional(dev, "fpc,irq", GPIOD_IN);
	if (IS_ERR(fpc->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(fpc->irq_gpio), "failed to get irq gpio\n");

	fpc->iface_clk = devm_clk_get_optional(dev, "iface_clk");
	if (IS_ERR(fpc->iface_clk))
		fpc->iface_clk = NULL;

	fpc->core_clk = devm_clk_get_optional(dev, "core_clk");
	if (IS_ERR(fpc->core_clk))
		fpc->core_clk = NULL;

	fpc->irq = platform_get_irq_optional(pdev, 0);
	if (fpc->irq <= 0 && fpc->irq_gpio)
		fpc->irq = gpiod_to_irq(fpc->irq_gpio);

	device_init_wakeup(dev, true);

	if (fpc->irq > 0) {
		ret = devm_request_threaded_irq(dev, fpc->irq, NULL, fpc1020_irq_handler,
						IRQF_TRIGGER_RISING | IRQF_ONESHOT,
						dev_name(dev), fpc);
		if (ret)
			return dev_err_probe(dev, ret, "failed to request irq %d\n", fpc->irq);
		enable_irq_wake(fpc->irq);
		fpc->wakeup_enabled = true;
	}

	ret = sysfs_create_group(&dev->kobj, &fpc1020_attr_group);
	if (ret)
		return ret;

	/* Expose legacy /sys/devices/soc/soc:fp_fpc1020 symlink for stock fpc_tac */
	if (dev->kobj.parent && dev->kobj.parent->parent && dev->kobj.parent->parent->parent) {
		fpc->soc_kobj = kobject_create_and_add("soc", dev->kobj.parent->parent->parent);
		if (fpc->soc_kobj) {
			if (sysfs_create_link(fpc->soc_kobj, &dev->kobj, "soc:fp_fpc1020"))
				dev_warn(dev, "failed to create /sys/devices/soc/soc:fp_fpc1020 link\n");
		}
	}

	fpc1020_hw_reset(fpc);
	dev_info(dev, "FPC1020 fingerprint GPIO/IRQ ready (irq=%d)\n", fpc->irq);
	return 0;
}

static void fpc1020_remove(struct platform_device *pdev)
{
	struct fpc1020_data *fpc = platform_get_drvdata(pdev);

	if (fpc->soc_kobj) {
		sysfs_remove_link(fpc->soc_kobj, "soc:fp_fpc1020");
		kobject_put(fpc->soc_kobj);
	}
	sysfs_remove_group(&pdev->dev.kobj, &fpc1020_attr_group);
	fpc1020_set_clocks(fpc, false);
	if (fpc->wakelock_held)
		pm_relax(fpc->dev);
}

static const struct of_device_id fpc1020_of_match[] = {
	{ .compatible = "fpc,fpc1020" },
	{ }
};
MODULE_DEVICE_TABLE(of, fpc1020_of_match);

static struct platform_driver fpc1020_driver = {
	.probe = fpc1020_probe,
	.remove = fpc1020_remove,
	.driver = {
		.name = "fpc1020",
		.of_match_table = fpc1020_of_match,
	},
};

module_platform_driver(fpc1020_driver);

MODULE_DESCRIPTION("FPC1020 TrustZone fingerprint GPIO/IRQ driver");
MODULE_LICENSE("GPL");
