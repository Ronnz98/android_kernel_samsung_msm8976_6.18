/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility wrapper for the downstream msm-5.10 KGSL driver.
 *
 * msm-5.10 includes <linux/qcom_scm.h>; in 6.18 the header lives at
 * <linux/firmware/qcom/qcom_scm.h>. The SMMU aperture stubs below are
 * A6xx/Gen7 only and not needed on Adreno 510; TZ DCVS calls are now
 * provided by <linux/firmware/qcom/qcom_scm.h>.
 */
#ifndef __KGSL_COMPAT_QCOM_SCM_H
#define __KGSL_COMPAT_QCOM_SCM_H

#include <linux/errno.h>
#include <linux/types.h>
#include <linux/firmware/qcom/qcom_scm.h>

static inline int qcom_scm_pas_shutdown_retry(u32 peripheral)
{
	return qcom_scm_pas_shutdown(peripheral);
}

static inline bool qcom_scm_kgsl_set_smmu_aperture_available(void)
{
	return false;
}

static inline int qcom_scm_kgsl_set_smmu_aperture(unsigned int num_context_bank)
{
	return -EOPNOTSUPP;
}

static inline int qcom_scm_kgsl_set_smmu_lpac_aperture(unsigned int num_context_bank)
{
	return -EOPNOTSUPP;
}

#endif /* __KGSL_COMPAT_QCOM_SCM_H */
