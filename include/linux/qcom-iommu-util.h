/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __KGSL_COMPAT_QCOM_IOMMU_UTIL_H
#define __KGSL_COMPAT_QCOM_IOMMU_UTIL_H

#include <linux/errno.h>
#include <linux/iommu.h>

static inline int qcom_iommu_get_asid_nr(struct iommu_domain *domain)
{
	return -EOPNOTSUPP;
}

#endif
