/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal compatibility header for the downstream msm-5.10 KGSL driver.
 *
 * KGSL only calls these two helpers (kgsl.c: verify_secure_access()) to
 * check whether an imported dma-buf is owned by a secure VM. Returning
 * -EOPNOTSUPP makes KGSL log "Skipped access check" and accept the buffer,
 * which is the right behaviour for plain (non-secure) dma-heap buffers.
 */
#ifndef __KGSL_COMPAT_MEM_BUF_H
#define __KGSL_COMPAT_MEM_BUF_H

#include <linux/dma-buf.h>
#include <linux/errno.h>
#include <linux/types.h>

static inline bool mem_buf_dma_buf_exclusive_owner(struct dma_buf *dmabuf)
{
	return false;
}

static inline int mem_buf_dma_buf_copy_vmperm(struct dma_buf *dmabuf, int **vmids,
					      int **perms, int *size)
{
	return -EOPNOTSUPP;
}

#endif /* __KGSL_COMPAT_MEM_BUF_H */
