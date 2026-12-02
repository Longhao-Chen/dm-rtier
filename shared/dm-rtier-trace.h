/* SPDX-License-Identifier: (GPL-2.0-only OR GPL-3.0-or-later) */
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Trace file format for dm-rtier dispatch/migration events.
 *
 * This is the *file* schema only. The raw tracepoint layout is a separate
 * contract: it is discovered from tracefs format files because compiler
 * padding of TRACE_EVENT entries is not the packed file layout. The
 * collector validates the raw layout at open time and encodes this
 * normalized little-endian format explicitly.
 *
 * Plain C only; included by the kernel module and the userspace collector
 * and unit tests, hence the dual licence.
 */
#ifndef DM_RTIER_TRACE_H
#define DM_RTIER_TRACE_H

/* File magic, little-endian bytes 'D','M','R','T'. */
#define DMRT_FILE_MAGIC		0x54524d44U	/* 'DMRT' */
#define DMRT_FILE_SCHEMA_VERSION	1U

#define DMRT_FILE_HDR_SIZE	64U
#define DMRT_REC_HDR_SIZE	40U
#define DMRT_MAX_RECORD_SIZE	256U

#define DMRT_ENDIAN_LITTLE	0x01020304U

/* Event types. */
enum dmrt_event_type {
	DMRT_EV_DISPATCH	= 1,
	DMRT_EV_PROMOTE		= 2,
	DMRT_EV_RECLAIM		= 3,
};

/* Dispatch operations. */
enum dmrt_op {
	DMRT_OP_READ		= 0,
	DMRT_OP_WRITE		= 1,
	DMRT_OP_DISCARD		= 2,
	DMRT_OP_WRITE_ZEROES	= 3,
	DMRT_OP_FLUSH		= 4,
	DMRT_OP_OTHER		= 5,
};

/* P0 dispatch result. Not a final I/O status. */
enum dmrt_dispatch_status {
	DMRT_DISPATCH_OK	= 0,
	DMRT_DISPATCH_KILL	= 1,
	DMRT_DISPATCH_REQUEUE	= 2,
	DMRT_DISPATCH_EMPTY_FLUSH = 3,
	DMRT_DISPATCH_REMAP	= 4,
};

/* Trace record flags (view only). */
#define DMRT_F_FUA		(1U << 0)

/* Migration actions (P0: map_published/retire, no durable/reusable). */
enum dmrt_promote_action {
	DMRT_PA_GHOST_SUBMIT		= 0,
	DMRT_PA_GHOST_SKIP_PROMOTING	= 1,
	DMRT_PA_GHOST_SKIP_COOLDOWN	= 2,
	DMRT_PA_SCAN_CANDIDATE		= 3,
	DMRT_PA_SCAN_SKIP_COOLDOWN	= 4,
	DMRT_PA_SCAN_SKIP_NOT_SMR	= 5,
	DMRT_PA_SCAN_SKIP_HEAT_MIN	= 6,
	DMRT_PA_GATE_REJECT		= 7,
	DMRT_PA_SWAP_ATTEMPT		= 8,
	DMRT_PA_SWAP_VETO		= 9,
	DMRT_PA_ENQUEUE			= 10,
	DMRT_PA_ENQUEUE_FAIL		= 11,
	DMRT_PA_START			= 12,
	DMRT_PA_RETRY			= 13,
	DMRT_PA_MAP_PUBLISHED		= 14,
	DMRT_PA_ABORT			= 15,
	DMRT_PA_GIVE_UP			= 16,
};

enum dmrt_reclaim_action {
	DMRT_RA_CANDIDATE	= 0,
	DMRT_RA_START		= 1,
	DMRT_RA_COPY_DONE	= 2,
	DMRT_RA_RETIRE		= 3,
	DMRT_RA_ERROR		= 4,
	DMRT_RA_REUSE		= 5, /* shadow path: no copy, bytes=0 */
};

enum dmrt_origin {
	DMRT_ORIGIN_GHOST	= 0,
	DMRT_ORIGIN_HEAT	= 1,
	DMRT_ORIGIN_SWAP	= 2,
	DMRT_ORIGIN_RECLAIM	= 3,
};

/* Shared reason space (keep small; t45/unit pin the values). */
enum dmrt_reason {
	DMRT_REASON_NONE	= 0,
	DMRT_REASON_HEAT	= 1,
	DMRT_REASON_GHOST	= 2,
	DMRT_REASON_SWAP	= 3,
	DMRT_REASON_BATCH	= 4,
	DMRT_REASON_GATE	= 5,
	DMRT_REASON_COOLDOWN	= 6,
	DMRT_REASON_NOT_SMR	= 7,
	DMRT_REASON_HEAT_MIN	= 8,
	DMRT_REASON_VETO	= 9,
	DMRT_REASON_CACHE	= 10,
	DMRT_REASON_RECLAIM	= 11,
	DMRT_REASON_QUEUED	= 12,
	DMRT_REASON_FULL	= 13,
	DMRT_REASON_OTHER	= 14,
	DMRT_REASON_EINTR	= 15,
	DMRT_REASON_ACTIVE	= 16,
};

struct dmrt_file_hdr {
	unsigned int	magic;
	unsigned short	file_version;
	unsigned short	header_size;
	unsigned int	flags;
	unsigned int	endian;
	unsigned long long instance_id;
	unsigned long long session_id;
	unsigned long long session_generation;
	unsigned long long start_mono_ns;
	unsigned long long end_mono_ns;
	unsigned int	max_record_size;
	unsigned int	reserved;
} __attribute__((packed));

struct dmrt_rec_hdr {
	unsigned short	type;
	unsigned short	len;
	unsigned int	flags;
	unsigned long long ts_ns;
	unsigned int	cpu;
	unsigned int	reserved;
	unsigned long long instance_id;
	unsigned long long event_seq;
} __attribute__((packed));

struct dmrt_dispatch_body {
	unsigned int	chunk;
	unsigned int	block;
	unsigned int	nr_blocks;
	unsigned char	op;
	unsigned char	status;
	unsigned short	flags;
} __attribute__((packed));

struct dmrt_promote_body {
	unsigned long long request_id;
	unsigned int	chunk;
	unsigned int	src_zone;
	unsigned int	dst_zone;
	unsigned long long bytes;
	unsigned int	heat;
	int		score;
	unsigned short	retry;
	unsigned char	action;
	unsigned char	origin;
	unsigned char	reason;
	signed char	status;
} __attribute__((packed));

struct dmrt_reclaim_body {
	unsigned long long request_id;
	unsigned int	chunk;
	unsigned int	src_zone;
	unsigned int	dst_zone;
	unsigned long long bytes;
	unsigned int	weight;
	unsigned short	retry;
	unsigned char	action;
	unsigned char	origin;
	unsigned char	reason;
	signed char	status;
} __attribute__((packed));

#define DMRT_DISPATCH_BODY_SIZE	((unsigned int)sizeof(struct dmrt_dispatch_body))
#define DMRT_PROMOTE_BODY_SIZE	((unsigned int)sizeof(struct dmrt_promote_body))
#define DMRT_RECLAIM_BODY_SIZE	((unsigned int)sizeof(struct dmrt_reclaim_body))

static inline unsigned int dmrt_body_size(unsigned int type)
{
	switch (type) {
	case DMRT_EV_DISPATCH:
		return DMRT_DISPATCH_BODY_SIZE;
	case DMRT_EV_PROMOTE:
		return DMRT_PROMOTE_BODY_SIZE;
	case DMRT_EV_RECLAIM:
		return DMRT_RECLAIM_BODY_SIZE;
	default:
		return 0;
	}
}

static inline unsigned int dmrt_record_size(unsigned int type)
{
	unsigned int body = dmrt_body_size(type);

	return body ? (unsigned int)DMRT_REC_HDR_SIZE + body : 0;
}

#endif /* DM_RTIER_TRACE_H */
