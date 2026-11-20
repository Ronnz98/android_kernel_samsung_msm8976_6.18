// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm 28nm HPM DSI PLL Common Clock Framework driver for MSM8976 MDSS
 *
 * Ported from stock 3.10 drivers/clk/qcom/mdss/mdss-dsi-pll-28hpm.c and
 * mdss-dsi-pll-util.c to Linux 6.18 Common Clock Framework so mainline
 * gcc-msm8976 consumes DSI_BYTE_PLL_CLK (0) and DSI_PIXEL_PLL_CLK (1).
 */

#include <dt-bindings/clock/qcom,dsi-phy-28nm.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>

#define DSI_PHY_PLL_UNIPHY_PLL_REFCLK_CFG	0x0000
#define DSI_PHY_PLL_UNIPHY_PLL_POSTDIV1_CFG	0x0004
#define DSI_PHY_PLL_UNIPHY_PLL_CHGPUMP_CFG	0x0008
#define DSI_PHY_PLL_UNIPHY_PLL_VCOLPF_CFG	0x000c
#define DSI_PHY_PLL_UNIPHY_PLL_VREG_CFG		0x0010
#define DSI_PHY_PLL_UNIPHY_PLL_PWRGEN_CFG	0x0014
#define DSI_PHY_PLL_UNIPHY_PLL_GLB_CFG		0x0020
#define DSI_PHY_PLL_UNIPHY_PLL_POSTDIV2_CFG	0x0024
#define DSI_PHY_PLL_UNIPHY_PLL_POSTDIV3_CFG	0x0028
#define DSI_PHY_PLL_UNIPHY_PLL_LPFR_CFG		0x002c
#define DSI_PHY_PLL_UNIPHY_PLL_LPFC1_CFG	0x0030
#define DSI_PHY_PLL_UNIPHY_PLL_LPFC2_CFG	0x0034
#define DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG0		0x0038
#define DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG1		0x003c
#define DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG2		0x0040
#define DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG3		0x0044
#define DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG4		0x0048
#define DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG0		0x004c
#define DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG1		0x0050
#define DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG2		0x0054
#define DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG3		0x0058
#define DSI_PHY_PLL_UNIPHY_PLL_LKDET_CFG0	0x005c
#define DSI_PHY_PLL_UNIPHY_PLL_LKDET_CFG1	0x0060
#define DSI_PHY_PLL_UNIPHY_PLL_LKDET_CFG2	0x0064
#define DSI_PHY_PLL_UNIPHY_PLL_TEST_CFG		0x0068
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG0		0x006c
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG1		0x0070
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG3		0x0078
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG4		0x007c
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG6		0x0084
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG7		0x0088
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG8		0x008c
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG9		0x0090
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG10	0x0094
#define DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG11	0x0098
#define DSI_PHY_PLL_UNIPHY_PLL_EFUSE_CFG	0x009c
#define DSI_PHY_PLL_UNIPHY_PLL_STATUS		0x00c0

#define VCO_REF_CLK_RATE			19200000UL
#define VCO_MIN_RATE				350000000UL
#define VCO_MAX_RATE				750000000UL
#define DSI_PLL_POLL_DELAY_US			100
#define DSI_PLL_POLL_TIMEOUT_US			10000

struct lpfr_cfg {
	unsigned long vco_rate;
	u32 r;
};

static const struct lpfr_cfg lpfr_lut[] = {
	{ 479500000,  8 },
	{ 480000000, 11 },
	{ 575500000,  8 },
	{ 576000000, 12 },
	{ 610500000,  8 },
	{ 659500000,  9 },
	{ 671500000, 10 },
	{ 672000000, 14 },
	{ 708500000, 10 },
	{ 750000000, 11 },
};

struct mdss_dsi_pll_28nm {
	struct clk_hw vco_hw;
	struct device *dev;
	void __iomem *pll_base;
	void __iomem *gdsc_base;
	struct clk *iface_clk;
	u32 index;
	bool ssc_en;
	bool ssc_center;
	u32 ssc_freq;
	u32 ssc_ppm;
	bool pll_on;
	unsigned long cached_vco_rate;
	struct clk_hw_onecell_data *clk_data;
};

#define to_mdss_dsi_pll(hw) container_of(hw, struct mdss_dsi_pll_28nm, vco_hw)

static bool mdss_dsi_pll_gdsc_enabled(struct mdss_dsi_pll_28nm *pll)
{
	if (!pll->gdsc_base)
		return true;

	return !!(readl_relaxed(pll->gdsc_base) & BIT(31));
}

static int mdss_dsi_pll_res_enable(struct mdss_dsi_pll_28nm *pll)
{
	int rc;

	rc = pm_runtime_resume_and_get(pll->dev);
	if (rc < 0)
		return rc;

	if (pll->iface_clk) {
		rc = clk_prepare_enable(pll->iface_clk);
		if (rc) {
			pm_runtime_put_sync(pll->dev);
			return rc;
		}
	}

	return 0;
}

static void mdss_dsi_pll_res_disable(struct mdss_dsi_pll_28nm *pll)
{
	if (pll->iface_clk)
		clk_disable_unprepare(pll->iface_clk);
	pm_runtime_put_sync(pll->dev);
}

static void mdss_dsi_pll_sw_reset(struct mdss_dsi_pll_28nm *pll)
{
	writel_relaxed(0x01, pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_TEST_CFG);
	wmb(); /* ensure reset assert completes */
	udelay(1);
	writel_relaxed(0x00, pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_TEST_CFG);
	wmb(); /* ensure reset deassert completes */
	udelay(1);
}

static bool mdss_dsi_pll_lock_status(struct mdss_dsi_pll_28nm *pll)
{
	u32 status;

	if (readl_poll_timeout_atomic(
			pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_STATUS,
			status, (status & BIT(0)),
			DSI_PLL_POLL_DELAY_US, DSI_PLL_POLL_TIMEOUT_US))
		return false;

	return true;
}

static int mdss_dsi_pll_vco_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	req->rate = clamp_t(unsigned long, req->rate,
			    VCO_MIN_RATE, VCO_MAX_RATE);
	return 0;
}

static int mdss_dsi_pll_vco_set_rate(struct clk_hw *hw, unsigned long rate,
				     unsigned long parent_rate)
{
	struct mdss_dsi_pll_28nm *pll = to_mdss_dsi_pll(hw);
	unsigned long ref_rate = parent_rate ? parent_rate : VCO_REF_CLK_RATE;
	void __iomem *base = pll->pll_base;
	s32 rem;
	s64 frac_n_mode, ref_doubler_en_b, refclk_cfg;
	s64 ref_clk_to_pll, div_fb, frac_n_value;
	s64 sdm_cfg0, sdm_cfg1, sdm_cfg2, sdm_cfg3;
	s64 cal_cfg10, cal_cfg11;
	u32 lpfr_res;
	int i, rc;

	for (i = 0; i < ARRAY_SIZE(lpfr_lut); i++) {
		if (rate <= lpfr_lut[i].vco_rate)
			break;
	}
	if (i == ARRAY_SIZE(lpfr_lut)) {
		dev_err(pll->dev, "vco rate %lu out of LPFR range\n", rate);
		return -EINVAL;
	}
	lpfr_res = lpfr_lut[i].r;

	div_s64_rem(rate, ref_rate, &rem);
	if (rem) {
		refclk_cfg = 0x1;
		frac_n_mode = 1;
		ref_doubler_en_b = 0;
	} else {
		refclk_cfg = 0x0;
		frac_n_mode = 0;
		ref_doubler_en_b = 1;
	}

	ref_clk_to_pll = (s64)ref_rate * 2 * refclk_cfg +
			 ref_doubler_en_b * (s64)ref_rate;
	div_fb = div_s64_rem(rate, ref_clk_to_pll, &rem);
	frac_n_value = div_s64((s64)rem * (1 << 16), ref_clk_to_pll);

	if (frac_n_mode) {
		sdm_cfg0 = 0;
		sdm_cfg1 = (div_fb & 0x3f) - 1;
		sdm_cfg3 = div_s64_rem(frac_n_value, 256, &rem);
		sdm_cfg2 = rem;
	} else {
		sdm_cfg0 = BIT(5) | ((div_fb & 0x3f) - 1);
		sdm_cfg1 = 0;
		sdm_cfg2 = 0;
		sdm_cfg3 = 0;
	}

	cal_cfg11 = div_s64_rem(rate, 256 * 1000000, &rem);
	cal_cfg10 = rem / 1000000;

	rc = mdss_dsi_pll_res_enable(pll);
	if (rc)
		return rc;

	mdss_dsi_pll_sw_reset(pll);

	/* Force postdiv2 to div-4 (matches byte_clk fixed factor /4) */
	writel_relaxed(3, base + DSI_PHY_PLL_UNIPHY_PLL_POSTDIV2_CFG);

	writel_relaxed(lpfr_res, base + DSI_PHY_PLL_UNIPHY_PLL_LPFR_CFG);
	writel_relaxed(0x70, base + DSI_PHY_PLL_UNIPHY_PLL_LPFC1_CFG);
	writel_relaxed(0x15, base + DSI_PHY_PLL_UNIPHY_PLL_LPFC2_CFG);

	writel_relaxed(0x02, base + DSI_PHY_PLL_UNIPHY_PLL_CHGPUMP_CFG);
	writel_relaxed(0x2b, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG3);
	writel_relaxed(0x66, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG4);
	writel_relaxed(0x0d, base + DSI_PHY_PLL_UNIPHY_PLL_LKDET_CFG2);

	if (!pll->ssc_en) {
		writel_relaxed((u32)(sdm_cfg1 & 0xff),
			       base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG1);
		writel_relaxed((u32)(sdm_cfg2 & 0xff),
			       base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG2);
		writel_relaxed((u32)(sdm_cfg3 & 0xff),
			       base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG3);
	} else {
		s32 kdiv = DIV_ROUND_CLOSEST(ref_rate, 1000000) - 1;
		s64 triang_steps = DIV_ROUND_CLOSEST(ref_rate,
				   pll->ssc_freq * (kdiv + 1));
		s64 ppm_freq = div_s64((s64)rate * pll->ssc_ppm, 1000000);
		s64 incr = div64_s64(ppm_freq * 65536,
				     (s64)ref_rate * 2 * triang_steps);
		s64 spread_freq = pll->ssc_center ?
				  (s64)rate - (ppm_freq / 2) :
				  (s64)rate - ppm_freq;
		s64 div_rf = div_s64(spread_freq, 2 * (s64)ref_rate);
		s64 ssc_dc_off = div_rf - 1;
		s64 ssc_frac;

		div_s64_rem(spread_freq, 2 * (s64)ref_rate, &rem);
		ssc_frac = div_s64((s64)rem * 65536, 2 * (s64)ref_rate);

		writel_relaxed((u32)ssc_dc_off,
			       base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG1);
		writel_relaxed((u32)(ssc_frac & 0xff),
			       base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG2);
		writel_relaxed((u32)((ssc_frac >> 8) & 0xff),
			       base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG3);
		writel_relaxed((u32)kdiv,
			       base + DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG0);
		writel_relaxed((u32)(incr & 0xff),
			       base + DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG1);
		writel_relaxed((u32)((incr >> 8) & 0x3),
			       base + DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG2);
		writel_relaxed((u32)triang_steps,
			       base + DSI_PHY_PLL_UNIPHY_PLL_SSC_CFG3);
	}
	writel_relaxed(0x00, base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG4);

	wmb(); /* ensure SDM writes complete before delay */
	udelay(1);

	writel_relaxed((u32)refclk_cfg,
		       base + DSI_PHY_PLL_UNIPHY_PLL_REFCLK_CFG);
	writel_relaxed(0x00, base + DSI_PHY_PLL_UNIPHY_PLL_PWRGEN_CFG);
	writel_relaxed(0x71, base + DSI_PHY_PLL_UNIPHY_PLL_VCOLPF_CFG);
	writel_relaxed((u32)sdm_cfg0, base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG0);
	writel_relaxed(0x12, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG0);
	writel_relaxed(0x30, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG6);
	writel_relaxed(0x00, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG7);
	writel_relaxed(0x60, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG8);
	writel_relaxed(0x00, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG9);
	writel_relaxed((u32)(cal_cfg10 & 0xff),
		       base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG10);
	writel_relaxed((u32)(cal_cfg11 & 0xff),
		       base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG11);
	writel_relaxed(0x20, base + DSI_PHY_PLL_UNIPHY_PLL_EFUSE_CFG);
	wmb(); /* flush PLL configuration */

	pll->cached_vco_rate = rate;
	mdss_dsi_pll_res_disable(pll);

	return 0;
}

static unsigned long mdss_dsi_pll_vco_recalc_rate(struct clk_hw *hw,
						  unsigned long parent_rate)
{
	struct mdss_dsi_pll_28nm *pll = to_mdss_dsi_pll(hw);
	unsigned long ref_clk = parent_rate ? parent_rate : VCO_REF_CLK_RATE;
	void __iomem *base = pll->pll_base;
	u32 sdm0, doubler, sdm_byp_div;
	u32 sdm_dc_off, sdm_freq_seed, sdm2, sdm3;
	unsigned long vco_rate;

	if (!mdss_dsi_pll_gdsc_enabled(pll))
		return pll->cached_vco_rate;

	if (pll->iface_clk && clk_prepare_enable(pll->iface_clk))
		return pll->cached_vco_rate;

	doubler = readl_relaxed(base + DSI_PHY_PLL_UNIPHY_PLL_REFCLK_CFG) & BIT(0);
	ref_clk += doubler * ref_clk;

	sdm0 = readl_relaxed(base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG0);
	if (sdm0 & BIT(5)) {
		sdm_byp_div = (sdm0 & 0x1f) + 1;
		vco_rate = ref_clk * sdm_byp_div;
	} else {
		sdm_dc_off = readl_relaxed(base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG1) & 0x3f;
		sdm2 = readl_relaxed(base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG2) & 0xff;
		sdm3 = readl_relaxed(base + DSI_PHY_PLL_UNIPHY_PLL_SDM_CFG3) & 0xff;
		sdm_freq_seed = (sdm3 << 8) | sdm2;
		vco_rate = ref_clk * (sdm_dc_off + 1) +
			   mult_frac(ref_clk, sdm_freq_seed, BIT(16));
	}

	if (pll->iface_clk)
		clk_disable_unprepare(pll->iface_clk);

	return vco_rate;
}

static int mdss_dsi_pll_vco_is_enabled(struct clk_hw *hw)
{
	struct mdss_dsi_pll_28nm *pll = to_mdss_dsi_pll(hw);
	bool locked;

	if (!mdss_dsi_pll_gdsc_enabled(pll))
		return 0;

	if (pll->iface_clk && clk_prepare_enable(pll->iface_clk))
		return 0;

	locked = !!(readl_relaxed(pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_STATUS) & BIT(0));

	if (pll->iface_clk)
		clk_disable_unprepare(pll->iface_clk);

	return locked;
}

static int mdss_dsi_pll_vco_prepare(struct clk_hw *hw)
{
	struct mdss_dsi_pll_28nm *pll = to_mdss_dsi_pll(hw);
	void __iomem *base = pll->pll_base;
	int rc;

	if (pll->pll_on)
		return 0;

	rc = mdss_dsi_pll_res_enable(pll);
	if (rc)
		return rc;

	/* Lock detect & calibration settings for 28nm HPM (MSM8976) */
	writel_relaxed(0x0d, base + DSI_PHY_PLL_UNIPHY_PLL_LKDET_CFG2);
	writel_relaxed(0x34, base + DSI_PHY_PLL_UNIPHY_PLL_CAL_CFG1);
	writel_relaxed(0x10, base + DSI_PHY_PLL_UNIPHY_PLL_LKDET_CFG0);
	writel_relaxed(0x1a, base + DSI_PHY_PLL_UNIPHY_PLL_LKDET_CFG1);
	wmb(); /* commit lock detect setup */

	writel_relaxed(0x01, base + DSI_PHY_PLL_UNIPHY_PLL_GLB_CFG);
	wmb(); /* power up sequence step 1 */
	writel_relaxed(0x05, base + DSI_PHY_PLL_UNIPHY_PLL_GLB_CFG);
	udelay(50);
	writel_relaxed(0x07, base + DSI_PHY_PLL_UNIPHY_PLL_GLB_CFG);
	udelay(100);
	writel_relaxed(0x0f, base + DSI_PHY_PLL_UNIPHY_PLL_GLB_CFG);
	udelay(1000);

	if (!mdss_dsi_pll_lock_status(pll)) {
		dev_err(pll->dev, "DSI%u PLL lock failed\n", pll->index);
		mdss_dsi_pll_res_disable(pll);
		return -EINVAL;
	}

	pll->pll_on = true;
	return 0;
}

static void mdss_dsi_pll_vco_unprepare(struct clk_hw *hw)
{
	struct mdss_dsi_pll_28nm *pll = to_mdss_dsi_pll(hw);

	if (!pll->pll_on)
		return;

	writel_relaxed(0x00, pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_GLB_CFG);
	wmb(); /* ensure PLL disabled before releasing resources */

	pll->pll_on = false;
	mdss_dsi_pll_res_disable(pll);
}

static const struct clk_ops mdss_dsi_pll_vco_ops = {
	.determine_rate = mdss_dsi_pll_vco_determine_rate,
	.set_rate = mdss_dsi_pll_vco_set_rate,
	.recalc_rate = mdss_dsi_pll_vco_recalc_rate,
	.prepare = mdss_dsi_pll_vco_prepare,
	.unprepare = mdss_dsi_pll_vco_unprepare,
	.is_enabled = mdss_dsi_pll_vco_is_enabled,
};

static int mdss_dsi_pll_28nm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mdss_dsi_pll_28nm *pll;
	struct clk_init_data vco_init = { };
	struct clk_parent_data vco_parent = {
		.fw_name = "ref",
		.name = "xo",
	};
	struct clk_hw *analog_postdiv, *indirect_div2, *byte_mux;
	struct clk_hw *pixel_clk, *byte_clk;
	const struct clk_hw *byte_mux_parents[2];
	struct resource *res;
	const char *spread_mode = NULL;
	char clk_name[40];
	int rc;

	pll = devm_kzalloc(dev, sizeof(*pll), GFP_KERNEL);
	if (!pll)
		return -ENOMEM;

	pll->dev = dev;
	of_property_read_u32(dev->of_node, "cell-index", &pll->index);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pll_base");
	if (!res)
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	pll->pll_base = devm_ioremap_resource(dev, res);
	if (IS_ERR(pll->pll_base))
		return PTR_ERR(pll->pll_base);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "gdsc_base");
	if (res) {
		pll->gdsc_base = devm_ioremap(dev, res->start, resource_size(res));
		if (!pll->gdsc_base)
			return -ENOMEM;
	}

	pll->iface_clk = devm_clk_get_optional(dev, "iface_clk");
	if (IS_ERR(pll->iface_clk))
		return PTR_ERR(pll->iface_clk);

	pll->ssc_en = of_property_read_bool(dev->of_node, "qcom,ssc-enable");
	if (pll->ssc_en) {
		of_property_read_u32(dev->of_node, "qcom,ssc-frequency-hz",
				     &pll->ssc_freq);
		if (pll->ssc_freq < 30000 || pll->ssc_freq > 33000)
			pll->ssc_freq = 30000;

		of_property_read_u32(dev->of_node, "qcom,ssc-ppm", &pll->ssc_ppm);
		if (!pll->ssc_ppm || pll->ssc_ppm > 5000)
			pll->ssc_ppm = 5000;

		if (!of_property_read_string(dev->of_node, "qcom,ssc-spread-mode",
					     &spread_mode) &&
		    !strcmp(spread_mode, "center"))
			pll->ssc_center = true;
	}

	pm_runtime_enable(dev);

	rc = mdss_dsi_pll_res_enable(pll);
	if (rc)
		goto err_pm;

	pll->clk_data = devm_kzalloc(dev,
				     struct_size(pll->clk_data, hws, 2),
				     GFP_KERNEL);
	if (!pll->clk_data) {
		rc = -ENOMEM;
		goto err_res;
	}
	pll->clk_data->num = 2;

	snprintf(clk_name, sizeof(clk_name), "dsi%uvco_clk", pll->index);
	vco_init.name = clk_name;
	vco_init.ops = &mdss_dsi_pll_vco_ops;
	vco_init.parent_data = &vco_parent;
	vco_init.num_parents = 1;
	vco_init.flags = CLK_IGNORE_UNUSED;
	pll->vco_hw.init = &vco_init;

	rc = devm_clk_hw_register(dev, &pll->vco_hw);
	if (rc)
		goto err_res;

	snprintf(clk_name, sizeof(clk_name), "dsi%uanalog_postdiv_clk", pll->index);
	analog_postdiv = devm_clk_hw_register_divider_parent_hw(
			dev, clk_name, &pll->vco_hw, CLK_SET_RATE_PARENT,
			pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_POSTDIV1_CFG,
			0, 4, 0, NULL);
	if (IS_ERR(analog_postdiv)) {
		rc = PTR_ERR(analog_postdiv);
		goto err_res;
	}

	snprintf(clk_name, sizeof(clk_name), "dsi%uindirect_path_div2_clk", pll->index);
	indirect_div2 = devm_clk_hw_register_fixed_factor_parent_hw(
			dev, clk_name, analog_postdiv, CLK_SET_RATE_PARENT, 1, 2);
	if (IS_ERR(indirect_div2)) {
		rc = PTR_ERR(indirect_div2);
		goto err_res;
	}

	snprintf(clk_name, sizeof(clk_name), "dsi%upll", pll->index);
	pixel_clk = devm_clk_hw_register_divider_parent_hw(
			dev, clk_name, &pll->vco_hw, 0,
			pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_POSTDIV3_CFG,
			0, 8, 0, NULL);
	if (IS_ERR(pixel_clk)) {
		rc = PTR_ERR(pixel_clk);
		goto err_res;
	}
	pll->clk_data->hws[DSI_PIXEL_PLL_CLK] = pixel_clk;

	byte_mux_parents[0] = &pll->vco_hw;
	byte_mux_parents[1] = indirect_div2;
	snprintf(clk_name, sizeof(clk_name), "dsi%ubyte_mux", pll->index);
	byte_mux = devm_clk_hw_register_mux_parent_hws(
			dev, clk_name, byte_mux_parents, 2,
			CLK_SET_RATE_PARENT,
			pll->pll_base + DSI_PHY_PLL_UNIPHY_PLL_VREG_CFG,
			1, 1, 0, NULL);
	if (IS_ERR(byte_mux)) {
		rc = PTR_ERR(byte_mux);
		goto err_res;
	}

	snprintf(clk_name, sizeof(clk_name), "dsi%upllbyte", pll->index);
	byte_clk = devm_clk_hw_register_fixed_factor_parent_hw(
			dev, clk_name, byte_mux, CLK_SET_RATE_PARENT, 1, 4);
	if (IS_ERR(byte_clk)) {
		rc = PTR_ERR(byte_clk);
		goto err_res;
	}
	pll->clk_data->hws[DSI_BYTE_PLL_CLK] = byte_clk;

	rc = devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get,
					 pll->clk_data);
	if (rc)
		goto err_res;

	mdss_dsi_pll_res_disable(pll);

	platform_set_drvdata(pdev, pll);
	dev_info(dev, "Registered MDSS DSI%u 28nm HPM PLL clocks\n", pll->index);
	return 0;

err_res:
	mdss_dsi_pll_res_disable(pll);
err_pm:
	pm_runtime_disable(dev);
	return rc;
}

static void mdss_dsi_pll_28nm_remove(struct platform_device *pdev)
{
	pm_runtime_disable(&pdev->dev);
}

static const struct of_device_id mdss_dsi_pll_28nm_dt_match[] = {
	{ .compatible = "qcom,mdss_dsi_pll_8976" },
	{ }
};
MODULE_DEVICE_TABLE(of, mdss_dsi_pll_28nm_dt_match);

static struct platform_driver mdss_dsi_pll_28nm_driver = {
	.probe = mdss_dsi_pll_28nm_probe,
	.remove = mdss_dsi_pll_28nm_remove,
	.driver = {
		.name = "mdss-dsi-pll-28nm",
		.of_match_table = mdss_dsi_pll_28nm_dt_match,
	},
};

static int __init mdss_dsi_pll_28nm_init(void)
{
	return platform_driver_register(&mdss_dsi_pll_28nm_driver);
}
subsys_initcall(mdss_dsi_pll_28nm_init);

static void __exit mdss_dsi_pll_28nm_exit(void)
{
	platform_driver_unregister(&mdss_dsi_pll_28nm_driver);
}
module_exit(mdss_dsi_pll_28nm_exit);

MODULE_DESCRIPTION("Qualcomm MSM8976 28nm HPM MDSS DSI PLL driver");
MODULE_LICENSE("GPL");
