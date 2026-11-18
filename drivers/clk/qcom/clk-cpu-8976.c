// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm MSM8956/MSM8976 CPU clock controller
 *
 * Ported from the Samsung 3.10 clock-cpu-8976.c. The Cortex-A53 cluster, the
 * Cortex-A72 cluster and the CCI each have a mux and half-integer divider
 * fed by an HFPLL, half of its rate, GPLL0 or GPLL4.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include <dt-bindings/clock/qcom,msm8976-cpucc.h>

#include "clk-regmap.h"
#include "clk-regmap-mux-div.h"

#define CPUCC_CBCR		0x8
#define CPUCC_CBCR_EN		BIT(0)

/* Source select values of the muxes */
#define SRC_GPLL4		1
#define SRC_PLL_MAIN		3
#define SRC_GPLL0		4
#define SRC_PLL			5

/* GPLL0 is 800 MHz: these dividers give the safe 400 MHz and 200 MHz */
#define SAFE_DIV_CPU		3
#define SAFE_DIV_CCI		7

static const char * const pll_names[] = { "a53pll", "a72pll", "ccipll" };
static const char * const mux_names[] = { "a53mux", "a72mux", "ccimux" };

static const u32 cpu_parent_map[] = { SRC_PLL, SRC_PLL_MAIN, SRC_GPLL0, SRC_GPLL4 };
static const u32 cci_parent_map[] = { SRC_PLL, SRC_PLL_MAIN, SRC_GPLL0 };

struct cpucc_cluster {
	struct clk_regmap_mux_div md;
	u32 safe_div;
};

static const struct regmap_config cpucc_regmap_config = {
	.reg_bits	= 32,
	.reg_stride	= 4,
	.val_bits	= 32,
	.max_register	= 0xc,
};

/*
 * Switch to a safe source while the PLL is reprogrammed. The mux is moved
 * back by the clock framework once the new rate is set.
 */
static int cpucc_notifier_cb(struct notifier_block *nb, unsigned long event,
			     void *data)
{
	struct clk_regmap_mux_div *md = container_of(nb,
						struct clk_regmap_mux_div,
						clk_nb);
	struct cpucc_cluster *cl = container_of(md, struct cpucc_cluster, md);
	int ret = 0;

	if (event == PRE_RATE_CHANGE)
		ret = mux_div_set_src_div(md, SRC_GPLL0, cl->safe_div);

	return notifier_from_errno(ret);
}

static int cpucc_register_cluster(struct device *dev, struct regmap *regmap,
				  struct clk_hw_onecell_data *data,
				  unsigned int id)
{
	struct clk_parent_data pdata[4] = { };
	struct clk_init_data init = { };
	struct cpucc_cluster *cl;
	struct clk_hw *pll_main;
	struct clk *pll;
	char *name;
	int ret, np;

	cl = devm_kzalloc(dev, sizeof(*cl), GFP_KERNEL);
	if (!cl)
		return -ENOMEM;

	name = devm_kasprintf(dev, GFP_KERNEL, "%s_pll_main", pll_names[id]);
	if (!name)
		return -ENOMEM;

	/* Half of the HFPLL rate, a separate mux input */
	pll_main = devm_clk_hw_register_fixed_factor_index(dev, name, id,
						CLK_SET_RATE_PARENT, 1, 2);
	if (IS_ERR(pll_main))
		return PTR_ERR(pll_main);

	pdata[0].fw_name = pll_names[id];
	pdata[1].hw = pll_main;
	pdata[2].fw_name = "gpll0";
	if (id == CPUCC_CCI) {
		np = 3;
		cl->md.parent_map = cci_parent_map;
		cl->safe_div = SAFE_DIV_CCI;
	} else {
		pdata[3].fw_name = "gpll4";
		np = 4;
		cl->md.parent_map = cpu_parent_map;
		cl->safe_div = SAFE_DIV_CPU;
	}

	init.name = mux_names[id];
	init.parent_data = pdata;
	init.num_parents = np;
	init.ops = &clk_regmap_mux_div_ops;
	init.flags = CLK_IS_CRITICAL | CLK_SET_RATE_PARENT;

	cl->md.clkr.hw.init = &init;
	cl->md.clkr.regmap = regmap;
	cl->md.reg_offset = 0;
	cl->md.hid_width = 5;
	cl->md.hid_shift = 0;
	cl->md.src_width = 3;
	cl->md.src_shift = 8;

	pll = devm_clk_get(dev, pll_names[id]);
	if (IS_ERR(pll))
		return dev_err_probe(dev, PTR_ERR(pll), "no %s clock\n",
				     pll_names[id]);

	cl->md.pclk = pll;
	cl->md.clk_nb.notifier_call = cpucc_notifier_cb;
	ret = devm_clk_notifier_register(dev, pll, &cl->md.clk_nb);
	if (ret)
		return dev_err_probe(dev, ret, "notifier for %s failed\n",
				     mux_names[id]);

	ret = devm_clk_register_regmap(dev, &cl->md.clkr);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register %s\n",
				     mux_names[id]);

	data->hws[id] = &cl->md.clkr.hw;

	/*
	 * Like the stock kernel, start the Cortex-A72 cluster at the rate of
	 * GPLL0 and enable its core branch clock.
	 */
	if (id == CPUCC_A72) {
		ret = mux_div_set_src_div(&cl->md, SRC_GPLL0, 1);
		if (ret)
			return ret;
		regmap_update_bits(regmap, CPUCC_CBCR, CPUCC_CBCR_EN,
				   CPUCC_CBCR_EN);
	}

	return 0;
}

static int cpucc_msm8976_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_hw_onecell_data *data;
	unsigned int i;
	int ret;

	data = devm_kzalloc(dev, struct_size(data, hws, ARRAY_SIZE(mux_names)),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->num = ARRAY_SIZE(mux_names);

	for (i = 0; i < ARRAY_SIZE(mux_names); i++) {
		struct resource *res;
		struct regmap *regmap;
		void __iomem *base;

		/*
		 * The Cortex-A72 mux lies inside the register range of the
		 * APCS mailbox, which owns it, so the region is not requested.
		 */
		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res)
			return -EINVAL;

		base = devm_ioremap(dev, res->start, resource_size(res));
		if (!base)
			return -ENOMEM;

		regmap = devm_regmap_init_mmio(dev, base, &cpucc_regmap_config);
		if (IS_ERR(regmap))
			return PTR_ERR(regmap);

		ret = cpucc_register_cluster(dev, regmap, data, i);
		if (ret)
			return ret;
	}

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static const struct of_device_id cpucc_msm8976_match_table[] = {
	{ .compatible = "qcom,msm8976-cpucc" },
	{ }
};
MODULE_DEVICE_TABLE(of, cpucc_msm8976_match_table);

static struct platform_driver cpucc_msm8976_driver = {
	.probe = cpucc_msm8976_probe,
	.driver = {
		.name = "qcom-msm8976-cpucc",
		.of_match_table = cpucc_msm8976_match_table,
	},
};
module_platform_driver(cpucc_msm8976_driver);

MODULE_DESCRIPTION("Qualcomm MSM8956/MSM8976 CPU clock controller driver");
MODULE_LICENSE("GPL");
