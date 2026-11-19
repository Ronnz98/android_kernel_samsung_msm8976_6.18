/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility header: msm-5.10 KGSL includes <linux/qcom_dma_heap.h> but
 * uses only generic dma-buf APIs. Qualcomm secure/uncached heaps do not
 * exist here; use the generic "system" dma-heap.
 */
#ifndef __KGSL_COMPAT_QCOM_DMA_HEAP_H
#define __KGSL_COMPAT_QCOM_DMA_HEAP_H

#include <linux/dma-buf.h>

#endif /* __KGSL_COMPAT_QCOM_DMA_HEAP_H */
