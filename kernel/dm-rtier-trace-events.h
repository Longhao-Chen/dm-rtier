/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Raw tracepoint definitions for dm-rtier dispatch/migration events.
 * The raw field layout is intentionally not used as the file format; the
 * collector discovers offsets from tracefs format files.
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM dm_rtier

#if !defined(_TRACE_DM_RTIER_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_DM_RTIER_H

#include <linux/tracepoint.h>

TRACE_EVENT(rtier_dispatch,
	TP_PROTO(u64 instance_id, u64 session_id, u64 session_generation,
		 u64 event_seq, u64 dispatch_ts_ns,
		 u32 chunk, u32 block, u32 nr_blocks,
		 u8 op, u8 status, u16 flags),
	TP_ARGS(instance_id, session_id, session_generation, event_seq,
		dispatch_ts_ns, chunk, block, nr_blocks, op, status, flags),
	TP_STRUCT__entry(
		__field(u64, instance_id)
		__field(u64, session_id)
		__field(u64, session_generation)
		__field(u64, event_seq)
		__field(u64, dispatch_ts_ns)
		__field(u32, chunk)
		__field(u32, block)
		__field(u32, nr_blocks)
		__field(u8, op)
		__field(u8, status)
		__field(u16, flags)
	),
	TP_fast_assign(
		__entry->instance_id = instance_id;
		__entry->session_id = session_id;
		__entry->session_generation = session_generation;
		__entry->event_seq = event_seq;
		__entry->dispatch_ts_ns = dispatch_ts_ns;
		__entry->chunk = chunk;
		__entry->block = block;
		__entry->nr_blocks = nr_blocks;
		__entry->op = op;
		__entry->status = status;
		__entry->flags = flags;
	),
	TP_printk("inst=%llu sess=%llu gen=%llu seq=%llu ts=%llu chunk=%u block=%u nr=%u op=%u status=%u flags=%u",
		  (unsigned long long)__entry->instance_id,
		  (unsigned long long)__entry->session_id,
		  (unsigned long long)__entry->session_generation,
		  (unsigned long long)__entry->event_seq,
		  (unsigned long long)__entry->dispatch_ts_ns,
		  __entry->chunk, __entry->block, __entry->nr_blocks,
		  __entry->op, __entry->status, __entry->flags)
);

TRACE_EVENT(rtier_promote,
	TP_PROTO(u64 instance_id, u64 session_id, u64 session_generation,
		 u64 event_seq, u64 request_id,
		 u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
		 u32 heat, s32 score, u64 meta),
	TP_ARGS(instance_id, session_id, session_generation, event_seq,
		request_id, chunk, src_zone, dst_zone, bytes, heat, score,
		meta),
	TP_STRUCT__entry(
		__field(u64, instance_id)
		__field(u64, session_id)
		__field(u64, session_generation)
		__field(u64, event_seq)
		__field(u64, request_id)
		__field(u32, chunk)
		__field(u32, src_zone)
		__field(u32, dst_zone)
		__field(u64, bytes)
		__field(u32, heat)
		__field(s32, score)
		__field(u64, meta)
	),
	TP_fast_assign(
		__entry->instance_id = instance_id;
		__entry->session_id = session_id;
		__entry->session_generation = session_generation;
		__entry->event_seq = event_seq;
		__entry->request_id = request_id;
		__entry->chunk = chunk;
		__entry->src_zone = src_zone;
		__entry->dst_zone = dst_zone;
		__entry->bytes = bytes;
		__entry->heat = heat;
		__entry->score = score;
		__entry->meta = meta;
	),
	TP_printk("inst=%llu sess=%llu gen=%llu seq=%llu req=%llu chunk=%u src=%u dst=%u bytes=%llu heat=%u score=%d meta=%llx",
		  (unsigned long long)__entry->instance_id,
		  (unsigned long long)__entry->session_id,
		  (unsigned long long)__entry->session_generation,
		  (unsigned long long)__entry->event_seq,
		  (unsigned long long)__entry->request_id,
		  __entry->chunk, __entry->src_zone, __entry->dst_zone,
		  (unsigned long long)__entry->bytes, __entry->heat,
		  __entry->score, (unsigned long long)__entry->meta)
);

TRACE_EVENT(rtier_reclaim,
	TP_PROTO(u64 instance_id, u64 session_id, u64 session_generation,
		 u64 event_seq, u64 request_id,
		 u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
		 u32 weight, u64 meta),
	TP_ARGS(instance_id, session_id, session_generation, event_seq,
		request_id, chunk, src_zone, dst_zone, bytes, weight, meta),
	TP_STRUCT__entry(
		__field(u64, instance_id)
		__field(u64, session_id)
		__field(u64, session_generation)
		__field(u64, event_seq)
		__field(u64, request_id)
		__field(u32, chunk)
		__field(u32, src_zone)
		__field(u32, dst_zone)
		__field(u64, bytes)
		__field(u32, weight)
		__field(u64, meta)
	),
	TP_fast_assign(
		__entry->instance_id = instance_id;
		__entry->session_id = session_id;
		__entry->session_generation = session_generation;
		__entry->event_seq = event_seq;
		__entry->request_id = request_id;
		__entry->chunk = chunk;
		__entry->src_zone = src_zone;
		__entry->dst_zone = dst_zone;
		__entry->bytes = bytes;
		__entry->weight = weight;
		__entry->meta = meta;
	),
	TP_printk("inst=%llu sess=%llu gen=%llu seq=%llu req=%llu chunk=%u src=%u dst=%u bytes=%llu weight=%u meta=%llx",
		  (unsigned long long)__entry->instance_id,
		  (unsigned long long)__entry->session_id,
		  (unsigned long long)__entry->session_generation,
		  (unsigned long long)__entry->event_seq,
		  (unsigned long long)__entry->request_id,
		  __entry->chunk, __entry->src_zone, __entry->dst_zone,
		  (unsigned long long)__entry->bytes, __entry->weight,
		  (unsigned long long)__entry->meta)
);

#endif /* _TRACE_DM_RTIER_H */

#ifndef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#endif
#ifndef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE dm-rtier-trace-events
#endif
#include <trace/define_trace.h>
