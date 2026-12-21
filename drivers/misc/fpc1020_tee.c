// SPDX-License-Identifier: GPL-2.0-only
/*
 * FPC1020 fingerprint sensor glue driver for TEE-backed sensors.
 */

#define pr_fmt(fmt) "fpc1020: " fmt

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/firmware/qcom/qcom_scm.h>

#define FPC_RESET_LOW_US		3000
#define FPC_RESET_HIGH_US		100
#define FPC_POWER_ON_US			100
#define FPC_WAKEUP_MS			1000
#define FPC_SUPPLY_COUNT		3

struct fpc1020 {
	struct device *dev;
	struct regulator_bulk_data supplies[FPC_SUPPLY_COUNT];
	struct gpio_desc *reset_gpio;
	int irq;
	struct mutex lock;
	bool prepared;
	atomic_t wakeup_enabled;
	unsigned long irq_count;
};

static const char *const fpc_supply_names[FPC_SUPPLY_COUNT] = {
	"vdd-ana", "vcc-spi", "vdd-io",
};

static void fpc1020_hw_reset(struct fpc1020 *fpc)
{
	if (!fpc->reset_gpio)
		return;

	/* Active-high reset pulse, matching the sensor power-up sequence. */
	gpiod_set_value_cansleep(fpc->reset_gpio, 1);
	usleep_range(FPC_RESET_HIGH_US, FPC_RESET_HIGH_US + 100);
	gpiod_set_value_cansleep(fpc->reset_gpio, 0);
	usleep_range(FPC_RESET_LOW_US, FPC_RESET_LOW_US + 100);
	gpiod_set_value_cansleep(fpc->reset_gpio, 1);
	usleep_range(FPC_RESET_LOW_US, FPC_RESET_LOW_US + 100);
}

static int fpc1020_regulator_set(struct fpc1020 *fpc, const char *name,
				 bool enable)
{
	int i;

	for (i = 0; i < FPC_SUPPLY_COUNT; i++) {
		if (strcmp(name, fpc_supply_names[i]))
			continue;
		if (enable) {
			struct regulator *reg = fpc->supplies[i].consumer;

			if (regulator_count_voltages(reg) > 0)
				regulator_set_voltage(reg, 1800000, 1800000);
			return regulator_enable(reg);
		}
		{
			struct regulator *reg = fpc->supplies[i].consumer;

			if (regulator_is_enabled(reg))
				regulator_disable(reg);
			return 0;
		}
		return 0;
	}
	return -EINVAL;
}

static int fpc1020_prepare(struct fpc1020 *fpc, bool enable)
{
	int ret = 0;

	mutex_lock(&fpc->lock);
	if (enable && !fpc->prepared) {
		gpiod_set_value_cansleep(fpc->reset_gpio, 0);
		ret = fpc1020_regulator_set(fpc, "vcc-spi", true);
		if (ret)
			goto out;
		ret = fpc1020_regulator_set(fpc, "vdd-io", true);
		if (ret)
			goto err_spi;
		ret = fpc1020_regulator_set(fpc, "vdd-ana", true);
		if (ret)
			goto err_io;
		usleep_range(FPC_POWER_ON_US, FPC_POWER_ON_US + 100);
		gpiod_set_value_cansleep(fpc->reset_gpio, 1);
		fpc->prepared = true;
	} else if (!enable && fpc->prepared) {
		gpiod_set_value_cansleep(fpc->reset_gpio, 0);
		usleep_range(FPC_POWER_ON_US, FPC_POWER_ON_US + 100);
		fpc1020_regulator_set(fpc, "vdd-ana", false);
		fpc1020_regulator_set(fpc, "vdd-io", false);
		fpc1020_regulator_set(fpc, "vcc-spi", false);
		fpc->prepared = false;
	}
	goto out;

err_io:
	fpc1020_regulator_set(fpc, "vdd-io", false);
err_spi:
	fpc1020_regulator_set(fpc, "vcc-spi", false);
out:
	mutex_unlock(&fpc->lock);
	return ret;
}

static ssize_t device_prepare_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);
	int ret;

	if (!strncmp(buf, "enable", strlen("enable")))
		ret = fpc1020_prepare(fpc, true);
	else if (!strncmp(buf, "disable", strlen("disable")))
		ret = fpc1020_prepare(fpc, false);
	else
		return -EINVAL;

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(device_prepare);

static ssize_t regulator_enable_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);
	char name[16], op;
	int ret;

	if (sscanf(buf, "%15[^,],%c", name, &op) != 2)
		return -EINVAL;
	if (op != 'e' && op != 'd')
		return -EINVAL;

	mutex_lock(&fpc->lock);
	ret = fpc1020_regulator_set(fpc, name, op == 'e');
	mutex_unlock(&fpc->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(regulator_enable);

static ssize_t hw_reset_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);

	mutex_lock(&fpc->lock);
	fpc1020_hw_reset(fpc);
	mutex_unlock(&fpc->lock);
	return count;
}
static DEVICE_ATTR_WO(hw_reset);

static ssize_t wakeup_enable_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);

	if (!strncmp(buf, "enable", strlen("enable")))
		atomic_set(&fpc->wakeup_enabled, 1);
	else if (!strncmp(buf, "disable", strlen("disable")))
		atomic_set(&fpc->wakeup_enabled, 0);
	else
		return -EINVAL;
	return count;
}
static DEVICE_ATTR_WO(wakeup_enable);

static ssize_t handle_wakelock_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_WO(handle_wakelock);

static ssize_t clk_enable_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_WO(clk_enable);

static ssize_t irq_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct fpc1020 *fpc = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%lu\n", fpc->irq_count);
}

static ssize_t irq_store(struct device *dev,
			 struct device_attribute *attr,
			 const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_RW(irq);

static struct attribute *fpc1020_attributes[] = {
	&dev_attr_device_prepare.attr,
	&dev_attr_regulator_enable.attr,
	&dev_attr_hw_reset.attr,
	&dev_attr_wakeup_enable.attr,
	&dev_attr_handle_wakelock.attr,
	&dev_attr_clk_enable.attr,
	&dev_attr_irq.attr,
	NULL,
};

static const struct attribute_group fpc1020_attribute_group = {
	.attrs = fpc1020_attributes,
};

static irqreturn_t fpc1020_irq_handler(int irq, void *data)
{
	struct fpc1020 *fpc = data;

	fpc->irq_count++;
	if (atomic_read(&fpc->wakeup_enabled))
		pm_wakeup_event(fpc->dev, FPC_WAKEUP_MS);

	sysfs_notify(&fpc->dev->kobj, NULL, dev_attr_irq.attr.name);
	return IRQ_HANDLED;
}

static int fpc1020_check_ta(struct fpc1020 *fpc)
{
	const char *name;
	u32 app_id;
	int ret;

	ret = of_property_read_string(fpc->dev->of_node, "qcom,app-name",
				      &name);
	if (ret)
		return ret;

	if (!qcom_scm_is_available())
		return -EPROBE_DEFER;

	ret = qcom_scm_qseecom_app_get_id(name, &app_id);
	if (ret == -ENOENT)
		return -EPROBE_DEFER;
	return ret;
}

static int fpc1020_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fpc1020 *fpc;
	int i, ret;

	fpc = devm_kzalloc(dev, sizeof(*fpc), GFP_KERNEL);
	if (!fpc)
		return -ENOMEM;

	fpc->dev = dev;
	mutex_init(&fpc->lock);
	atomic_set(&fpc->wakeup_enabled, 0);

	ret = fpc1020_check_ta(fpc);
	if (ret)
		return ret;

	for (i = 0; i < FPC_SUPPLY_COUNT; i++)
		fpc->supplies[i].supply = fpc_supply_names[i];
	ret = devm_regulator_bulk_get(dev, FPC_SUPPLY_COUNT, fpc->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get supplies\n");

	fpc->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(fpc->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(fpc->reset_gpio),
				     "failed to get reset GPIO\n");

	fpc->irq = platform_get_irq(pdev, 0);
	if (fpc->irq < 0)
		return fpc->irq;

	ret = devm_request_threaded_irq(dev, fpc->irq, NULL,
					fpc1020_irq_handler, IRQF_ONESHOT,
					dev_name(dev), fpc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ\n");

	if (device_property_read_bool(dev, "wakeup-source")) {
		device_init_wakeup(dev, true);
		enable_irq_wake(fpc->irq);
	}

	platform_set_drvdata(pdev, fpc);

	ret = devm_device_add_group(dev, &fpc1020_attribute_group);
	if (ret)
		return dev_err_probe(dev, ret, "failed to create sysfs\n");

	return 0;
}

static const struct of_device_id fpc1020_of_match[] = {
	{ .compatible = "fpc,tz-fingerprint" },
	{ }
};
MODULE_DEVICE_TABLE(of, fpc1020_of_match);

static struct platform_driver fpc1020_driver = {
	.driver = {
		.name = "fpc1020",
		.of_match_table = fpc1020_of_match,
	},
	.probe = fpc1020_probe,
};
module_platform_driver(fpc1020_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("FPC1020 TEE-backed fingerprint sensor driver");
