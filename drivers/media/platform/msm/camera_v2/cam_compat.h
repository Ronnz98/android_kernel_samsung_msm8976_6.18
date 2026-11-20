/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * 6.18 compatibility helpers for Qualcomm downstream camera_v2 stack.
 */
#ifndef _CAM_COMPAT_H
#define _CAM_COMPAT_H

#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/time_types.h>
#include <linux/time32.h>
#include <linux/interconnect.h>
#include <linux/pm_qos.h>
#include <linux/pm_wakeup.h>
#include <linux/completion.h>
#include <linux/string.h>
#include <media/media-entity.h>
#include <uapi/linux/media-bus-format.h>

#ifndef INIT_COMPLETION
#define INIT_COMPLETION(x) reinit_completion(&(x))
#endif

#ifndef strlcpy
#define strlcpy(dst, src, size) strscpy(dst, src, size)
#endif

#ifndef V4L2_MBUS_FMT_SBGGR10_1X10
#define V4L2_MBUS_FMT_SBGGR10_1X10 MEDIA_BUS_FMT_SBGGR10_1X10
#endif

#ifndef MEDIA_ENT_T_V4L2_SUBDEV
#define MEDIA_ENT_T_V4L2_SUBDEV MEDIA_ENT_F_V4L2_SUBDEV_UNKNOWN
#endif
#ifndef MEDIA_ENT_T_DEVNODE_V4L
#define MEDIA_ENT_T_DEVNODE_V4L MEDIA_ENT_F_IO_V4L
#endif

#define regulator_set_optimum_mode(reg, load) regulator_set_load(reg, load)

static inline int media_entity_init(struct media_entity *entity,
				    u16 num_pads, struct media_pad *pads,
				    u16 extra_links)
{
	return media_entity_pads_init(entity, num_pads, pads);
}

static inline void cam_get_realtime_tv(struct __kernel_old_timeval *tv)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	tv->tv_sec = ts.tv_sec;
	tv->tv_usec = ts.tv_nsec / NSEC_PER_USEC;
}

static inline void cam_get_monotonic_tv(struct __kernel_old_timeval *tv)
{
	struct timespec64 ts;

	ktime_get_ts64(&ts);
	tv->tv_sec = ts.tv_sec;
	tv->tv_usec = ts.tv_nsec / NSEC_PER_USEC;
}

static inline u64 cam_tv_to_ns(const struct __kernel_old_timeval *tv)
{
	return (u64)tv->tv_sec * NSEC_PER_SEC +
	       (u64)tv->tv_usec * NSEC_PER_USEC;
}

/*
 * Downstream msm-bus compatibility structures/stubs for camera_v2 drivers.
 * Real bus bandwidth scaling can be wired via devm_of_icc_get() when
 * interconnect providers are present in msm8976.dtsi.
 */
struct msm_bus_vectors {
	int src;
	int dst;
	u64 ab;
	u64 ib;
};

struct msm_bus_paths {
	int num_paths;
	struct msm_bus_vectors *vectors;
};

struct msm_bus_scale_pdata {
	struct msm_bus_paths *usecase;
	int num_usecases;
	const char *name;
	unsigned int active_only;
};

static inline u32 msm_bus_scale_register_client(
	struct msm_bus_scale_pdata *pdata)
{
	return 1;
}

static inline int msm_bus_scale_client_update_request(u32 cl,
	unsigned int index)
{
	return 0;
}

static inline void msm_bus_scale_unregister_client(u32 cl)
{
}

#endif /* _CAM_COMPAT_H */
