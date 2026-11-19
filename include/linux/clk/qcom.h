/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility header for the downstream msm-5.10 KGSL driver.
 *
 * The downstream clock framework lets KGSL set the memory/periph retention
 * bits of a branch clock (CBCR[14:12]) at run time. Mainline gcc-msm8976 has
 * no such interface, so these are no-ops: the retention bits stay at their
 * reset/boot-loader values. If the GPU loses state across power collapse,
 * set CBCR_FORCE_MEM_CORE_ON / CBCR_FORCE_MEM_PERIPH_ON statically in
 * gcc_msm8976_probe() with qcom_branch_set_force_mem_core()/_periph_on()
 * (see drivers/clk/qcom/clk-branch.h) for the oxili gfx3d branch clocks.
 */
#ifndef __LINUX_CLK_QCOM_H_
#define __LINUX_CLK_QCOM_H_

#include <linux/clk.h>
#include <linux/errno.h>
#include <linux/regulator/consumer.h>

enum branch_mem_flags {
	CLKFLAG_RETAIN_PERIPH,
	CLKFLAG_NORETAIN_PERIPH,
	CLKFLAG_RETAIN_MEM,
	CLKFLAG_NORETAIN_MEM,
	CLKFLAG_PERIPH_OFF_SET,
	CLKFLAG_PERIPH_OFF_CLEAR,
};

static inline int qcom_clk_get_voltage(struct clk *clk, unsigned long rate)
{
	return -EOPNOTSUPP;
}

static inline int qcom_clk_set_flags(struct clk *clk, unsigned long flags)
{
	return 0;
}

static inline void qcom_clk_dump(struct clk *clk, struct regulator *regulator,
				 bool calltrace)
{
}

static inline void qcom_clk_bulk_dump(int num_clks, struct clk_bulk_data *clks,
				      struct regulator *regulator, bool calltrace)
{
}

#endif /* __LINUX_CLK_QCOM_H_ */
