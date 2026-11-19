/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compatibility header: msm-5.10 KGSL still includes <linux/ion.h> but does
 * not call ION. Buffers are imported as plain dma-bufs (dma-heaps).
 */
#ifndef __KGSL_COMPAT_ION_H
#define __KGSL_COMPAT_ION_H

#include <linux/dma-buf.h>

#endif /* __KGSL_COMPAT_ION_H */
