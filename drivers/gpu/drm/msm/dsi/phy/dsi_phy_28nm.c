// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015, The Linux Foundation. All rights reserved.
 */

#include <dt-bindings/clock/qcom,dsi-phy-28nm.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>

#include "dsi_phy.h"
#include "dsi.xml.h"
#include "dsi_phy_28nm.xml.h"

/*
 * DSI PLL 28nm - clock diagram (eg: DSI0):
 *
 *         dsi0analog_postdiv_clk
 *                             |         dsi0indirect_path_div2_clk
 *                             |          |
 *                   +------+  |  +----+  |  |\   dsi0byte_mux
 *  dsi0vco_clk --o--| DIV1 |--o--| /2 |--o--| \   |
 *                |  +------+     +----+     | m|  |  +----+
 *                |                          | u|--o--| /4 |-- dsi0pllbyte
 *                |                          | x|     +----+
 *                o--------------------------| /
 *                |                          |/
 *                |          +------+
 *                o----------| DIV3 |------------------------- dsi0pll
 *                           +------+
 */

#define POLL_MAX_READS			10
#define POLL_TIMEOUT_US		50

#define VCO_REF_CLK_RATE		19200000
#define VCO_MIN_RATE			350000000
#define VCO_MAX_RATE			750000000

/* v2.0.0 28nm LP implementation */
#define DSI_PHY_28NM_QUIRK_PHY_LP	BIT(0)
#define DSI_PHY_28NM_QUIRK_PHY_8226	BIT(1)

#define LPFR_LUT_SIZE			10
struct lpfr_cfg {
	unsigned long vco_rate;
	u32 resistance;
};

/* Loop filter resistance: */
static const struct lpfr_cfg lpfr_lut[LPFR_LUT_SIZE] = {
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

struct pll_28nm_cached_state {
	unsigned long vco_rate;
	u8 postdiv3;
	u8 postdiv1;
	u8 byte_mux;
};

struct dsi_pll_28nm {
	struct clk_hw clk_hw;

	struct msm_dsi_phy *phy;

	struct pll_28nm_cached_state cached_state;
};

#define to_pll_28nm(x)	container_of(x, struct dsi_pll_28nm, clk_hw)

static bool pll_28nm_poll_for_ready(struct dsi_pll_28nm *pll_28nm,
				u32 nb_tries, u32 timeout_us)
{
	bool pll_locked = false;
	u32 val;

	while (nb_tries--) {
		val = readl(pll_28nm->phy->pll_base + REG_DSI_28nm_PHY_PLL_STATUS);
		pll_locked = !!(val & DSI_28nm_PHY_PLL_STATUS_PLL_RDY);

		if (pll_locked)
			break;

		udelay(timeout_us);
	}
	DBG("DSI PLL is %slocked", pll_locked ? "" : "*not* ");

	return pll_locked;
}

static void pll_28nm_software_reset(struct dsi_pll_28nm *pll_28nm)
{
	void __iomem *base = pll_28nm->phy->pll_base;

	/*
	 * Add HW recommended delays after toggling the software
	 * reset bit off and back on.
	 */
	writel(DSI_28nm_PHY_PLL_TEST_CFG_PLL_SW_RESET, base + REG_DSI_28nm_PHY_PLL_TEST_CFG);
	udelay(1);
	writel(0, base + REG_DSI_28nm_PHY_PLL_TEST_CFG);
	udelay(1);
}

/*
 * Clock Callbacks
 */
static int dsi_pll_28nm_clk_is_enabled(struct clk_hw *hw);
static unsigned long dsi_pll_28nm_clk_recalc_rate(struct clk_hw *hw,
		unsigned long parent_rate);

static int dsi_pll_28nm_clk_set_rate(struct clk_hw *hw, unsigned long rate,
		unsigned long parent_rate)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);
	struct device *dev = &pll_28nm->phy->pdev->dev;
	void __iomem *base = pll_28nm->phy->pll_base;
	unsigned long div_fbx1000, gen_vco_clk;
	u32 refclk_cfg, frac_n_mode, frac_n_value;
	u32 sdm_cfg0, sdm_cfg1, sdm_cfg2, sdm_cfg3;
	u32 cal_cfg10, cal_cfg11;
	u32 rem;
	int i;

	VERB("rate=%lu, parent's=%lu", rate, parent_rate);

	if (rate < pll_28nm->phy->cfg->min_pll_rate ||
	    rate > pll_28nm->phy->cfg->max_pll_rate) {
		DRM_DEV_ERROR(dev, "invalid VCO rate %lu\n", rate);
		return -EINVAL;
	}

	/*
	 * In bonded dual-DSI mode, slave DSI1 shares master DSI0's PLL and
	 * invokes clk_set_rate() with the same VCO rate after DSI0 has already
	 * locked the PLL. Rewriting PLL SDM/CAL registers while running drops
	 * PLL lock without re-running prepare(). Keep the locked PLL intact.
	 */
	if (pll_28nm->phy->pll_on && dsi_pll_28nm_clk_is_enabled(hw)) {
		unsigned long cur = dsi_pll_28nm_clk_recalc_rate(hw, parent_rate);

		if (cur && abs_diff(cur, rate) < 10000)
			return 0;
	}

	/* Force postdiv2 to be div-4 */
	writel(3, base + REG_DSI_28nm_PHY_PLL_POSTDIV2_CFG);

	/* Configure the Loop filter resistance */
	for (i = 0; i < LPFR_LUT_SIZE; i++)
		if (rate <= lpfr_lut[i].vco_rate)
			break;
	if (i == LPFR_LUT_SIZE) {
		DRM_DEV_ERROR(dev, "unable to get loop filter resistance. vco=%lu\n",
				rate);
		return -EINVAL;
	}
	writel(lpfr_lut[i].resistance, base + REG_DSI_28nm_PHY_PLL_LPFR_CFG);

	/* Loop filter capacitance values : c1 and c2 */
	writel(0x70, base + REG_DSI_28nm_PHY_PLL_LPFC1_CFG);
	writel(0x15, base + REG_DSI_28nm_PHY_PLL_LPFC2_CFG);

	rem = rate % VCO_REF_CLK_RATE;
	if (rem) {
		u32 ref_clk = VCO_REF_CLK_RATE * 2;
		u32 div_fb;

		refclk_cfg = DSI_28nm_PHY_PLL_REFCLK_CFG_DBLR;
		frac_n_mode = 1;
		div_fb = rate / ref_clk;
		rem = rate % ref_clk;
		frac_n_value = div_u64((u64)rem << 16, ref_clk);
		div_fbx1000 = div_fb * 1000;
		gen_vco_clk = rate;
	} else {
		refclk_cfg = 0x0;
		frac_n_mode = 0;
		div_fbx1000 = rate / (VCO_REF_CLK_RATE / 1000);
		gen_vco_clk = div_fbx1000 * (VCO_REF_CLK_RATE / 1000);
		frac_n_value = 0;
	}

	DBG("refclk_cfg = %d", refclk_cfg);
	DBG("div_fb = %lu", div_fbx1000);
	DBG("frac_n_value = %d", frac_n_value);

	DBG("Generated VCO Clock: %lu", gen_vco_clk);
	rem = 0;
	if (frac_n_mode) {
		sdm_cfg0 = 0x0;
		sdm_cfg0 |= DSI_28nm_PHY_PLL_SDM_CFG0_BYP_DIV(0);
		/* Match stock 3.10: write DC_OFFSET cleanly without stale DITHER_EN */
		sdm_cfg1 = DSI_28nm_PHY_PLL_SDM_CFG1_DC_OFFSET(
				(u32)(((div_fbx1000 / 1000) & 0x3f) - 1));
		sdm_cfg3 = frac_n_value >> 8;
		sdm_cfg2 = frac_n_value & 0xff;
	} else {
		sdm_cfg0 = DSI_28nm_PHY_PLL_SDM_CFG0_BYP;
		sdm_cfg0 |= DSI_28nm_PHY_PLL_SDM_CFG0_BYP_DIV(
				(u32)(((div_fbx1000 / 1000) & 0x3f) - 1));
		sdm_cfg1 = DSI_28nm_PHY_PLL_SDM_CFG1_DC_OFFSET(0);
		sdm_cfg2 = 0;
		sdm_cfg3 = 0;
	}

	DBG("sdm_cfg0=%d", sdm_cfg0);
	DBG("sdm_cfg1=%d", sdm_cfg1);
	DBG("sdm_cfg2=%d", sdm_cfg2);
	DBG("sdm_cfg3=%d", sdm_cfg3);

	cal_cfg11 = (u32)(gen_vco_clk / (256 * 1000000));
	cal_cfg10 = (u32)((gen_vco_clk % (256 * 1000000)) / 1000000);
	DBG("cal_cfg10=%d, cal_cfg11=%d", cal_cfg10, cal_cfg11);

	writel(0x02, base + REG_DSI_28nm_PHY_PLL_CHGPUMP_CFG);
	writel(0x2b, base + REG_DSI_28nm_PHY_PLL_CAL_CFG3);
	writel(0x66, base + REG_DSI_28nm_PHY_PLL_CAL_CFG4);
	writel(0x0d, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);

	/*
	 * Stock 3.10 msm8976-v1.1.dtsi enables down-spread SSC (30 kHz,
	 * 5000 ppm) on mdss_dsi0_pll (28nm HPM Fam-B).
	 */
	if (pll_28nm->phy->cfg == &dsi_phy_28nm_hpm_famb_cfgs &&
	    pll_28nm->phy->id == DSI_0 && frac_n_mode) {
		u32 kdiv = DIV_ROUND_CLOSEST(VCO_REF_CLK_RATE, 1000000) - 1;
		u32 triang_steps = DIV_ROUND_CLOSEST(VCO_REF_CLK_RATE,
						     30000 * (kdiv + 1));
		u64 ppm_freq = div_u64((u64)gen_vco_clk * 5000, 1000000);
		u64 incr = div64_u64(ppm_freq * 65536,
				     (u64)VCO_REF_CLK_RATE * 2 * triang_steps);
		u64 spread_freq = gen_vco_clk - ppm_freq;
		u32 ref2 = VCO_REF_CLK_RATE * 2;
		u32 ssc_rem = 0;
		u32 div_rf = div_u64_rem(spread_freq, ref2, &ssc_rem);
		u32 ssc_frac = div_u64((u64)ssc_rem * 65536, ref2);

		writel(DSI_28nm_PHY_PLL_SDM_CFG1_DC_OFFSET(div_rf - 1),
		       base + REG_DSI_28nm_PHY_PLL_SDM_CFG1);
		writel(DSI_28nm_PHY_PLL_SDM_CFG2_FREQ_SEED_7_0(ssc_frac & 0xff),
		       base + REG_DSI_28nm_PHY_PLL_SDM_CFG2);
		writel(DSI_28nm_PHY_PLL_SDM_CFG3_FREQ_SEED_15_8((ssc_frac >> 8) & 0xff),
		       base + REG_DSI_28nm_PHY_PLL_SDM_CFG3);
		writel(kdiv, base + REG_DSI_28nm_PHY_PLL_SSC_CFG0);
		writel(incr & 0xff, base + REG_DSI_28nm_PHY_PLL_SSC_CFG1);
		writel((incr >> 8) & 0x3, base + REG_DSI_28nm_PHY_PLL_SSC_CFG2);
		writel(triang_steps, base + REG_DSI_28nm_PHY_PLL_SSC_CFG3);
		writel(0, base + REG_DSI_28nm_PHY_PLL_SDM_CFG4);
	} else {
		writel(sdm_cfg1, base + REG_DSI_28nm_PHY_PLL_SDM_CFG1);
		writel(DSI_28nm_PHY_PLL_SDM_CFG2_FREQ_SEED_7_0(sdm_cfg2),
		       base + REG_DSI_28nm_PHY_PLL_SDM_CFG2);
		writel(DSI_28nm_PHY_PLL_SDM_CFG3_FREQ_SEED_15_8(sdm_cfg3),
		       base + REG_DSI_28nm_PHY_PLL_SDM_CFG3);
		writel(0, base + REG_DSI_28nm_PHY_PLL_SDM_CFG4);
		writel(0, base + REG_DSI_28nm_PHY_PLL_SSC_CFG0);
		writel(0, base + REG_DSI_28nm_PHY_PLL_SSC_CFG1);
		writel(0, base + REG_DSI_28nm_PHY_PLL_SSC_CFG2);
		writel(0, base + REG_DSI_28nm_PHY_PLL_SSC_CFG3);
	}

	/* Add hardware recommended delay for correct PLL configuration */
	if (pll_28nm->phy->cfg->quirks & DSI_PHY_28NM_QUIRK_PHY_LP)
		udelay(1000);
	else
		udelay(1);

	writel(refclk_cfg, base + REG_DSI_28nm_PHY_PLL_REFCLK_CFG);
	writel(0x00, base + REG_DSI_28nm_PHY_PLL_PWRGEN_CFG);
	writel(0x71, base + REG_DSI_28nm_PHY_PLL_VCOLPF_CFG);
	writel(sdm_cfg0, base + REG_DSI_28nm_PHY_PLL_SDM_CFG0);
	writel(0x12, base + REG_DSI_28nm_PHY_PLL_CAL_CFG0);
	writel(0x30, base + REG_DSI_28nm_PHY_PLL_CAL_CFG6);
	writel(0x00, base + REG_DSI_28nm_PHY_PLL_CAL_CFG7);
	writel(0x60, base + REG_DSI_28nm_PHY_PLL_CAL_CFG8);
	writel(0x00, base + REG_DSI_28nm_PHY_PLL_CAL_CFG9);
	writel(cal_cfg10 & 0xff, base + REG_DSI_28nm_PHY_PLL_CAL_CFG10);
	writel(cal_cfg11 & 0xff, base + REG_DSI_28nm_PHY_PLL_CAL_CFG11);
	writel(0x20, base + REG_DSI_28nm_PHY_PLL_EFUSE_CFG);

	pll_28nm->cached_state.vco_rate = rate;

	return 0;
}

static int dsi_pll_28nm_clk_is_enabled(struct clk_hw *hw)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);

	return pll_28nm_poll_for_ready(pll_28nm, POLL_MAX_READS,
					POLL_TIMEOUT_US);
}

static unsigned long dsi_pll_28nm_clk_recalc_rate(struct clk_hw *hw,
		unsigned long parent_rate)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);
	void __iomem *base = pll_28nm->phy->pll_base;
	u32 sdm0, doubler, sdm_byp_div;
	u32 sdm_dc_off, sdm_freq_seed, sdm2, sdm3;
	u32 ref_clk = VCO_REF_CLK_RATE;
	unsigned long vco_rate;

	VERB("parent_rate=%lu", parent_rate);

	/* Check to see if the ref clk doubler is enabled */
	doubler = readl(base + REG_DSI_28nm_PHY_PLL_REFCLK_CFG) &
			DSI_28nm_PHY_PLL_REFCLK_CFG_DBLR;
	ref_clk += (doubler * VCO_REF_CLK_RATE);

	/* see if it is integer mode or sdm mode */
	sdm0 = readl(base + REG_DSI_28nm_PHY_PLL_SDM_CFG0);
	if (sdm0 & DSI_28nm_PHY_PLL_SDM_CFG0_BYP) {
		/* integer mode */
		sdm_byp_div = FIELD(
				readl(base + REG_DSI_28nm_PHY_PLL_SDM_CFG0),
				DSI_28nm_PHY_PLL_SDM_CFG0_BYP_DIV) + 1;
		vco_rate = ref_clk * sdm_byp_div;
	} else {
		/* sdm mode */
		sdm_dc_off = FIELD(
				readl(base + REG_DSI_28nm_PHY_PLL_SDM_CFG1),
				DSI_28nm_PHY_PLL_SDM_CFG1_DC_OFFSET);
		DBG("sdm_dc_off = %d", sdm_dc_off);
		sdm2 = FIELD(readl(base + REG_DSI_28nm_PHY_PLL_SDM_CFG2),
				DSI_28nm_PHY_PLL_SDM_CFG2_FREQ_SEED_7_0);
		sdm3 = FIELD(readl(base + REG_DSI_28nm_PHY_PLL_SDM_CFG3),
				DSI_28nm_PHY_PLL_SDM_CFG3_FREQ_SEED_15_8);
		sdm_freq_seed = (sdm3 << 8) | sdm2;
		DBG("sdm_freq_seed = %d", sdm_freq_seed);

		vco_rate = (ref_clk * (sdm_dc_off + 1)) +
			mult_frac(ref_clk, sdm_freq_seed, BIT(16));
		if (pll_28nm->phy->cfg == &dsi_phy_28nm_hpm_famb_cfgs) {
			u32 ssc_steps = readl(base + REG_DSI_28nm_PHY_PLL_SSC_CFG3) & 0xff;

			if (ssc_steps) {
				u32 ssc_inc = (readl(base + REG_DSI_28nm_PHY_PLL_SSC_CFG1) & 0xff) |
					      ((readl(base + REG_DSI_28nm_PHY_PLL_SSC_CFG2) & 0x3) << 8);

				vco_rate += mult_frac(ref_clk, ssc_inc * ssc_steps, BIT(16));
			}
		}
		DBG("vco rate = %lu", vco_rate);
	}

	DBG("returning vco rate = %lu", vco_rate);

	return vco_rate;
}

static int _dsi_pll_28nm_vco_prepare_hpm(struct dsi_pll_28nm *pll_28nm)
{
	struct device *dev = &pll_28nm->phy->pdev->dev;
	void __iomem *base = pll_28nm->phy->pll_base;
	u32 max_reads = 5, timeout_us = 100;
	bool locked;
	u32 val;
	int i;

	DBG("id=%d", pll_28nm->phy->id);

	pll_28nm_software_reset(pll_28nm);

	/*
	 * MSM8976 28nm HPM PLL calibration and lock-detect settings
	 * (matches downstream mdss-dsi-pll-28hpm.c dsi_pll_enable_seq).
	 */
	writel(0x0d, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
	writel(0x34, base + REG_DSI_28nm_PHY_PLL_CAL_CFG1);
	writel(0x10, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG0);
	writel(0x1a, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG1);
	wmb();

	/*
	 * PLL power up sequence.
	 * Add necessary delays recommended by hardware.
	 */
	val = DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRDN_B;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	udelay(1);

	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRGEN_PWRDN_B;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	udelay(200);

	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_LDO_PWRDN_B;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	udelay(500);

	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_ENABLE;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	udelay(600);

	for (i = 0; i < 2; i++) {
		/* DSI Uniphy lock detect setting */
		writel(0x0c, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
		udelay(100);
		writel(0x0d, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);

		/* poll for PLL ready status */
		locked = pll_28nm_poll_for_ready(pll_28nm, max_reads,
						 timeout_us);
		if (locked)
			break;

		pll_28nm_software_reset(pll_28nm);

		/*
		 * PLL power up sequence.
		 * Add necessary delays recommended by hardware.
		 */
		val = DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRDN_B;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(1);

		val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRGEN_PWRDN_B;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(200);

		val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_LDO_PWRDN_B;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(250);

		val &= ~DSI_28nm_PHY_PLL_GLB_CFG_PLL_LDO_PWRDN_B;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(200);

		val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_LDO_PWRDN_B;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(500);

		val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_ENABLE;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(600);
	}

	if (unlikely(!locked))
		DRM_DEV_ERROR(dev, "DSI PLL lock failed\n");
	else
		DBG("DSI PLL Lock success");

	return locked ? 0 : -EINVAL;
}

static int dsi_pll_28nm_vco_prepare_hpm(struct clk_hw *hw)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);
	void __iomem *base = pll_28nm->phy->pll_base;
	int i, ret;

	if (unlikely(pll_28nm->phy->pll_on && dsi_pll_28nm_clk_is_enabled(hw)))
		return 0;

	/*
	 * If PHY reset or GDSC power-collapse wiped PLL registers back to
	 * hardware defaults (e.g. SDM_CFG0 == 0x76 / 1056 MHz on MSM8976) and
	 * CCF skipped set_rate due to cached rate, reprogram VCO + dividers
	 * before attempting to lock.
	 */
	if (pll_28nm->cached_state.vco_rate >= VCO_MIN_RATE &&
	    abs_diff(dsi_pll_28nm_clk_recalc_rate(hw, VCO_REF_CLK_RATE),
		     pll_28nm->cached_state.vco_rate) > 10000) {
		pll_28nm->phy->pll_on = false;
		dsi_pll_28nm_clk_set_rate(hw, pll_28nm->cached_state.vco_rate,
					  VCO_REF_CLK_RATE);
		writel(pll_28nm->cached_state.postdiv3,
		       base + REG_DSI_28nm_PHY_PLL_POSTDIV3_CFG);
		writel(pll_28nm->cached_state.postdiv1,
		       base + REG_DSI_28nm_PHY_PLL_POSTDIV1_CFG);
		writel(pll_28nm->cached_state.byte_mux,
		       base + REG_DSI_28nm_PHY_PLL_VREG_CFG);
	}

	for (i = 0; i < 3; i++) {
		ret = _dsi_pll_28nm_vco_prepare_hpm(pll_28nm);
		if (!ret) {
			pll_28nm->phy->pll_on = true;
			return 0;
		}
	}

	return ret;
}

static int dsi_pll_28nm_vco_prepare_8226(struct clk_hw *hw)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);
	struct device *dev = &pll_28nm->phy->pdev->dev;
	void __iomem *base = pll_28nm->phy->pll_base;
	u32 max_reads = 5, timeout_us = 100;
	bool locked;
	u32 val;
	int i;

	DBG("id=%d", pll_28nm->phy->id);

	pll_28nm_software_reset(pll_28nm);

	/*
	 * MSM8976 28nm HPM PLL calibration and lock-detect settings
	 * (matches downstream mdss-dsi-pll-28hpm.c dsi_pll_enable_seq).
	 */
	writel(0x0d, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
	writel(0x34, base + REG_DSI_28nm_PHY_PLL_CAL_CFG1);
	writel(0x10, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG0);
	writel(0x1a, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG1);
	wmb();

	/*
	 * PLL power up sequence.
	 * Add necessary delays recommended by hardware.
	 */
	writel(0x34, base + REG_DSI_28nm_PHY_PLL_CAL_CFG1);

	val = DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRDN_B;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	udelay(200);

	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRGEN_PWRDN_B;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	udelay(200);

	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_LDO_PWRDN_B;
	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_ENABLE;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	udelay(600);

	for (i = 0; i < 7; i++) {
		/* DSI Uniphy lock detect setting */
		writel(0x0d, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
		writel(0x0c, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
		udelay(100);
		writel(0x0d, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);

		/* poll for PLL ready status */
		locked = pll_28nm_poll_for_ready(pll_28nm,
						max_reads, timeout_us);
		if (locked)
			break;

		pll_28nm_software_reset(pll_28nm);

		/*
		 * PLL power up sequence.
		 * Add necessary delays recommended by hardware.
		 */
		writel(0x00, base + REG_DSI_28nm_PHY_PLL_PWRGEN_CFG);
		udelay(50);

		val = DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRDN_B;
		val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRGEN_PWRDN_B;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(100);

		val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_LDO_PWRDN_B;
		val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_ENABLE;
		writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
		udelay(600);
	}

	if (unlikely(!locked))
		DRM_DEV_ERROR(dev, "DSI PLL lock failed\n");
	else
		DBG("DSI PLL Lock success");

	return locked ? 0 : -EINVAL;
}

static int dsi_pll_28nm_vco_prepare_lp(struct clk_hw *hw)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);
	struct device *dev = &pll_28nm->phy->pdev->dev;
	void __iomem *base = pll_28nm->phy->pll_base;
	bool locked;
	u32 max_reads = 10, timeout_us = 50;
	u32 val;

	DBG("id=%d", pll_28nm->phy->id);

	if (unlikely(pll_28nm->phy->pll_on))
		return 0;

	pll_28nm_software_reset(pll_28nm);

	/*
	 * MSM8976 28nm HPM PLL calibration and lock-detect settings
	 * (matches downstream mdss-dsi-pll-28hpm.c dsi_pll_enable_seq).
	 */
	writel(0x0d, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
	writel(0x34, base + REG_DSI_28nm_PHY_PLL_CAL_CFG1);
	writel(0x10, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG0);
	writel(0x1a, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG1);
	wmb();

	/*
	 * PLL power up sequence.
	 * Add necessary delays recommended by hardware.
	 */
	writel(0x34, base + REG_DSI_28nm_PHY_PLL_CAL_CFG1);
	ndelay(500);

	val = DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRDN_B;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	ndelay(500);

	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_PWRGEN_PWRDN_B;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	ndelay(500);

	val |= DSI_28nm_PHY_PLL_GLB_CFG_PLL_LDO_PWRDN_B |
		DSI_28nm_PHY_PLL_GLB_CFG_PLL_ENABLE;
	writel(val, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);
	ndelay(500);

	/* DSI PLL toggle lock detect setting */
	writel(0x04, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
	ndelay(500);
	writel(0x05, base + REG_DSI_28nm_PHY_PLL_LKDET_CFG2);
	udelay(512);

	locked = pll_28nm_poll_for_ready(pll_28nm, max_reads, timeout_us);

	if (unlikely(!locked)) {
		DRM_DEV_ERROR(dev, "DSI PLL lock failed\n");
		return -EINVAL;
	}

	DBG("DSI PLL lock success");
	pll_28nm->phy->pll_on = true;

	return 0;
}

static void dsi_pll_28nm_vco_unprepare(struct clk_hw *hw)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);
	void __iomem *base = pll_28nm->phy->pll_base;

	DBG("id=%d", pll_28nm->phy->id);

	if (unlikely(!pll_28nm->phy->pll_on))
		return;

	pll_28nm->cached_state.postdiv3 =
			readl(base + REG_DSI_28nm_PHY_PLL_POSTDIV3_CFG);
	pll_28nm->cached_state.postdiv1 =
			readl(base + REG_DSI_28nm_PHY_PLL_POSTDIV1_CFG);
	pll_28nm->cached_state.byte_mux =
			readl(base + REG_DSI_28nm_PHY_PLL_VREG_CFG);

	writel(0, base + REG_DSI_28nm_PHY_PLL_GLB_CFG);

	pll_28nm->phy->pll_on = false;
}

static int dsi_pll_28nm_clk_determine_rate(struct clk_hw *hw,
					   struct clk_rate_request *req)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(hw);

	req->rate = clamp_t(unsigned long, req->rate,
			    pll_28nm->phy->cfg->min_pll_rate,
			    pll_28nm->phy->cfg->max_pll_rate);

	return 0;
}

static const struct clk_ops clk_ops_dsi_pll_28nm_vco_hpm = {
	.determine_rate = dsi_pll_28nm_clk_determine_rate,
	.set_rate = dsi_pll_28nm_clk_set_rate,
	.recalc_rate = dsi_pll_28nm_clk_recalc_rate,
	.prepare = dsi_pll_28nm_vco_prepare_hpm,
	.unprepare = dsi_pll_28nm_vco_unprepare,
	.is_enabled = dsi_pll_28nm_clk_is_enabled,
};

static const struct clk_ops clk_ops_dsi_pll_28nm_vco_lp = {
	.determine_rate = dsi_pll_28nm_clk_determine_rate,
	.set_rate = dsi_pll_28nm_clk_set_rate,
	.recalc_rate = dsi_pll_28nm_clk_recalc_rate,
	.prepare = dsi_pll_28nm_vco_prepare_lp,
	.unprepare = dsi_pll_28nm_vco_unprepare,
	.is_enabled = dsi_pll_28nm_clk_is_enabled,
};

static const struct clk_ops clk_ops_dsi_pll_28nm_vco_8226 = {
	.determine_rate = dsi_pll_28nm_clk_determine_rate,
	.set_rate = dsi_pll_28nm_clk_set_rate,
	.recalc_rate = dsi_pll_28nm_clk_recalc_rate,
	.prepare = dsi_pll_28nm_vco_prepare_8226,
	.unprepare = dsi_pll_28nm_vco_unprepare,
	.is_enabled = dsi_pll_28nm_clk_is_enabled,
};

/*
 * PLL Callbacks
 */

static void dsi_28nm_pll_save_state(struct msm_dsi_phy *phy)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(phy->vco_hw);
	struct pll_28nm_cached_state *cached_state = &pll_28nm->cached_state;
	void __iomem *base = pll_28nm->phy->pll_base;

	if (!phy->pll_on || !dsi_pll_28nm_clk_is_enabled(phy->vco_hw))
		return;

	cached_state->postdiv3 =
			readl(base + REG_DSI_28nm_PHY_PLL_POSTDIV3_CFG);
	cached_state->postdiv1 =
			readl(base + REG_DSI_28nm_PHY_PLL_POSTDIV1_CFG);
	cached_state->byte_mux = readl(base + REG_DSI_28nm_PHY_PLL_VREG_CFG);
	cached_state->vco_rate = clk_hw_get_rate(phy->vco_hw);
}

static int dsi_28nm_pll_restore_state(struct msm_dsi_phy *phy)
{
	struct dsi_pll_28nm *pll_28nm = to_pll_28nm(phy->vco_hw);
	struct pll_28nm_cached_state *cached_state = &pll_28nm->cached_state;
	void __iomem *base = pll_28nm->phy->pll_base;
	int ret;

	if (cached_state->vco_rate < phy->cfg->min_pll_rate ||
	    cached_state->vco_rate > phy->cfg->max_pll_rate)
		return 0;

	phy->pll_on = false;
	ret = dsi_pll_28nm_clk_set_rate(phy->vco_hw,
					cached_state->vco_rate,
					VCO_REF_CLK_RATE);
	if (ret) {
		DRM_DEV_ERROR(&pll_28nm->phy->pdev->dev,
			"restore vco rate failed. ret=%d\n", ret);
		return ret;
	}

	writel(cached_state->postdiv3, base + REG_DSI_28nm_PHY_PLL_POSTDIV3_CFG);
	writel(cached_state->postdiv1, base + REG_DSI_28nm_PHY_PLL_POSTDIV1_CFG);
	writel(cached_state->byte_mux, base + REG_DSI_28nm_PHY_PLL_VREG_CFG);

	return 0;
}

static int pll_28nm_register(struct dsi_pll_28nm *pll_28nm, struct clk_hw **provided_clocks)
{
	char clk_name[32];
	struct clk_init_data vco_init = {
		.parent_data = &(const struct clk_parent_data) {
			.fw_name = "ref", .name = "xo",
		},
		.num_parents = 1,
		.name = clk_name,
		.flags = CLK_IGNORE_UNUSED | CLK_GET_RATE_NOCACHE,
	};
	struct device *dev = &pll_28nm->phy->pdev->dev;
	struct clk_hw *hw, *analog_postdiv, *indirect_path_div2, *byte_mux;
	int ret;

	DBG("%d", pll_28nm->phy->id);

	if (pll_28nm->phy->cfg->quirks & DSI_PHY_28NM_QUIRK_PHY_LP)
		vco_init.ops = &clk_ops_dsi_pll_28nm_vco_lp;
	else if (pll_28nm->phy->cfg->quirks & DSI_PHY_28NM_QUIRK_PHY_8226)
		vco_init.ops = &clk_ops_dsi_pll_28nm_vco_8226;
	else
		vco_init.ops = &clk_ops_dsi_pll_28nm_vco_hpm;

	snprintf(clk_name, sizeof(clk_name), "dsi%dvco_clk", pll_28nm->phy->id);
	pll_28nm->clk_hw.init = &vco_init;
	ret = devm_clk_hw_register(dev, &pll_28nm->clk_hw);
	if (ret)
		return ret;

	snprintf(clk_name, sizeof(clk_name), "dsi%danalog_postdiv_clk", pll_28nm->phy->id);
	analog_postdiv = devm_clk_hw_register_divider_parent_hw(dev, clk_name,
			&pll_28nm->clk_hw, CLK_SET_RATE_PARENT,
			pll_28nm->phy->pll_base +
				REG_DSI_28nm_PHY_PLL_POSTDIV1_CFG,
			0, 4, 0, NULL);
	if (IS_ERR(analog_postdiv))
		return PTR_ERR(analog_postdiv);

	snprintf(clk_name, sizeof(clk_name), "dsi%dindirect_path_div2_clk", pll_28nm->phy->id);
	indirect_path_div2 = devm_clk_hw_register_fixed_factor_parent_hw(dev,
			clk_name, analog_postdiv, CLK_SET_RATE_PARENT, 1, 2);
	if (IS_ERR(indirect_path_div2))
		return PTR_ERR(indirect_path_div2);

	snprintf(clk_name, sizeof(clk_name), "dsi%dpll", pll_28nm->phy->id);
	hw = devm_clk_hw_register_divider_parent_hw(dev, clk_name,
			&pll_28nm->clk_hw, CLK_GET_RATE_NOCACHE,
			pll_28nm->phy->pll_base +
				REG_DSI_28nm_PHY_PLL_POSTDIV3_CFG,
			0, 8, 0, NULL);
	if (IS_ERR(hw))
		return PTR_ERR(hw);
	provided_clocks[DSI_PIXEL_PLL_CLK] = hw;

	snprintf(clk_name, sizeof(clk_name), "dsi%dbyte_mux", pll_28nm->phy->id);
	byte_mux = devm_clk_hw_register_mux_parent_hws(dev, clk_name,
			((const struct clk_hw *[]){
				&pll_28nm->clk_hw,
				indirect_path_div2,
			}), 2, CLK_SET_RATE_PARENT, pll_28nm->phy->pll_base +
				REG_DSI_28nm_PHY_PLL_VREG_CFG, 1, 1, 0, NULL);
	if (IS_ERR(byte_mux))
		return PTR_ERR(byte_mux);

	snprintf(clk_name, sizeof(clk_name), "dsi%dpllbyte", pll_28nm->phy->id);
	hw = devm_clk_hw_register_fixed_factor_parent_hw(dev, clk_name,
			byte_mux, CLK_SET_RATE_PARENT, 1, 4);
	if (IS_ERR(hw))
		return PTR_ERR(hw);
	provided_clocks[DSI_BYTE_PLL_CLK] = hw;

	return 0;
}

static int dsi_pll_28nm_init(struct msm_dsi_phy *phy)
{
	struct platform_device *pdev = phy->pdev;
	struct dsi_pll_28nm *pll_28nm;
	int ret;

	if (!pdev)
		return -ENODEV;

	pll_28nm = devm_kzalloc(&pdev->dev, sizeof(*pll_28nm), GFP_KERNEL);
	if (!pll_28nm)
		return -ENOMEM;

	pll_28nm->phy = phy;
	pll_28nm->cached_state.postdiv3 = 2;

	ret = pll_28nm_register(pll_28nm, phy->provided_clocks->hws);
	if (ret) {
		DRM_DEV_ERROR(&pdev->dev, "failed to register PLL: %d\n", ret);
		return ret;
	}

	phy->vco_hw = &pll_28nm->clk_hw;

	return 0;
}

static void dsi_28nm_dphy_set_timing(struct msm_dsi_phy *phy,
		struct msm_dsi_dphy_timing *timing)
{
	void __iomem *base = phy->base;

	writel(DSI_28nm_PHY_TIMING_CTRL_0_CLK_ZERO(timing->clk_zero),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_0);
	writel(DSI_28nm_PHY_TIMING_CTRL_1_CLK_TRAIL(timing->clk_trail),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_1);
	writel(DSI_28nm_PHY_TIMING_CTRL_2_CLK_PREPARE(timing->clk_prepare),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_2);
	if (timing->clk_zero & BIT(8))
		writel(DSI_28nm_PHY_TIMING_CTRL_3_CLK_ZERO_8,
		       base + REG_DSI_28nm_PHY_TIMING_CTRL_3);
	writel(DSI_28nm_PHY_TIMING_CTRL_4_HS_EXIT(timing->hs_exit),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_4);
	writel(DSI_28nm_PHY_TIMING_CTRL_5_HS_ZERO(timing->hs_zero),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_5);
	writel(DSI_28nm_PHY_TIMING_CTRL_6_HS_PREPARE(timing->hs_prepare),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_6);
	writel(DSI_28nm_PHY_TIMING_CTRL_7_HS_TRAIL(timing->hs_trail),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_7);
	writel(DSI_28nm_PHY_TIMING_CTRL_8_HS_RQST(timing->hs_rqst),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_8);
	writel(DSI_28nm_PHY_TIMING_CTRL_9_TA_GO(timing->ta_go) |
	       DSI_28nm_PHY_TIMING_CTRL_9_TA_SURE(timing->ta_sure),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_9);
	writel(DSI_28nm_PHY_TIMING_CTRL_10_TA_GET(timing->ta_get),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_10);
	writel(DSI_28nm_PHY_TIMING_CTRL_11_TRIG3_CMD(0),
	       base + REG_DSI_28nm_PHY_TIMING_CTRL_11);
}

static void dsi_28nm_phy_regulator_enable_dcdc(struct msm_dsi_phy *phy)
{
	void __iomem *base = phy->reg_base;

	/*
	 * Match stock 3.10 msm_mdss_io_8974.c:180-205 for 28nm HPM Fam-B
	 * (MSM8976): configure CTRL_1..4 and LDO_CNTRL=0 before enabling
	 * DCDC via CTRL_0=0x7, and leave CTRL_5 untouched in DCDC mode.
	 */
	if (phy->cfg == &dsi_phy_28nm_hpm_famb_cfgs) {
		writel(0x0, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_0);
		writel(0x1, base + REG_DSI_28nm_PHY_REGULATOR_CAL_PWR_CFG);
		udelay(1000);
		writel(0x9, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_1);
		writel(0x3, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_2);
		writel(0x0, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_3);
		writel(0x20, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_4);
		writel(0x00, phy->base + REG_DSI_28nm_PHY_LDO_CNTRL);
		writel(0x7, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_0);
		return;
	}

	writel(0x0, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_0);
	writel(1, base + REG_DSI_28nm_PHY_REGULATOR_CAL_PWR_CFG);
	udelay(1000);
	writel(0x0, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_5);
	writel(0, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_3);
	writel(0x3, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_2);
	writel(0x9, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_1);
	writel(0x7, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_0);
	writel(0x20, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_4);
	writel(0x00, phy->base + REG_DSI_28nm_PHY_LDO_CNTRL);
}

static void dsi_28nm_phy_regulator_enable_ldo(struct msm_dsi_phy *phy)
{
	void __iomem *base = phy->reg_base;

	writel(0x0, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_0);
	writel(0, base + REG_DSI_28nm_PHY_REGULATOR_CAL_PWR_CFG);
	writel(0x7, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_5);
	writel(0, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_3);
	writel(0x1, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_2);
	writel(0x1, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_1);
	writel(0x20, base + REG_DSI_28nm_PHY_REGULATOR_CTRL_4);

	if (phy->cfg->quirks & DSI_PHY_28NM_QUIRK_PHY_LP)
		writel(0x05, phy->base + REG_DSI_28nm_PHY_LDO_CNTRL);
	else
		writel(0x0d, phy->base + REG_DSI_28nm_PHY_LDO_CNTRL);
}

static void dsi_28nm_phy_regulator_ctrl(struct msm_dsi_phy *phy, bool enable)
{
	if (!enable) {
		writel(0, phy->reg_base + REG_DSI_28nm_PHY_REGULATOR_CAL_PWR_CFG);
		return;
	}

	if (phy->regulator_ldo_mode)
		dsi_28nm_phy_regulator_enable_ldo(phy);
	else
		dsi_28nm_phy_regulator_enable_dcdc(phy);
}

static int dsi_28nm_phy_enable(struct msm_dsi_phy *phy,
				struct msm_dsi_phy_clk_request *clk_req)
{
	struct msm_dsi_dphy_timing *timing = &phy->timing;
	int i;
	void __iomem *base = phy->base;
	u32 val;

	DBG("");

	if (msm_dsi_dphy_timing_calc(timing, clk_req)) {
		DRM_DEV_ERROR(&phy->pdev->dev,
			      "%s: D-PHY timing calculation failed\n",
			      __func__);
		return -EINVAL;
	}

	if (phy->cfg == &dsi_phy_28nm_hpm_famb_cfgs &&
	    clk_req->bitclk_rate >= 800000000) {
		/*
		 * Exact verified stock 3.10 MSM8976 / ANA38401 896 Mbps D-PHY
		 * timing table: [fb 3c 2a 00 70 74 2e 40 33 03 04 00] + pre/post.
		 */
		timing->clk_zero = 0xfb;
		timing->clk_trail = 0x3c;
		timing->clk_prepare = 0x2a;
		timing->hs_exit = 0x70;
		timing->hs_zero = 0x74;
		timing->hs_prepare = 0x2e;
		timing->hs_trail = 0x40;
		timing->hs_rqst = 0x33;
		timing->ta_go = 0x03;
		timing->ta_sure = 0x00;
		timing->ta_get = 0x04;
		timing->shared_timings.clk_pre = 0x2e;
		timing->shared_timings.clk_post = 0x02;
		timing->shared_timings.clk_pre_inc_by_2 = 0;
	}

	/* Match stock 3.10 msm_mdss_io_8974.c:475-478 pre-regulator PHY init */
	if (phy->cfg == &dsi_phy_28nm_hpm_famb_cfgs)
		writel(0x5b, base + REG_DSI_28nm_PHY_CTRL_0);
	writel(0xff, base + REG_DSI_28nm_PHY_STRENGTH_0);
	wmb();

	/*
	 * PHY reset clears all PLL registers back to hardware defaults;
	 * reflect that in pll_on so vco_prepare() always re-locks the PLL.
	 */
	phy->pll_on = false;

	if (!(phy->id == DSI_1 && phy->usecase == MSM_DSI_PHY_SLAVE))
		dsi_28nm_phy_regulator_ctrl(phy, true);
	else if (!phy->regulator_ldo_mode)
		writel(0x00, base + REG_DSI_28nm_PHY_LDO_CNTRL);

	dsi_28nm_dphy_set_timing(phy, timing);

	writel(0x00, base + REG_DSI_28nm_PHY_CTRL_1);
	writel(0x5f, base + REG_DSI_28nm_PHY_CTRL_0);

	writel(0x6, base + REG_DSI_28nm_PHY_STRENGTH_1);

	if (phy->cfg == &dsi_phy_28nm_hpm_famb_cfgs) {
		/* Match MSM8976 28nm HPM Fam-B qcom,platform-lane-config */
		for (i = 0; i < 4; i++) {
			writel(0x01, base + REG_DSI_28nm_PHY_LN_CFG_0(i));
			writel(0xc0, base + REG_DSI_28nm_PHY_LN_CFG_1(i));
			writel(0x00, base + REG_DSI_28nm_PHY_LN_CFG_2(i));
			writel(0x00, base + REG_DSI_28nm_PHY_LN_CFG_3(i));
			writel(i * 5, base + REG_DSI_28nm_PHY_LN_CFG_4(i));
			writel(0x00, base + REG_DSI_28nm_PHY_LN_TEST_DATAPATH(i));
			writel(0x00, base + REG_DSI_28nm_PHY_LN_DEBUG_SEL(i));
			writel(0x01, base + REG_DSI_28nm_PHY_LN_TEST_STR_0(i));
			writel(0x97, base + REG_DSI_28nm_PHY_LN_TEST_STR_1(i));
		}

		writel(0x00, base + REG_DSI_28nm_PHY_LNCK_CFG_0);
		writel(0x40, base + REG_DSI_28nm_PHY_LNCK_CFG_1);
		writel(0x00, base + REG_DSI_28nm_PHY_LNCK_CFG_2);
		writel(0x00, base + REG_DSI_28nm_PHY_LNCK_CFG_3);
		writel(0x00, base + REG_DSI_28nm_PHY_LNCK_CFG_4);
		writel(0x00, base + REG_DSI_28nm_PHY_LNCK_TEST_DATAPATH);
		writel(0x00, base + REG_DSI_28nm_PHY_LNCK_DEBUG_SEL);
		writel(0x01, base + REG_DSI_28nm_PHY_LNCK_TEST_STR0);
		writel(0xbb, base + REG_DSI_28nm_PHY_LNCK_TEST_STR1);

		writel(0x0a, base + REG_DSI_28nm_PHY_CTRL_4);
	} else {
		for (i = 0; i < 4; i++) {
			writel(0, base + REG_DSI_28nm_PHY_LN_CFG_0(i));
			writel(0, base + REG_DSI_28nm_PHY_LN_CFG_1(i));
			writel(0, base + REG_DSI_28nm_PHY_LN_CFG_2(i));
			writel(0, base + REG_DSI_28nm_PHY_LN_CFG_3(i));
			writel(0, base + REG_DSI_28nm_PHY_LN_CFG_4(i));
			writel(0, base + REG_DSI_28nm_PHY_LN_TEST_DATAPATH(i));
			writel(0, base + REG_DSI_28nm_PHY_LN_DEBUG_SEL(i));
			writel(0x1, base + REG_DSI_28nm_PHY_LN_TEST_STR_0(i));
			writel(0x97, base + REG_DSI_28nm_PHY_LN_TEST_STR_1(i));
		}

		writel(0, base + REG_DSI_28nm_PHY_LNCK_CFG_4);
		writel(0xc0, base + REG_DSI_28nm_PHY_LNCK_CFG_1);
		writel(0x1, base + REG_DSI_28nm_PHY_LNCK_TEST_STR0);
		writel(0xbb, base + REG_DSI_28nm_PHY_LNCK_TEST_STR1);
	}

	writel(0x5f, base + REG_DSI_28nm_PHY_CTRL_0);

	val = readl(base + REG_DSI_28nm_PHY_GLBL_TEST_CTRL);
	if (phy->id == DSI_1 && phy->usecase == MSM_DSI_PHY_SLAVE)
		val &= ~DSI_28nm_PHY_GLBL_TEST_CTRL_BITCLK_HS_SEL;
	else
		val |= DSI_28nm_PHY_GLBL_TEST_CTRL_BITCLK_HS_SEL;
	writel(val, base + REG_DSI_28nm_PHY_GLBL_TEST_CTRL);

	return 0;
}

static void dsi_28nm_phy_disable(struct msm_dsi_phy *phy)
{
	writel(0, phy->base + REG_DSI_28nm_PHY_CTRL_0);
	dsi_28nm_phy_regulator_ctrl(phy, false);

	/*
	 * Wait for the registers writes to complete in order to
	 * ensure that the phy is completely disabled
	 */
	wmb();
}

static const struct regulator_bulk_data dsi_phy_28nm_regulators[] = {
	{ .supply = "vddio", .init_load_uA = 100000 },
};

const struct msm_dsi_phy_cfg dsi_phy_28nm_hpm_cfgs = {
	.has_phy_regulator = true,
	.regulator_data = dsi_phy_28nm_regulators,
	.num_regulators = ARRAY_SIZE(dsi_phy_28nm_regulators),
	.ops = {
		.enable = dsi_28nm_phy_enable,
		.disable = dsi_28nm_phy_disable,
		.pll_init = dsi_pll_28nm_init,
		.save_pll_state = dsi_28nm_pll_save_state,
		.restore_pll_state = dsi_28nm_pll_restore_state,
	},
	.min_pll_rate = VCO_MIN_RATE,
	.max_pll_rate = VCO_MAX_RATE,
	.io_start = { 0xfd922b00, 0xfd923100 },
	.num_dsi_phy = 2,
};

const struct msm_dsi_phy_cfg dsi_phy_28nm_hpm_famb_cfgs = {
	.has_phy_regulator = true,
	.regulator_data = dsi_phy_28nm_regulators,
	.num_regulators = ARRAY_SIZE(dsi_phy_28nm_regulators),
	.ops = {
		.enable = dsi_28nm_phy_enable,
		.disable = dsi_28nm_phy_disable,
		.pll_init = dsi_pll_28nm_init,
		.save_pll_state = dsi_28nm_pll_save_state,
		.restore_pll_state = dsi_28nm_pll_restore_state,
	},
	.min_pll_rate = VCO_MIN_RATE,
	.max_pll_rate = VCO_MAX_RATE,
	.io_start = { 0x1a94400, 0x1a96400 },
	.num_dsi_phy = 2,
};

const struct msm_dsi_phy_cfg dsi_phy_28nm_lp_cfgs = {
	.has_phy_regulator = true,
	.regulator_data = dsi_phy_28nm_regulators,
	.num_regulators = ARRAY_SIZE(dsi_phy_28nm_regulators),
	.ops = {
		.enable = dsi_28nm_phy_enable,
		.disable = dsi_28nm_phy_disable,
		.pll_init = dsi_pll_28nm_init,
		.save_pll_state = dsi_28nm_pll_save_state,
		.restore_pll_state = dsi_28nm_pll_restore_state,
	},
	.min_pll_rate = VCO_MIN_RATE,
	.max_pll_rate = VCO_MAX_RATE,
	.io_start = { 0x1a98500 },
	.num_dsi_phy = 1,
	.quirks = DSI_PHY_28NM_QUIRK_PHY_LP,
};

const struct msm_dsi_phy_cfg dsi_phy_28nm_8226_cfgs = {
	.has_phy_regulator = true,
	.regulator_data = dsi_phy_28nm_regulators,
	.num_regulators = ARRAY_SIZE(dsi_phy_28nm_regulators),
	.ops = {
		.enable = dsi_28nm_phy_enable,
		.disable = dsi_28nm_phy_disable,
		.pll_init = dsi_pll_28nm_init,
		.save_pll_state = dsi_28nm_pll_save_state,
		.restore_pll_state = dsi_28nm_pll_restore_state,
	},
	.min_pll_rate = VCO_MIN_RATE,
	.max_pll_rate = VCO_MAX_RATE,
	.io_start = { 0xfd922b00 },
	.num_dsi_phy = 1,
	.quirks = DSI_PHY_28NM_QUIRK_PHY_8226,
};

const struct msm_dsi_phy_cfg dsi_phy_28nm_8937_cfgs = {
	.has_phy_regulator = true,
	.regulator_data = dsi_phy_28nm_regulators,
	.num_regulators = ARRAY_SIZE(dsi_phy_28nm_regulators),
	.ops = {
		.enable = dsi_28nm_phy_enable,
		.disable = dsi_28nm_phy_disable,
		.pll_init = dsi_pll_28nm_init,
		.save_pll_state = dsi_28nm_pll_save_state,
		.restore_pll_state = dsi_28nm_pll_restore_state,
	},
	.min_pll_rate = VCO_MIN_RATE,
	.max_pll_rate = VCO_MAX_RATE,
	.io_start = { 0x1a94400, 0x1a96400 },
	.num_dsi_phy = 2,
	.quirks = DSI_PHY_28NM_QUIRK_PHY_LP,
};
