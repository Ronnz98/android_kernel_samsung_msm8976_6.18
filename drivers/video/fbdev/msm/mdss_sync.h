/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * MDSS dma_fence / sync_file timeline helpers for Linux 6.18
 * Replaces legacy Android 3.10 sw_sync_timeline / sync_fence APIs.
 */

#ifndef MDSS_SYNC_H
#define MDSS_SYNC_H

#include <linux/dma-fence.h>
#include <linux/sync_file.h>
#include <linux/types.h>

struct mdss_timeline;

struct mdss_timeline *mdss_create_timeline(const char *name);
void mdss_destroy_timeline(struct mdss_timeline *tl);
void mdss_inc_timeline(struct mdss_timeline *tl, int increment);
u32 mdss_get_timeline_val(struct mdss_timeline *tl);
int mdss_resync_timeline(struct mdss_timeline *tl);

struct sync_file *mdss_get_sync_fence(struct mdss_timeline *tl,
				      const char *name, u32 val);
struct dma_fence *mdss_get_fd_sync_fence(int fd);
int mdss_wait_sync_fence(struct dma_fence *fence, long timeout_ms);
void mdss_put_sync_fence(struct dma_fence *fence);
void mdss_install_sync_fence(struct sync_file *sf, int fd);
void mdss_put_sync_file(struct sync_file *sf);

#endif /* MDSS_SYNC_H */
