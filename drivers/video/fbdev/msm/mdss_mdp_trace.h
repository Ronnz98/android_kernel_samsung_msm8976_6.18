/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Lightweight tracepoint stubs for MDSS MDP5 on Linux 6.18.
 */
#ifndef MDSS_MDP_TRACE_H
#define MDSS_MDP_TRACE_H

#include <linux/types.h>

struct mdss_mdp_pipe;

static inline void trace_mdp_sspp_change(struct mdss_mdp_pipe *p) { }
static inline void trace_mdp_mixer_update(u32 mixer_num) { }
static inline void trace_mdp_commit(u32 num, u32 play_cnt) { }
static inline void trace_mdp_video_underrun_done(u32 ctl_num, u32 underrun_cnt) { }
static inline void trace_mdp_perf_set_ot(u32 pnum, u32 xin_id, u32 rd_lim, u32 is_vbif_rt) { }
static inline void trace_mdp_perf_set_wm_levels(u32 pnum, u32 use_space, u32 priority_bytes,
						u32 wm0, u32 wm1, u32 wm2) { }
static inline void trace_mdp_perf_update_bus(int client, unsigned long long ab_quota,
					     unsigned long long ib_quota) { }
static inline void trace_mdp_perf_prefill_calc(u32 pnum, u32 latency_buf, u32 ot,
					       u32 y_buf, u32 y_scaler, u32 pp_lines,
					       u32 pp_bytes, u32 post_sc, u32 fbc_bytes,
					       u32 prefill_bytes) { }
static inline void trace_mdp_cmd_kickoff(u32 ctl_num, u32 kickoff_cnt) { }
static inline void trace_mdp_cmd_pingpong_done(void *ctl, u32 pp_num, int kickoff_cnt) { }
static inline void trace_mdp_cmd_release_bw(u32 ctl_num) { }
static inline void trace_mdp_cmd_wait_pingpong(u32 ctl_num, int kickoff_cnt) { }
static inline void trace_mdp_wb_display(u32 ctl_num, u32 count) { }
static inline void trace_mdp_wb_done(u32 ctl_num, u32 count) { }
static inline void trace_tracing_mark_write(int pid, const char *name, bool trace_begin) { }
static inline void trace_mdp_trace_counter(int pid, const char *name, int value) { }

#endif /* MDSS_MDP_TRACE_H */
