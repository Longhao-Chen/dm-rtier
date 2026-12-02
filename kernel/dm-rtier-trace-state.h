/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Per-instance trace state, session control and emitter helpers.
 */
#ifndef DM_RTIER_TRACE_STATE_H
#define DM_RTIER_TRACE_STATE_H

#include <linux/types.h>

struct rtier_metadata;

#ifdef CONFIG_RTIER_TRACE

struct dmrt_trace_snapshot {
	u64	instance_id;
	u64	session_id;
	u64	session_generation;
	u64	dispatch_ts_ns;
	u32	chunk;
	u32	block;
	u32	nr_blocks;
	u8	op;
	u16	flags;
	bool	pre_sampled;	/* dispatch sampling was done pre-lock */
};

int rtier_trace_init(void);
void rtier_trace_exit(void);

int rtier_trace_ctr(struct rtier_metadata *zmd, dev_t dev);
void rtier_trace_dtr(struct rtier_metadata *zmd);
void rtier_trace_set_active(struct rtier_metadata *zmd, bool active);

bool rtier_trace_dispatch_snapshot(struct rtier_metadata *zmd,
				   struct dmrt_trace_snapshot *s);
void rtier_trace_dispatch_emit(struct rtier_metadata *zmd,
			       const struct dmrt_trace_snapshot *s,
			       u8 status);

u64 rtier_trace_new_request(struct rtier_metadata *zmd);
bool rtier_trace_session_get(struct rtier_metadata *zmd, u64 *session_id,
			     u64 *generation);
void rtier_trace_promote(struct rtier_metadata *zmd, u64 request_id,
			 u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			 u32 heat, s32 score, u16 retry,
			 u8 action, u8 origin, u8 reason, s8 status);
void rtier_trace_promote_bound(struct rtier_metadata *zmd, u64 request_id,
			       u64 session_id, u64 generation,
			       u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			       u32 heat, s32 score, u16 retry,
			       u8 action, u8 origin, u8 reason, s8 status);
void rtier_trace_reclaim(struct rtier_metadata *zmd, u64 request_id,
			 u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			 u32 weight, u16 retry,
			 u8 action, u8 origin, u8 reason, s8 status);
void rtier_trace_reclaim_bound(struct rtier_metadata *zmd, u64 request_id,
			       u64 session_id, u64 generation,
			       u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			       u32 weight, u16 retry,
			       u8 action, u8 origin, u8 reason, s8 status);

#endif /* CONFIG_RTIER_TRACE */

#endif /* DM_RTIER_TRACE_STATE_H */
