// SPDX-License-Identifier: GPL-2.0
/*
 * Maxim MAX77729 PMIC core driver
 *
 * The MAX77729 is a USB Type-C / PD controller with an integrated switching
 * charger and ModelGauge m5 fuel gauge. The charger (0x69) and the fuel
 * gauge (0x36) live on their own I2C addresses and are described as separate
 * device tree nodes; this driver only owns the PMIC block at 0x66 and acts
 * as the interrupt controller that demultiplexes the shared INTB line:
 *
 *   0 - charger, 1 - topsys, 2 - fuel gauge, 3 - USB Type-C controller
 *
 * Based on the vendor driver, Copyright (C) 2021 Maxim Integrated Products, Inc.
 */

#include <linux/bitfield.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/mfd/max77729-private.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/property.h>
#include <linux/regmap.h>

struct max77729 {
	struct i2c_client	*i2c;
	struct regmap		*regmap;
};

static const struct regmap_range max77729_readable_ranges[] = {
	regmap_reg_range(MAX77729_PMIC_REG_PMICID1, MAX77729_PMIC_REG_BSTOUT_MASK),
	regmap_reg_range(MAX77729_PMIC_REG_FORCE_EN_MASK, MAX77729_PMIC_REG_FORCE_EN_MASK),
	regmap_reg_range(MAX77729_PMIC_REG_INTSRC, MAX77729_PMIC_REG_SYSTEM_INT_MASK),
	regmap_reg_range(MAX77729_PMIC_REG_SW_RESET, MAX77729_PMIC_REG_USBC_RESET),
};

static const struct regmap_range max77729_writable_ranges[] = {
	regmap_reg_range(MAX77729_PMIC_REG_MAINCTRL1, MAX77729_PMIC_REG_BSTOUT_MASK),
	regmap_reg_range(MAX77729_PMIC_REG_FORCE_EN_MASK, MAX77729_PMIC_REG_FORCE_EN_MASK),
	regmap_reg_range(MAX77729_PMIC_REG_INTSRC, MAX77729_PMIC_REG_SYSTEM_INT_MASK),
	regmap_reg_range(MAX77729_PMIC_REG_SW_RESET, MAX77729_PMIC_REG_USBC_RESET),
};

static const struct regmap_access_table max77729_readable_table = {
	.yes_ranges = max77729_readable_ranges,
	.n_yes_ranges = ARRAY_SIZE(max77729_readable_ranges),
};

static const struct regmap_access_table max77729_writable_table = {
	.yes_ranges = max77729_writable_ranges,
	.n_yes_ranges = ARRAY_SIZE(max77729_writable_ranges),
};

static const struct regmap_config max77729_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.rd_table = &max77729_readable_table,
	.wr_table = &max77729_writable_table,
	.max_register = MAX77729_PMIC_REG_USBC_RESET,
};

static const struct regmap_irq max77729_irqs[] = {
	REGMAP_IRQ_REG_LINE(0, BITS_PER_BYTE),	/* charger */
	REGMAP_IRQ_REG_LINE(1, BITS_PER_BYTE),	/* topsys */
	REGMAP_IRQ_REG_LINE(2, BITS_PER_BYTE),	/* fuel gauge */
	REGMAP_IRQ_REG_LINE(3, BITS_PER_BYTE),	/* USB Type-C */
};

static const struct regmap_irq_chip max77729_irq_chip = {
	.name		= "max77729",
	.status_base	= MAX77729_PMIC_REG_INTSRC,
	.mask_base	= MAX77729_PMIC_REG_INTSRC_MASK,
	.num_regs	= 1,
	.irqs		= max77729_irqs,
	.num_irqs	= ARRAY_SIZE(max77729_irqs),
};

static int max77729_i2c_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct regmap_irq_chip_data *irq_data;
	struct max77729 *max77729;
	unsigned int rev;
	int ret;

	max77729 = devm_kzalloc(dev, sizeof(*max77729), GFP_KERNEL);
	if (!max77729)
		return -ENOMEM;

	max77729->i2c = i2c;
	i2c_set_clientdata(i2c, max77729);

	max77729->regmap = devm_regmap_init_i2c(i2c, &max77729_regmap_config);
	if (IS_ERR(max77729->regmap))
		return PTR_ERR(max77729->regmap);

	ret = regmap_read(max77729->regmap, MAX77729_PMIC_REG_PMICREV, &rev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read PMIC revision\n");

	/* The vendor driver only accepts revisions 1..7 */
	rev = FIELD_GET(MAX77729_REVISION_MASK, rev);
	if (!rev)
		return dev_err_probe(dev, -ENODEV, "unsupported PMIC revision 0x%x\n", rev);

	dev_dbg(dev, "PMIC revision 0x%x\n", rev);

	/* Active discharge enable */
	ret = regmap_update_bits(max77729->regmap, MAX77729_PMIC_REG_MAINCTRL1,
				 MAX77729_MAINCTRL1_ACTDISCHG,
				 MAX77729_MAINCTRL1_ACTDISCHG);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable active discharge\n");

	if (!i2c->irq)
		return dev_err_probe(dev, -EINVAL, "missing interrupt\n");

	ret = devm_regmap_add_irq_chip(dev, max77729->regmap, i2c->irq,
				       IRQF_ONESHOT, 0, &max77729_irq_chip,
				       &irq_data);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add IRQ chip\n");

	if (device_property_read_bool(dev, "wakeup-source")) {
		ret = devm_device_init_wakeup(dev);
		if (ret)
			return dev_err_probe(dev, ret, "failed to init wakeup\n");
	}

	return 0;
}

static int max77729_suspend(struct device *dev)
{
	struct i2c_client *i2c = to_i2c_client(dev);

	disable_irq(i2c->irq);

	if (device_may_wakeup(dev))
		enable_irq_wake(i2c->irq);

	return 0;
}

static int max77729_resume(struct device *dev)
{
	struct i2c_client *i2c = to_i2c_client(dev);

	if (device_may_wakeup(dev))
		disable_irq_wake(i2c->irq);

	enable_irq(i2c->irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(max77729_pm_ops, max77729_suspend, max77729_resume);

static const struct of_device_id max77729_of_match[] = {
	{ .compatible = "maxim,max77729" },
	{ }
};
MODULE_DEVICE_TABLE(of, max77729_of_match);

static struct i2c_driver max77729_i2c_driver = {
	.driver = {
		.name		= "max77729",
		.of_match_table	= max77729_of_match,
		.pm		= pm_sleep_ptr(&max77729_pm_ops),
	},
	.probe = max77729_i2c_probe,
};
module_i2c_driver(max77729_i2c_driver);

MODULE_DESCRIPTION("Maxim MAX77729 PMIC core driver");
MODULE_LICENSE("GPL");
