// SPDX-License-Identifier: GPL-2.0-only
/*
 * Legacy /dev/ion ABI on top of DMA-BUF heaps.
 *
 * Prebuilt msm8976/msm8996 vendor blobs (libgsl, eglSubDriverAndroid,
 * libQSEEComAPI, libadsprpc, libacdbloader, libmmcamera*, libmmjpeg*,
 * the OMX components, ...) were built against the msm-3.10 staging ION
 * uapi and talk to /dev/ion directly.  ION is gone from modern kernels,
 * so this driver re-implements the userspace side of that ABI and backs
 * every buffer with a dma-buf from the in-kernel dma-heaps:
 *
 *   cached system-type heaps     -> "system"
 *   uncached system-type heaps   -> "system-uncached" (falls back to "system")
 *   contiguous/carveout heaps    -> the default CMA heap
 *   secure (content protection)  -> -ENODEV, there is no secure heap
 *
 * Handles are per-open-file ids exactly like ION: ALLOC/IMPORT return a
 * handle, SHARE/MAP turn a handle into a dma-buf fd, FREE drops a
 * reference.  IMPORT of a buffer the client already holds returns the
 * same handle with its count raised, as ion_import_dma_buf() did.
 *
 * The MSM cache ioctls (ION_IOC_{CLEAN,INV,CLEAN_INV}_CACHES, either
 * direct or wrapped in ION_IOC_CUSTOM) map onto dma_buf_{begin,end}_cpu_access,
 * the same thing DMA_BUF_IOCTL_SYNC does.
 *
 * ION_IOC_HEAP_QUERY/ION_IOC_ABI_VERSION are deliberately not implemented,
 * so libion-style probing sees a legacy (pre-4.12) ION device.
 *
 * 32-bit callers go through compat_ioctl; only ALLOC and CUSTOM differ in
 * layout between the two ABIs.
 */

#define pr_fmt(fmt) "ion_compat: " fmt

#include <linux/bits.h>
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-direction.h>
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

/*
 * Legacy uapi, from msm-3.10 drivers/staging/android/uapi/{ion,msm_ion}.h.
 * Prefixed so it can never clash with a kernel header.
 */
struct ion_compat_allocation_data {
	size_t len;
	size_t align;
	unsigned int heap_id_mask;
	unsigned int flags;
	int handle;
};

struct ion_compat_fd_data {
	int handle;
	int fd;
};

struct ion_compat_handle_data {
	int handle;
};

struct ion_compat_custom_data {
	unsigned int cmd;
	unsigned long arg;
};

/*
 * struct ion_flush_data is { int handle; int fd; void *vaddr;
 * unsigned int offset; unsigned int length; }.  Only handle and fd are
 * used here (whole-buffer maintenance), and they sit at the same offsets
 * in the 32-bit and 64-bit layouts.
 */
struct ion_compat_flush_hdr {
	int handle;
	int fd;
};

#define ICOMPAT_IOC_MAGIC		'I'
#define ICOMPAT_IOC_ALLOC		_IOWR(ICOMPAT_IOC_MAGIC, 0, struct ion_compat_allocation_data)
#define ICOMPAT_IOC_FREE		_IOWR(ICOMPAT_IOC_MAGIC, 1, struct ion_compat_handle_data)
#define ICOMPAT_IOC_MAP			_IOWR(ICOMPAT_IOC_MAGIC, 2, struct ion_compat_fd_data)
#define ICOMPAT_IOC_SHARE		_IOWR(ICOMPAT_IOC_MAGIC, 4, struct ion_compat_fd_data)
#define ICOMPAT_IOC_IMPORT		_IOWR(ICOMPAT_IOC_MAGIC, 5, struct ion_compat_fd_data)
#define ICOMPAT_IOC_CUSTOM		_IOWR(ICOMPAT_IOC_MAGIC, 6, struct ion_compat_custom_data)
#define ICOMPAT_IOC_SYNC		_IOWR(ICOMPAT_IOC_MAGIC, 7, struct ion_compat_fd_data)

#define ICOMPAT_MSM_MAGIC		'M'
#define ICOMPAT_MSM_CLEAN_CACHES	0
#define ICOMPAT_MSM_INV_CACHES		1
#define ICOMPAT_MSM_CLEAN_INV_CACHES	2
#define ICOMPAT_MSM_PREFETCH		3
#define ICOMPAT_MSM_DRAIN		4

#define ICOMPAT_FLAG_CACHED		BIT(0)
#define ICOMPAT_FLAG_FORCE_CONTIGUOUS	BIT(30)
#define ICOMPAT_FLAG_SECURE		BIT(31)

/*
 * Heap ids that must be physically contiguous: the generic
 * SYSTEM_CONTIG/CARVEOUT/DMA types (callers using type masks as ids),
 * ION_SYSTEM_CONTIG_HEAP_ID (21), ADSP (22), PIL1 (23), PIL2 (26),
 * QSECOM (27), AUDIO (28) and MM_FIRMWARE (29).
 */
#define ICOMPAT_CONTIG_HEAP_IDS	(BIT(1) | BIT(2) | BIT(4) | BIT(21) | \
				 BIT(22) | BIT(23) | BIT(26) | BIT(27) | \
				 BIT(28) | BIT(29))
/* ION_SECURE_HEAP_ID (9), ION_SECURE_DISPLAY_HEAP_ID (10) */
#define ICOMPAT_SECURE_HEAP_IDS	(BIT(9) | BIT(10))

#ifdef CONFIG_COMPAT
struct ion_compat_allocation_data32 {
	compat_size_t len;
	compat_size_t align;
	compat_uint_t heap_id_mask;
	compat_uint_t flags;
	compat_int_t handle;
};

struct ion_compat_custom_data32 {
	compat_uint_t cmd;
	compat_ulong_t arg;
};

#define ICOMPAT_IOC_ALLOC32	_IOWR(ICOMPAT_IOC_MAGIC, 0, struct ion_compat_allocation_data32)
#define ICOMPAT_IOC_CUSTOM32	_IOWR(ICOMPAT_IOC_MAGIC, 6, struct ion_compat_custom_data32)
#endif

enum ic_heap {
	IC_HEAP_SYSTEM,
	IC_HEAP_SYSTEM_UNCACHED,
	IC_HEAP_CMA,
	IC_NR_HEAPS,
};

/* dma-heap names to try for each class, in order */
static const char * const ic_heap_names[IC_NR_HEAPS][3] = {
	[IC_HEAP_SYSTEM]		= { "system" },
	[IC_HEAP_SYSTEM_UNCACHED]	= { "system-uncached" },
	[IC_HEAP_CMA]			= { "default_cma_region", "linux,cma", "reserved" },
};

static struct dma_heap *ic_heaps[IC_NR_HEAPS];
static DEFINE_MUTEX(ic_heap_lock);

struct ic_client {
	struct mutex lock;	/* protects idr and handle refcounts */
	struct idr idr;
};

struct ic_handle {
	struct dma_buf *dmabuf;
	unsigned int refcount;	/* user references, protected by client lock */
};

/* Heaps can be modules, so look them up lazily and keep the reference. */
static struct dma_heap *ic_get_heap(enum ic_heap which)
{
	struct dma_heap *heap = READ_ONCE(ic_heaps[which]);
	int i;

	if (heap)
		return heap;

	mutex_lock(&ic_heap_lock);
	heap = ic_heaps[which];
	for (i = 0; !heap && i < ARRAY_SIZE(ic_heap_names[which]); i++) {
		if (!ic_heap_names[which][i])
			break;
		heap = dma_heap_find(ic_heap_names[which][i]);
	}
	if (heap)
		WRITE_ONCE(ic_heaps[which], heap);
	mutex_unlock(&ic_heap_lock);

	return heap;
}

static enum ic_heap ic_classify(unsigned int id, unsigned int flags)
{
	if ((BIT(id) & ICOMPAT_CONTIG_HEAP_IDS) ||
	    (flags & ICOMPAT_FLAG_FORCE_CONTIGUOUS))
		return IC_HEAP_CMA;
	if (flags & ICOMPAT_FLAG_CACHED)
		return IC_HEAP_SYSTEM;
	return IC_HEAP_SYSTEM_UNCACHED;
}

static struct dma_buf *ic_alloc_dmabuf(size_t len, unsigned int heap_id_mask,
				       unsigned int flags)
{
	struct dma_buf *dmabuf = ERR_PTR(-ENODEV);
	unsigned long tried = 0;
	int id;

	if (!len)
		return ERR_PTR(-EINVAL);

	/* No content-protection support: fail like a missing secure heap. */
	if (flags & ICOMPAT_FLAG_SECURE)
		return ERR_PTR(-ENODEV);

	/* ION tried the heaps in the mask from the highest id down. */
	for (id = 31; id >= 0; id--) {
		enum ic_heap which;
		struct dma_heap *heap;

		if (!(heap_id_mask & BIT(id)) || (BIT(id) & ICOMPAT_SECURE_HEAP_IDS))
			continue;

		which = ic_classify(id, flags);
		if (tried & BIT(which))
			continue;
		tried |= BIT(which);

		heap = ic_get_heap(which);
		if (!heap && which == IC_HEAP_SYSTEM_UNCACHED)
			heap = ic_get_heap(IC_HEAP_SYSTEM);
		if (!heap) {
			pr_warn_ratelimited("no dma-heap for heap id %d (%s)\n",
					    id, ic_heap_names[which][0]);
			dmabuf = ERR_PTR(-ENODEV);
			continue;
		}

		dmabuf = dma_heap_buffer_alloc(heap, len, O_RDWR | O_CLOEXEC, 0);
		if (!IS_ERR(dmabuf))
			return dmabuf;
	}

	return dmabuf;
}

/* Install a new handle holding the caller's dma-buf reference. */
static int ic_handle_create(struct ic_client *c, struct dma_buf *dmabuf)
{
	struct ic_handle *h;
	int id;

	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->dmabuf = dmabuf;
	h->refcount = 1;

	mutex_lock(&c->lock);
	id = idr_alloc(&c->idr, h, 1, 0, GFP_KERNEL);
	mutex_unlock(&c->lock);

	if (id < 0)
		kfree(h);
	return id;
}

static int ic_do_alloc(struct ic_client *c, size_t len,
		       unsigned int heap_id_mask, unsigned int flags)
{
	struct dma_buf *dmabuf;
	int id;

	dmabuf = ic_alloc_dmabuf(len, heap_id_mask, flags);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	id = ic_handle_create(c, dmabuf);
	if (id < 0)
		dma_buf_put(dmabuf);
	return id;
}

static int ic_do_free(struct ic_client *c, int id)
{
	struct ic_handle *h;
	struct dma_buf *dmabuf = NULL;

	if (id <= 0)
		return -EINVAL;

	mutex_lock(&c->lock);
	h = idr_find(&c->idr, id);
	if (!h) {
		mutex_unlock(&c->lock);
		return -EINVAL;
	}
	if (--h->refcount == 0) {
		idr_remove(&c->idr, id);
		dmabuf = h->dmabuf;
		kfree(h);
	}
	mutex_unlock(&c->lock);

	if (dmabuf)
		dma_buf_put(dmabuf);
	return 0;
}

/* Returns the handle's dma-buf with an extra reference, or an ERR_PTR. */
static struct dma_buf *ic_handle_get_dmabuf(struct ic_client *c, int id)
{
	struct ic_handle *h;
	struct dma_buf *dmabuf;

	if (id <= 0)
		return ERR_PTR(-EINVAL);

	mutex_lock(&c->lock);
	h = idr_find(&c->idr, id);
	if (h) {
		dmabuf = h->dmabuf;
		get_dma_buf(dmabuf);
	} else {
		dmabuf = ERR_PTR(-EINVAL);
	}
	mutex_unlock(&c->lock);

	return dmabuf;
}

static int ic_do_share(struct ic_client *c, int id)
{
	struct dma_buf *dmabuf;
	int fd;

	dmabuf = ic_handle_get_dmabuf(c, id);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (fd < 0)
		dma_buf_put(dmabuf);
	return fd;
}

static int ic_do_import(struct ic_client *c, int fd)
{
	struct dma_buf *dmabuf;
	struct ic_handle *h;
	int id;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	/* Same buffer imported twice -> same handle, like ION. */
	mutex_lock(&c->lock);
	idr_for_each_entry(&c->idr, h, id) {
		if (h->dmabuf == dmabuf) {
			h->refcount++;
			mutex_unlock(&c->lock);
			dma_buf_put(dmabuf);
			return id;
		}
	}
	mutex_unlock(&c->lock);

	id = ic_handle_create(c, dmabuf);
	if (id < 0)
		dma_buf_put(dmabuf);
	return id;
}

static int ic_do_sync(int fd)
{
	struct dma_buf *dmabuf;
	int ret;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	ret = dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	dma_buf_put(dmabuf);
	return ret;
}

static int ic_do_cache_op(struct ic_client *c, unsigned int nr,
			  const struct ion_compat_flush_hdr *fl)
{
	struct dma_buf *dmabuf;
	int ret = 0;

	/* msm_ion: a positive handle wins, otherwise the fd is used. */
	if (fl->handle > 0)
		dmabuf = ic_handle_get_dmabuf(c, fl->handle);
	else
		dmabuf = dma_buf_get(fl->fd);
	if (IS_ERR(dmabuf))
		return -EINVAL;

	switch (nr) {
	case ICOMPAT_MSM_CLEAN_CACHES:		/* CPU wrote, device reads */
		ret = dma_buf_end_cpu_access(dmabuf, DMA_TO_DEVICE);
		break;
	case ICOMPAT_MSM_INV_CACHES:		/* device wrote, CPU reads */
		ret = dma_buf_begin_cpu_access(dmabuf, DMA_FROM_DEVICE);
		break;
	case ICOMPAT_MSM_CLEAN_INV_CACHES:
		ret = dma_buf_begin_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
		if (!ret)
			ret = dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
		break;
	}

	dma_buf_put(dmabuf);
	return ret;
}

/*
 * MSM private ioctls, either issued straight on /dev/ion or carried by
 * ION_IOC_CUSTOM.  Matched on type/nr only: the encoded size differs
 * between the 32-bit and 64-bit struct ion_flush_data.
 */
static long ic_msm_ioctl(struct ic_client *c, unsigned int cmd,
			 void __user *uarg)
{
	struct ion_compat_flush_hdr fl;
	unsigned int nr = _IOC_NR(cmd);

	if (_IOC_TYPE(cmd) != ICOMPAT_MSM_MAGIC)
		return -ENOTTY;

	switch (nr) {
	case ICOMPAT_MSM_CLEAN_CACHES:
	case ICOMPAT_MSM_INV_CACHES:
	case ICOMPAT_MSM_CLEAN_INV_CACHES:
		if (_IOC_SIZE(cmd) < sizeof(fl))
			return -EINVAL;
		if (copy_from_user(&fl, uarg, sizeof(fl)))
			return -EFAULT;
		return ic_do_cache_op(c, nr, &fl);
	case ICOMPAT_MSM_PREFETCH:
	case ICOMPAT_MSM_DRAIN:
		/* secure CMA pool management, nothing to do without one */
		return 0;
	default:
		return -ENOTTY;
	}
}

/* ioctls whose layout is the same for 32-bit and 64-bit callers */
static long ic_ioctl_common(struct ic_client *c, unsigned int cmd,
			    void __user *uarg)
{
	switch (cmd) {
	case ICOMPAT_IOC_FREE: {
		struct ion_compat_handle_data d;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		return ic_do_free(c, d.handle);
	}
	case ICOMPAT_IOC_SHARE:
	case ICOMPAT_IOC_MAP: {
		struct ion_compat_fd_data d;
		int fd;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		fd = ic_do_share(c, d.handle);
		if (fd < 0)
			return fd;
		d.fd = fd;
		if (copy_to_user(uarg, &d, sizeof(d)))
			return -EFAULT;
		return 0;
	}
	case ICOMPAT_IOC_IMPORT: {
		struct ion_compat_fd_data d;
		int id;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		id = ic_do_import(c, d.fd);
		if (id < 0)
			return id;
		d.handle = id;
		if (copy_to_user(uarg, &d, sizeof(d))) {
			ic_do_free(c, id);
			return -EFAULT;
		}
		return 0;
	}
	case ICOMPAT_IOC_SYNC: {
		struct ion_compat_fd_data d;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		return ic_do_sync(d.fd);
	}
	default:
		if (_IOC_TYPE(cmd) == ICOMPAT_MSM_MAGIC)
			return ic_msm_ioctl(c, cmd, uarg);
		return -ENOTTY;
	}
}

static long ic_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ic_client *c = file->private_data;
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case ICOMPAT_IOC_ALLOC: {
		struct ion_compat_allocation_data d;
		int id;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		id = ic_do_alloc(c, d.len, d.heap_id_mask, d.flags);
		if (id < 0)
			return id;
		d.handle = id;
		if (copy_to_user(uarg, &d, sizeof(d))) {
			ic_do_free(c, id);
			return -EFAULT;
		}
		return 0;
	}
	case ICOMPAT_IOC_CUSTOM: {
		struct ion_compat_custom_data d;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		return ic_msm_ioctl(c, d.cmd, (void __user *)d.arg);
	}
	default:
		return ic_ioctl_common(c, cmd, uarg);
	}
}

#ifdef CONFIG_COMPAT
static long ic_compat_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct ic_client *c = file->private_data;
	void __user *uarg = compat_ptr(arg);

	switch (cmd) {
	case ICOMPAT_IOC_ALLOC32: {
		struct ion_compat_allocation_data32 d;
		int id;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		id = ic_do_alloc(c, d.len, d.heap_id_mask, d.flags);
		if (id < 0)
			return id;
		d.handle = id;
		if (copy_to_user(uarg, &d, sizeof(d))) {
			ic_do_free(c, id);
			return -EFAULT;
		}
		return 0;
	}
	case ICOMPAT_IOC_CUSTOM32: {
		struct ion_compat_custom_data32 d;

		if (copy_from_user(&d, uarg, sizeof(d)))
			return -EFAULT;
		return ic_msm_ioctl(c, d.cmd, compat_ptr(d.arg));
	}
	default:
		return ic_ioctl_common(c, cmd, uarg);
	}
}
#endif

static int ic_open(struct inode *inode, struct file *file)
{
	struct ic_client *c;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	mutex_init(&c->lock);
	idr_init(&c->idr);
	file->private_data = c;
	return 0;
}

static int ic_release(struct inode *inode, struct file *file)
{
	struct ic_client *c = file->private_data;
	struct ic_handle *h;
	int id;

	/* No other users once release runs, so no locking needed. */
	idr_for_each_entry(&c->idr, h, id) {
		dma_buf_put(h->dmabuf);
		kfree(h);
	}
	idr_destroy(&c->idr);
	mutex_destroy(&c->lock);
	kfree(c);
	return 0;
}

static const struct file_operations ic_fops = {
	.owner		= THIS_MODULE,
	.open		= ic_open,
	.release	= ic_release,
	.unlocked_ioctl	= ic_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= ic_compat_ioctl,
#endif
};

static struct miscdevice ic_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ion",
	.fops	= &ic_fops,
	.mode	= 0664,
};

static int __init ion_compat_init(void)
{
	int ret;

	ret = misc_register(&ic_misc);
	if (ret) {
		pr_err("failed to register /dev/ion: %d\n", ret);
		return ret;
	}

	pr_info("legacy /dev/ion registered (system:%s uncached:%s cma:%s)\n",
		ic_get_heap(IC_HEAP_SYSTEM) ? "yes" : "no",
		ic_get_heap(IC_HEAP_SYSTEM_UNCACHED) ? "yes" : "no",
		ic_get_heap(IC_HEAP_CMA) ? "yes" : "no");
	return 0;
}
/* after the dma-heaps (module_init/device_initcall) have registered */
late_initcall(ion_compat_init);

static void __exit ion_compat_exit(void)
{
	int i;

	misc_deregister(&ic_misc);
	for (i = 0; i < IC_NR_HEAPS; i++)
		if (ic_heaps[i])
			dma_heap_put(ic_heaps[i]);
}
module_exit(ion_compat_exit);

MODULE_DESCRIPTION("Legacy /dev/ion ABI compatibility on top of DMA-BUF heaps");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
