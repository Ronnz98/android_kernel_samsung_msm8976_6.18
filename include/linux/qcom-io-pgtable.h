/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __KGSL_COMPAT_QCOM_IO_PGTABLE_H
#define __KGSL_COMPAT_QCOM_IO_PGTABLE_H

#include <linux/io-pgtable.h>
#include <linux/types.h>

struct qcom_io_pgtable_info {
	struct io_pgtable_cfg	cfg;
	dma_addr_t		iova_base;
	dma_addr_t		iova_end;
};

#define QCOM_ARM_64_LPAE_S1	ARM_64_LPAE_S1

static inline struct io_pgtable_ops *
qcom_alloc_io_pgtable_ops(enum io_pgtable_fmt fmt,
			  struct qcom_io_pgtable_info *pgtbl_info, void *cookie)
{
	return NULL;
}

static inline void qcom_free_io_pgtable_ops(struct io_pgtable_ops *ops)
{
}

#endif
