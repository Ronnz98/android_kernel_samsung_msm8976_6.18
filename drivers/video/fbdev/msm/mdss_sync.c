// SPDX-License-Identifier: GPL-2.0-only
/*
 * MDSS dma_fence / sync_file timeline implementation for Linux 6.18
 */

#include <linux/file.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "mdss_sync.h"

struct mdss_timeline {
	struct kref kref;
	char name[64];
	u64 context;
	u32 value;
	u32 next_value;
	spinlock_t lock;
	struct list_head pt_list;
};

struct mdss_sync_pt {
	struct dma_fence base;
	struct mdss_timeline *tl;
	struct list_head link;
};

static void mdss_timeline_free(struct kref *kref)
{
	struct mdss_timeline *tl = container_of(kref, struct mdss_timeline, kref);

	kfree(tl);
}

static const char *mdss_pt_get_driver_name(struct dma_fence *fence)
{
	return "mdss_fb";
}

static const char *mdss_pt_get_timeline_name(struct dma_fence *fence)
{
	struct mdss_sync_pt *pt = container_of(fence, struct mdss_sync_pt, base);

	return pt->tl->name;
}

static bool mdss_pt_signaled(struct dma_fence *fence)
{
	struct mdss_sync_pt *pt = container_of(fence, struct mdss_sync_pt, base);

	return (s32)(pt->tl->value - fence->seqno) >= 0;
}

static bool mdss_pt_enable_signaling(struct dma_fence *fence)
{
	return !mdss_pt_signaled(fence);
}

static void mdss_pt_release(struct dma_fence *fence)
{
	struct mdss_sync_pt *pt = container_of(fence, struct mdss_sync_pt, base);
	struct mdss_timeline *tl = pt->tl;
	unsigned long flags;

	spin_lock_irqsave(&tl->lock, flags);
	if (!list_empty(&pt->link))
		list_del_init(&pt->link);
	spin_unlock_irqrestore(&tl->lock, flags);

	kref_put(&tl->kref, mdss_timeline_free);
	kfree(pt);
}

static const struct dma_fence_ops mdss_pt_ops = {
	.get_driver_name = mdss_pt_get_driver_name,
	.get_timeline_name = mdss_pt_get_timeline_name,
	.enable_signaling = mdss_pt_enable_signaling,
	.signaled = mdss_pt_signaled,
	.release = mdss_pt_release,
};

struct mdss_timeline *mdss_create_timeline(const char *name)
{
	struct mdss_timeline *tl;

	tl = kzalloc(sizeof(*tl), GFP_KERNEL);
	if (!tl)
		return NULL;

	kref_init(&tl->kref);
	strscpy(tl->name, name ? name : "mdss", sizeof(tl->name));
	tl->context = dma_fence_context_alloc(1);
	spin_lock_init(&tl->lock);
	INIT_LIST_HEAD(&tl->pt_list);

	return tl;
}

void mdss_destroy_timeline(struct mdss_timeline *tl)
{
	if (!tl)
		return;

	mdss_resync_timeline(tl);
	kref_put(&tl->kref, mdss_timeline_free);
}

static void mdss_timeline_signal_locked(struct mdss_timeline *tl)
{
	struct mdss_sync_pt *pt, *next;

	list_for_each_entry_safe(pt, next, &tl->pt_list, link) {
		if ((s32)(tl->value - pt->base.seqno) >= 0) {
			list_del_init(&pt->link);
			dma_fence_signal_locked(&pt->base);
		}
	}
}

void mdss_inc_timeline(struct mdss_timeline *tl, int increment)
{
	unsigned long flags;

	if (!tl || increment <= 0)
		return;

	spin_lock_irqsave(&tl->lock, flags);
	tl->value += (u32)increment;
	mdss_timeline_signal_locked(tl);
	spin_unlock_irqrestore(&tl->lock, flags);
}

u32 mdss_get_timeline_val(struct mdss_timeline *tl)
{
	unsigned long flags;
	u32 val;

	if (!tl)
		return 0;

	spin_lock_irqsave(&tl->lock, flags);
	val = tl->value;
	spin_unlock_irqrestore(&tl->lock, flags);

	return val;
}

int mdss_resync_timeline(struct mdss_timeline *tl)
{
	unsigned long flags;
	u32 delta = 0;

	if (!tl)
		return 0;

	spin_lock_irqsave(&tl->lock, flags);
	if ((s32)(tl->next_value - tl->value) > 0) {
		delta = tl->next_value - tl->value;
		tl->value = tl->next_value;
	}
	mdss_timeline_signal_locked(tl);
	spin_unlock_irqrestore(&tl->lock, flags);

	return (int)delta;
}

struct sync_file *mdss_get_sync_fence(struct mdss_timeline *tl,
				      const char *name, u32 val)
{
	struct mdss_sync_pt *pt;
	struct sync_file *sf;
	unsigned long flags;

	if (!tl)
		return NULL;

	pt = kzalloc(sizeof(*pt), GFP_KERNEL);
	if (!pt)
		return NULL;

	kref_get(&tl->kref);
	pt->tl = tl;
	INIT_LIST_HEAD(&pt->link);
	dma_fence_init(&pt->base, &mdss_pt_ops, &tl->lock, tl->context, val);

	spin_lock_irqsave(&tl->lock, flags);
	if ((s32)(val - tl->next_value) > 0)
		tl->next_value = val;
	if ((s32)(tl->value - val) >= 0)
		dma_fence_signal_locked(&pt->base);
	else
		list_add_tail(&pt->link, &tl->pt_list);
	spin_unlock_irqrestore(&tl->lock, flags);

	sf = sync_file_create(&pt->base);
	dma_fence_put(&pt->base);
	if (!sf)
		return NULL;

	if (name)
		strscpy(sf->user_name, name, sizeof(sf->user_name));

	return sf;
}

struct dma_fence *mdss_get_fd_sync_fence(int fd)
{
	return sync_file_get_fence(fd);
}

int mdss_wait_sync_fence(struct dma_fence *fence, long timeout_ms)
{
	signed long ret;
	signed long timeout;

	if (!fence)
		return 0;

	if (timeout_ms < 0)
		timeout = MAX_SCHEDULE_TIMEOUT;
	else
		timeout = msecs_to_jiffies(timeout_ms);

	ret = dma_fence_wait_timeout(fence, false, timeout);
	if (ret == 0)
		return -ETIME;
	if (ret < 0)
		return (int)ret;
	return 0;
}

void mdss_put_sync_fence(struct dma_fence *fence)
{
	dma_fence_put(fence);
}

void mdss_install_sync_fence(struct sync_file *sf, int fd)
{
	if (sf && fd >= 0)
		fd_install(fd, sf->file);
}

void mdss_put_sync_file(struct sync_file *sf)
{
	if (sf)
		fput(sf->file);
}
