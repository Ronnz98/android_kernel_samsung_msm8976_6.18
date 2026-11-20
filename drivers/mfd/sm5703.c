// SPDX-License-Identifier: GPL-2.0-only
/*
 * Silicon Mitus SM5703 Multi-Function Device core driver
 *
 * Ported from stock 3.10 drivers/mfd/sm5703_core.c and sm5703_irq.c
 * Copyright (C) 2013 Siliconmitus Technology Corp.
 */

#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/mfd/core.h>
#include <linux/mfd/sm5703.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/regmap.h>

static const struct regmap_irq sm5703_irqs[] = {
	/* INT1 (0x00) */
	REGMAP_IRQ_REG(SM5703_IRQ_AICL, 0, BIT(0)),
	REGMAP_IRQ_REG(SM5703_IRQ_BATOVP, 0, BIT(1)),
	REGMAP_IRQ_REG(SM5703_IRQ_LOWBATT, 0, BIT(2)),
	REGMAP_IRQ_REG(SM5703_IRQ_VBUSLIMIT, 0, BIT(3)),
	REGMAP_IRQ_REG(SM5703_IRQ_DISLIMIT, 0, BIT(4)),
	REGMAP_IRQ_REG(SM5703_IRQ_VSYSOLP, 0, BIT(5)),
	REGMAP_IRQ_REG(SM5703_IRQ_OTGFAIL, 0, BIT(6)),

	/* INT2 (0x01) */
	REGMAP_IRQ_REG(SM5703_IRQ_THEMREG, 1, BIT(0)),
	REGMAP_IRQ_REG(SM5703_IRQ_THEMSHDN, 1, BIT(1)),
	REGMAP_IRQ_REG(SM5703_IRQ_VSYSNG, 1, BIT(2)),
	REGMAP_IRQ_REG(SM5703_IRQ_VSYSOK, 1, BIT(3)),
	REGMAP_IRQ_REG(SM5703_IRQ_NOBAT, 1, BIT(4)),
	REGMAP_IRQ_REG(SM5703_IRQ_PRETMROFF, 1, BIT(5)),
	REGMAP_IRQ_REG(SM5703_IRQ_FASTTMROFF, 1, BIT(6)),

	/* INT3 (0x02) */
	REGMAP_IRQ_REG(SM5703_IRQ_CHGON, 2, BIT(0)),
	REGMAP_IRQ_REG(SM5703_IRQ_Q4FULLON, 2, BIT(1)),
	REGMAP_IRQ_REG(SM5703_IRQ_TOPOFF, 2, BIT(2)),
	REGMAP_IRQ_REG(SM5703_IRQ_DONE, 2, BIT(3)),
	REGMAP_IRQ_REG(SM5703_IRQ_CHGRSTF, 2, BIT(4)),

	/* INT4 (0x03) */
	REGMAP_IRQ_REG(SM5703_IRQ_FLEDSHORT, 3, BIT(0)),
	REGMAP_IRQ_REG(SM5703_IRQ_FLEDOPEN, 3, BIT(1)),
	REGMAP_IRQ_REG(SM5703_IRQ_BOOSTPOK_NG, 3, BIT(2)),
	REGMAP_IRQ_REG(SM5703_IRQ_BOOSTPOK, 3, BIT(3)),
	REGMAP_IRQ_REG(SM5703_IRQ_ABSTMRON, 3, BIT(4)),
};

static const struct regmap_irq_chip sm5703_irq_chip = {
	.name		= "sm5703",
	.status_base	= SM5703_REG_INT1,
	.mask_base	= SM5703_REG_INTMSK1,
	.num_regs	= 4,
	.irqs		= sm5703_irqs,
	.num_irqs	= ARRAY_SIZE(sm5703_irqs),
};

static const struct resource sm5703_charger_resources[] = {
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_AICL, "aicl"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_BATOVP, "batovp"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_LOWBATT, "lowbatt"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_VBUSLIMIT, "vbuslimit"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_DISLIMIT, "dislimit"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_VSYSOLP, "vsysolp"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_OTGFAIL, "otgfail"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_THEMREG, "themreg"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_THEMSHDN, "themshdn"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_VSYSNG, "vsysng"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_VSYSOK, "vsysok"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_NOBAT, "nobat"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_PRETMROFF, "pretmroff"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_FASTTMROFF, "fasttmroff"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_CHGON, "chgon"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_Q4FULLON, "q4fullon"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_TOPOFF, "topoff"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_DONE, "done"),
	DEFINE_RES_IRQ_NAMED(SM5703_IRQ_CHGRSTF, "chgrstf"),
};

static const struct mfd_cell sm5703_devs[] = {
	{
		.name = "sm5703-charger",
		.of_compatible = "siliconmitus,sm5703-charger",
		.resources = sm5703_charger_resources,
		.num_resources = ARRAY_SIZE(sm5703_charger_resources),
	},
};

static bool sm5703_volatile_reg(struct device *dev, unsigned int reg)
{
	switch (reg) {
	case SM5703_REG_INT1 ... SM5703_REG_INT4:
	case SM5703_REG_STATUS1 ... SM5703_REG_STATUS4:
	case SM5703_REG_STATUS5:
		return true;
	default:
		return false;
	}
}

static const struct regmap_config sm5703_regmap_config = {
	.reg_bits	= 8,
	.val_bits	= 8,
	.max_register	= SM5703_REG_STATUS5,
	.volatile_reg	= sm5703_volatile_reg,
};

static int sm5703_i2c_probe(struct i2c_client *i2c)
{
	struct sm5703_dev *sm5703;
	struct irq_domain *irq_domain = NULL;
	unsigned int dev_id, dummy;
	int i, ret;

	sm5703 = devm_kzalloc(&i2c->dev, sizeof(*sm5703), GFP_KERNEL);
	if (!sm5703)
		return -ENOMEM;

	i2c_set_clientdata(i2c, sm5703);
	sm5703->dev = &i2c->dev;
	sm5703->irq = i2c->irq;

	/*
	 * Drive MRSTB high to signal the PMIC that the system is alive
	 * and prevent an automatic hardware reset.
	 */
	sm5703->mrstb_gpio = devm_gpiod_get_optional(sm5703->dev, "mrstb",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(sm5703->mrstb_gpio))
		return dev_err_probe(sm5703->dev, PTR_ERR(sm5703->mrstb_gpio),
				     "Failed to request mrstb GPIO\n");

	sm5703->regmap = devm_regmap_init_i2c(i2c, &sm5703_regmap_config);
	if (IS_ERR(sm5703->regmap))
		return dev_err_probe(sm5703->dev, PTR_ERR(sm5703->regmap),
				     "Failed to initialize regmap\n");

	ret = regmap_read(sm5703->regmap, SM5703_REG_DEVICE_ID, &dev_id);
	if (ret)
		return dev_err_probe(sm5703->dev, ret,
				     "Failed to read device ID\n");

	dev_info(sm5703->dev, "SM5703 MFD found (device id: 0x%02x)\n", dev_id);

	/* Mask all interrupts and clear pending latched status bits */
	for (i = 0; i < 4; i++) {
		regmap_write(sm5703->regmap, SM5703_REG_INTMSK1 + i, 0xff);
		regmap_read(sm5703->regmap, SM5703_REG_INT1 + i, &dummy);
	}

	if (sm5703->irq > 0) {
		ret = devm_regmap_add_irq_chip(sm5703->dev, sm5703->regmap,
					       sm5703->irq,
					       IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					       0, &sm5703_irq_chip,
					       &sm5703->irq_data);
		if (ret)
			return dev_err_probe(sm5703->dev, ret,
					     "Failed to register IRQ chip\n");

		irq_domain = regmap_irq_get_domain(sm5703->irq_data);
	}

	ret = devm_mfd_add_devices(sm5703->dev, PLATFORM_DEVID_NONE,
				   sm5703_devs, ARRAY_SIZE(sm5703_devs),
				   NULL, 0, irq_domain);
	if (ret)
		return dev_err_probe(sm5703->dev, ret,
				     "Failed to add SM5703 child devices\n");

	device_init_wakeup(sm5703->dev, true);

	return 0;
}

static void sm5703_i2c_shutdown(struct i2c_client *i2c)
{
	struct sm5703_dev *sm5703 = i2c_get_clientdata(i2c);

	if (!sm5703 || !sm5703->regmap)
		return;

	regmap_update_bits(sm5703->regmap, SM5703_REG_CNTL,
			   SM5703_OPERATION_MODE_MASK,
			   SM5703_OPERATION_MODE_CHG_ON);
}

static int sm5703_suspend(struct device *dev)
{
	struct sm5703_dev *sm5703 = dev_get_drvdata(dev);

	if (device_may_wakeup(dev) && sm5703->irq > 0)
		enable_irq_wake(sm5703->irq);

	return 0;
}

static int sm5703_resume(struct device *dev)
{
	struct sm5703_dev *sm5703 = dev_get_drvdata(dev);

	if (device_may_wakeup(dev) && sm5703->irq > 0)
		disable_irq_wake(sm5703->irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sm5703_pm_ops, sm5703_suspend, sm5703_resume);

static const struct i2c_device_id sm5703_i2c_id[] = {
	{ "sm5703" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sm5703_i2c_id);

static const struct of_device_id sm5703_of_match[] = {
	{ .compatible = "siliconmitus,sm5703" },
	{ }
};
MODULE_DEVICE_TABLE(of, sm5703_of_match);

static struct i2c_driver sm5703_driver = {
	.driver = {
		.name = "sm5703",
		.of_match_table = sm5703_of_match,
		.pm = pm_sleep_ptr(&sm5703_pm_ops),
	},
	.probe = sm5703_i2c_probe,
	.shutdown = sm5703_i2c_shutdown,
	.id_table = sm5703_i2c_id,
};
module_i2c_driver(sm5703_driver);

MODULE_DESCRIPTION("Silicon Mitus SM5703 multi-function core driver");
MODULE_LICENSE("GPL");
