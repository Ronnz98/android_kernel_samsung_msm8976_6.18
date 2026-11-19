/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility wrapper for the downstream msm-5.10 KGSL driver.
 *
 * msm-5.10 includes <linux/qcom_scm.h>; in 6.18 the header lives at
 * <linux/firmware/qcom/qcom_scm.h> and lacks the downstream-only calls
 * below. Everything not provided by mainline is a stub. None of these
 * calls are needed for an Adreno 5xx (A510) target: the SMMU aperture
 * calls are A6xx/Gen7 only and the TZ DCVS calls belong to the
 * msm-adreno-tz governor, which should not be built on this device
 * (use CONFIG_QCOM_ADRENO_DEFAULT_GOVERNOR="simple_ondemand").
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

/* TZ DCVS (governor_msm_adreno_tz.c) - not available */
static inline bool qcom_scm_dcvs_core_available(void) { return false; }
static inline bool qcom_scm_dcvs_ca_available(void) { return false; }
static inline int qcom_scm_io_reset(void) { return -EOPNOTSUPP; }
static inline int qcom_scm_dcvs_reset(void) { return -EOPNOTSUPP; }
static inline int qcom_scm_dcvs_init_v2(phys_addr_t addr, size_t size, int *version)
{
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_init_ca_v2(phys_addr_t addr, size_t size)
{
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_update(int level, s64 total_time, s64 busy_time)
{
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_update_v2(int level, s64 total_time, s64 busy_time)
{
	return -EOPNOTSUPP;
}
static inline int qcom_scm_dcvs_update_ca_v2(int level, s64 total_time,
					     s64 busy_time, int context_count)
{
	return -EOPNOTSUPP;
}

#endif /* __KGSL_COMPAT_QCOM_SCM_H */
