// SPDX-License-Identifier: CC0-1.0
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * dmrt-trace: userspace collector/decoder for the dm_rtier tracepoints.
 *
 * P0 scope: dispatch + migration events, sample mode, exclusive session
 * control. The raw tracepoint layout is discovered from tracefs format
 * files and encoded explicitly into the normalized file schema in
 * shared/dm-rtier-trace.h.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/perf_event.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "dm-rtier-trace.h"

#ifndef __NR_perf_event_open
#define __NR_perf_event_open 298
#endif

#define TRACE_ROOT "/sys/kernel/tracing"
#define DEBUGFS_ROOT "/sys/kernel/debug"
#define EVENT_SYS "dm_rtier"
#define RING_PAGES_DEFAULT 64
#define MAX_CPUS 4096
#define MAX_FIELDS 24
#define MAX_EVENTS 3
#define CMD_LEN 128

struct field {
	char name[32];
	unsigned int off;
	unsigned int size;
	int sign;
};

struct ev_layout {
	const char *name;
	int id;
	unsigned int nr;
	uint64_t format_hash;
	struct field fields[MAX_FIELDS];
};

struct ev_fd {
	int fd;
	struct perf_event_mmap_page *meta;
	void *base;
	size_t map_len;
};

static const char *dispatch_fields[] = {
	"instance_id", "session_id", "session_generation", "event_seq",
	"dispatch_ts_ns", "chunk", "block", "nr_blocks", "op", "status",
	"flags", NULL
};
static const unsigned int dispatch_widths[] = { 8, 8, 8, 8, 8, 4, 4, 4, 1, 1, 2 };
static const int dispatch_signs[] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

static const char *promote_fields[] = {
	"instance_id", "session_id", "session_generation", "event_seq",
	"request_id", "chunk", "src_zone", "dst_zone", "bytes", "heat",
	"score", "meta", NULL
};
static const unsigned int promote_widths[] = { 8, 8, 8, 8, 8, 4, 4, 4, 8, 4, 4, 8 };
static const int promote_signs[] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0 };

static const char *reclaim_fields[] = {
	"instance_id", "session_id", "session_generation", "event_seq",
	"request_id", "chunk", "src_zone", "dst_zone", "bytes", "weight",
	"meta", NULL
};
static const unsigned int reclaim_widths[] = { 8, 8, 8, 8, 8, 4, 4, 4, 8, 4, 8 };
static const int reclaim_signs[] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

struct collect_ctx {
	char trace_path[512];
	int trace_fd;
	uint64_t token;
	uint64_t generation;
	uint64_t instance_id;
	uint64_t final_seq;
	unsigned int sample;
	unsigned int ring_pages;
	struct ev_layout events[MAX_EVENTS];
	struct ev_fd fds[MAX_CPUS];
	int nr_fds;
	int out_fd;
	uint64_t lost;
	uint64_t records;
	bool tail_unverified;
	bool final_verified;
	bool ring_error;
	bool early_stop;
	int cpus[MAX_CPUS];
	int nr_cpus;
	uint64_t first_mono;
	uint64_t last_mono;
	uint64_t start_mono;
	uint64_t end_mono;
	uint64_t format_hash;
	char srcversion[64];
	bool allow_version_mismatch;
	unsigned char *seq_bits;
	size_t seq_bits_cap;
};

static volatile sig_atomic_t stop_flag;
static struct collect_ctx *g_ctx;
static bool g_session;
static char g_lock_path[600];
static bool g_lock_owned;

static int write_all(int fd, const void *buf, size_t len);

static void cleanup_session(void)
{
	char cmd[CMD_LEN];
	int n, i;

	if (g_lock_owned) {
		unlink(g_lock_path);
		g_lock_owned = false;
		g_lock_path[0] = 0;
	}
	if (!g_ctx || !g_session || g_ctx->trace_fd < 0)
		return;
	n = snprintf(cmd, sizeof(cmd), "off %" PRIu64, g_ctx->token);
	if (n > 0)
		(void)write_all(g_ctx->trace_fd, cmd, (size_t)n);
	g_session = false;
	for (i = 0; i < g_ctx->nr_fds; i++) {
		if (g_ctx->fds[i].base)
			munmap(g_ctx->fds[i].base, g_ctx->fds[i].map_len);
		if (g_ctx->fds[i].fd >= 0)
			close(g_ctx->fds[i].fd);
	}
}

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "dmrt-trace: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static int read_file(const char *path, char *buf, size_t len)
{
	int fd;
	ssize_t n;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	return (int)n;
}

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int parse_u64(const char *s, uint64_t *v)
{
	char *end;

	errno = 0;
	*v = strtoull(s, &end, 0);
	if (errno || end == s)
		return -1;
	while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')
		end++;
	if (*end)
		return -1;
	return 0;
}

static int read_text_file(const char *path, char *buf, size_t len)
{
	int n = read_file(path, buf, len);

	if (n < 0)
		die("cannot read %s: %s", path, strerror(errno));
	return n;
}

static int get_event_id(const char *name)
{
	char path[512], buf[64];

	snprintf(path, sizeof(path), TRACE_ROOT "/events/%s/%s/id",
		 EVENT_SYS, name);
	read_text_file(path, buf, sizeof(buf));
	return atoi(buf);
}

#define FNV_OFFSET	1469598103934665603ULL
#define FNV_PRIME	1099511628211ULL

static uint64_t fnv1a_update(uint64_t h, const void *data, size_t len)
{
	const unsigned char *p = data;
	size_t i;

	for (i = 0; i < len; i++) {
		h ^= p[i];
		h *= FNV_PRIME;
	}
	return h;
}

static int parse_format(const char *evname, struct ev_layout *ev,
			const char **expect, const unsigned int *widths,
			const int *signs)
{
	char path[512], *text, *line, *save;
	unsigned int i;

	snprintf(path, sizeof(path), TRACE_ROOT "/events/%s/%s/format",
		 EVENT_SYS, evname);
	text = malloc(65536);
	if (!text)
		die("out of memory");
	read_text_file(path, text, 65536);

	ev->name = evname;
	ev->id = get_event_id(evname);
	ev->nr = 0;
	ev->format_hash = fnv1a_update(FNV_OFFSET, text, strlen(text));

	save = text;
	while ((line = strsep(&save, "\n")) != NULL) {
		char *name;
		unsigned int off, size;
		int sign;

		while (*line == ' ' || *line == '\t')
			line++;
		if (strncmp(line, "field:", 6))
			continue;
		char *semi = strchr(line, ';');
		char *sp;
		if (!semi)
			continue;
		*semi = 0;
		sp = strrchr(line + 6, ' ');
		if (!sp)
			continue;
		name = sp + 1;
		if (sscanf(semi + 1, " offset:%u; size:%u; signed:%d;",
			   &off, &size, &sign) != 3)
			continue;
		if (!strncmp(name, "common_", 7))
			continue;
		if (ev->nr >= MAX_FIELDS)
			die("too many fields in %s", evname);
		snprintf(ev->fields[ev->nr].name,
			 sizeof(ev->fields[ev->nr].name), "%s", name);
		ev->fields[ev->nr].off = off;
		ev->fields[ev->nr].size = size;
		ev->fields[ev->nr].sign = sign;
		ev->nr++;
	}
	free(text);

	for (i = 0; expect[i]; i++) {
		struct field *f;

		if (i >= ev->nr)
			die("%s: missing raw field %s", evname, expect[i]);
		f = &ev->fields[i];
		if (strcmp(f->name, expect[i]) || f->size != widths[i] ||
		    f->sign != signs[i])
			die("%s: raw field %u mismatch (got %s/%u/%d, want %s/%u/%d)",
			    evname, i, f->name, f->size, f->sign,
			    expect[i], widths[i], signs[i]);
	}
	if (ev->nr != i)
		die("%s: unexpected extra raw fields", evname);
	return 0;
}

static int field_index(const struct ev_layout *ev, const char *name)
{
	unsigned int i;

	for (i = 0; i < ev->nr; i++)
		if (!strcmp(ev->fields[i].name, name))
			return (int)i;
	return -1;
}

static uint64_t raw_u64(const struct ev_layout *ev, const unsigned char *raw,
			unsigned int raw_len, const char *name, int *ok)
{
	int idx = field_index(ev, name);
	const struct field *f;
	uint64_t v = 0;

	if (idx < 0) {
		*ok = 0;
		return 0;
	}
	f = &ev->fields[idx];
	if (f->off + f->size > raw_len || f->size > 8) {
		*ok = 0;
		return 0;
	}
	memcpy(&v, raw + f->off, f->size);
	if (f->sign && f->size < 8) {
		uint64_t sign = 1ULL << (f->size * 8 - 1);

		if (v & sign)
			v |= ~((sign << 1) - 1);
	}
	return v;
}

static unsigned int layout_max_end(const struct ev_layout *ev)
{
	unsigned int i, max = 0;

	for (i = 0; i < ev->nr; i++) {
		unsigned int end = ev->fields[i].off + ev->fields[i].size;

		if (end > max)
			max = end;
	}
	return max;
}

static void put16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char)v;
	p[1] = (unsigned char)(v >> 8);
}

static void put32(unsigned char *p, uint32_t v)
{
	unsigned int i;

	for (i = 0; i < 4; i++)
		p[i] = (unsigned char)(v >> (8 * i));
}

static void put64(unsigned char *p, uint64_t v)
{
	unsigned int i;

	for (i = 0; i < 8; i++)
		p[i] = (unsigned char)(v >> (8 * i));
}

static uint16_t get16(const unsigned char *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get64(const unsigned char *p)
{
	uint64_t v = 0;
	unsigned int i;

	for (i = 0; i < 8; i++)
		v |= (uint64_t)p[i] << (8 * i);
	return v;
}

static uint64_t clock_mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void encode_file_header(const struct collect_ctx *ctx,
			       unsigned char *b, uint64_t start_ns,
			       uint64_t end_ns)
{
	memset(b, 0, DMRT_FILE_HDR_SIZE);
	put32(b + 0, DMRT_FILE_MAGIC);
	put16(b + 4, (uint16_t)DMRT_FILE_SCHEMA_VERSION);
	put16(b + 6, (uint16_t)DMRT_FILE_HDR_SIZE);
	put32(b + 8, 0);
	put32(b + 12, DMRT_ENDIAN_LITTLE);
	put64(b + 16, ctx->instance_id);
	put64(b + 24, ctx->token);
	put64(b + 32, ctx->generation);
	put64(b + 40, start_ns);
	put64(b + 48, end_ns);
	put32(b + 56, DMRT_MAX_RECORD_SIZE);
	put32(b + 60, 0);
}

static void write_file_header(struct collect_ctx *ctx)
{
	unsigned char b[DMRT_FILE_HDR_SIZE];

	encode_file_header(ctx, b, ctx->start_mono, 0);
	if (write_all(ctx->out_fd, b, sizeof(b)))
		die("write file header: %s", strerror(errno));
}

static void rewrite_file_header(struct collect_ctx *ctx)
{
	unsigned char b[DMRT_FILE_HDR_SIZE];

	encode_file_header(ctx, b, ctx->start_mono, ctx->end_mono);
	if (pwrite(ctx->out_fd, b, sizeof(b), 0) != (ssize_t)sizeof(b))
		die("rewrite file header: %s", strerror(errno));
}

static bool seq_mark(struct collect_ctx *ctx, uint64_t seq)
{
	size_t need;

	if (!seq)
		return false;
	need = (size_t)(seq / 8) + 1;
	if (need > ctx->seq_bits_cap) {
		size_t cap = ctx->seq_bits_cap ? ctx->seq_bits_cap : 4096;
		unsigned char *p;

		while (cap < need) {
			if (cap > SIZE_MAX / 2)
				return false;
			cap *= 2;
		}
		p = realloc(ctx->seq_bits, cap);
		if (!p)
			return false;
		memset(p + ctx->seq_bits_cap, 0, cap - ctx->seq_bits_cap);
		ctx->seq_bits = p;
		ctx->seq_bits_cap = cap;
	}
	if (ctx->seq_bits[seq / 8] & (1U << (seq % 8)))
		return false;
	ctx->seq_bits[seq / 8] |= 1U << (seq % 8);
	return true;
}

static void write_record(struct collect_ctx *ctx, unsigned int type,
			 uint64_t ts_ns, unsigned int cpu, uint64_t seq,
			 const unsigned char *body, unsigned int body_len)
{
	unsigned char rec[DMRT_MAX_RECORD_SIZE];
	unsigned int len = DMRT_REC_HDR_SIZE + body_len;

	if (len > sizeof(rec))
		die("record too large");
	if (!seq_mark(ctx, seq)) {
		ctx->ring_error = true;
		return;
	}
	memset(rec, 0, len);
	put16(rec + 0, (uint16_t)type);
	put16(rec + 2, (uint16_t)len);
	put32(rec + 4, 0);
	put64(rec + 8, ts_ns);
	put32(rec + 16, cpu);
	put32(rec + 20, 0);
	put64(rec + 24, ctx->instance_id);
	put64(rec + 32, seq);
	memcpy(rec + DMRT_REC_HDR_SIZE, body, body_len);
	if (write_all(ctx->out_fd, rec, len))
		die("write events.bin: %s", strerror(errno));
	ctx->records++;
	if (!ctx->first_mono || ts_ns < ctx->first_mono)
		ctx->first_mono = ts_ns;
	if (ts_ns > ctx->last_mono)
		ctx->last_mono = ts_ns;
}

static void handle_dispatch(struct collect_ctx *ctx, const struct ev_layout *ev,
			    const unsigned char *raw, unsigned int raw_len,
			    unsigned int cpu, uint64_t ts_ns)
{
	unsigned char body[DMRT_DISPATCH_BODY_SIZE];
	int ok = 1;
	uint64_t inst, sess, gen, seq, ts;
	uint32_t chunk, block, nr;
	uint64_t op, st, flags;

	inst = raw_u64(ev, raw, raw_len, "instance_id", &ok);
	sess = raw_u64(ev, raw, raw_len, "session_id", &ok);
	gen = raw_u64(ev, raw, raw_len, "session_generation", &ok);
	seq = raw_u64(ev, raw, raw_len, "event_seq", &ok);
	ts = raw_u64(ev, raw, raw_len, "dispatch_ts_ns", &ok);
	chunk = raw_u64(ev, raw, raw_len, "chunk", &ok);
	block = raw_u64(ev, raw, raw_len, "block", &ok);
	nr = raw_u64(ev, raw, raw_len, "nr_blocks", &ok);
	op = raw_u64(ev, raw, raw_len, "op", &ok);
	st = raw_u64(ev, raw, raw_len, "status", &ok);
	flags = raw_u64(ev, raw, raw_len, "flags", &ok);
	if (!ok)
		die("dispatch raw field missing");
	if (inst != ctx->instance_id || sess != ctx->token ||
	    gen != ctx->generation)
		return;
	if (!ts)
		ts = ts_ns;
	put32(body + 0, chunk);
	put32(body + 4, block);
	put32(body + 8, nr);
	body[12] = (unsigned char)op;
	body[13] = (unsigned char)st;
	put16(body + 14, (uint16_t)flags);
	write_record(ctx, DMRT_EV_DISPATCH, ts, cpu, seq, body,
		     sizeof(body));
}

static void handle_promote(struct collect_ctx *ctx, const struct ev_layout *ev,
			   const unsigned char *raw, unsigned int raw_len,
			   unsigned int cpu, uint64_t ts_ns)
{
	unsigned char body[DMRT_PROMOTE_BODY_SIZE];
	int ok = 1;
	uint64_t inst, sess, gen, seq, req, bytes, heat, score, meta;
	uint32_t chunk, src, dst;
	uint64_t retry, action, origin, reason, status;

	inst = raw_u64(ev, raw, raw_len, "instance_id", &ok);
	sess = raw_u64(ev, raw, raw_len, "session_id", &ok);
	gen = raw_u64(ev, raw, raw_len, "session_generation", &ok);
	seq = raw_u64(ev, raw, raw_len, "event_seq", &ok);
	req = raw_u64(ev, raw, raw_len, "request_id", &ok);
	chunk = raw_u64(ev, raw, raw_len, "chunk", &ok);
	src = raw_u64(ev, raw, raw_len, "src_zone", &ok);
	dst = raw_u64(ev, raw, raw_len, "dst_zone", &ok);
	bytes = raw_u64(ev, raw, raw_len, "bytes", &ok);
	heat = raw_u64(ev, raw, raw_len, "heat", &ok);
	score = raw_u64(ev, raw, raw_len, "score", &ok);
	meta = raw_u64(ev, raw, raw_len, "meta", &ok);
	if (!ok)
		die("promote raw field missing");
	if (inst != ctx->instance_id || sess != ctx->token ||
	    gen != ctx->generation)
		return;
	retry = meta & 0xffff;
	action = (meta >> 16) & 0xff;
	origin = (meta >> 24) & 0xff;
	reason = (meta >> 32) & 0xff;
	status = (meta >> 40) & 0xff;
	put64(body + 0, req);
	put32(body + 8, chunk);
	put32(body + 12, src);
	put32(body + 16, dst);
	put64(body + 20, bytes);
	put32(body + 28, (uint32_t)heat);
	put32(body + 32, (uint32_t)(int32_t)score);
	put16(body + 36, (uint16_t)retry);
	body[38] = (unsigned char)action;
	body[39] = (unsigned char)origin;
	body[40] = (unsigned char)reason;
	body[41] = (unsigned char)status;
	write_record(ctx, DMRT_EV_PROMOTE, ts_ns, cpu, seq, body,
		     sizeof(body));
}

static void handle_reclaim(struct collect_ctx *ctx, const struct ev_layout *ev,
			   const unsigned char *raw, unsigned int raw_len,
			   unsigned int cpu, uint64_t ts_ns)
{
	unsigned char body[DMRT_RECLAIM_BODY_SIZE];
	int ok = 1;
	uint64_t inst, sess, gen, seq, req, bytes, weight, meta;
	uint32_t chunk, src, dst;
	uint64_t retry, action, origin, reason, status;

	inst = raw_u64(ev, raw, raw_len, "instance_id", &ok);
	sess = raw_u64(ev, raw, raw_len, "session_id", &ok);
	gen = raw_u64(ev, raw, raw_len, "session_generation", &ok);
	seq = raw_u64(ev, raw, raw_len, "event_seq", &ok);
	req = raw_u64(ev, raw, raw_len, "request_id", &ok);
	chunk = raw_u64(ev, raw, raw_len, "chunk", &ok);
	src = raw_u64(ev, raw, raw_len, "src_zone", &ok);
	dst = raw_u64(ev, raw, raw_len, "dst_zone", &ok);
	bytes = raw_u64(ev, raw, raw_len, "bytes", &ok);
	weight = raw_u64(ev, raw, raw_len, "weight", &ok);
	meta = raw_u64(ev, raw, raw_len, "meta", &ok);
	if (!ok)
		die("reclaim raw field missing");
	if (inst != ctx->instance_id || sess != ctx->token ||
	    gen != ctx->generation)
		return;
	retry = meta & 0xffff;
	action = (meta >> 16) & 0xff;
	origin = (meta >> 24) & 0xff;
	reason = (meta >> 32) & 0xff;
	status = (meta >> 40) & 0xff;
	put64(body + 0, req);
	put32(body + 8, chunk);
	put32(body + 12, src);
	put32(body + 16, dst);
	put64(body + 20, bytes);
	put32(body + 28, (uint32_t)weight);
	put16(body + 32, (uint16_t)retry);
	body[34] = (unsigned char)action;
	body[35] = (unsigned char)origin;
	body[36] = (unsigned char)reason;
	body[37] = (unsigned char)status;
	write_record(ctx, DMRT_EV_RECLAIM, ts_ns, cpu, seq, body,
		     sizeof(body));
}

static void handle_raw(struct collect_ctx *ctx, const unsigned char *raw,
		       unsigned int raw_len, unsigned int cpu, uint64_t ts_ns)
{
	uint16_t type;
	unsigned int i;

	if (raw_len < 8)
		return;
	type = get16(raw + 0);
	for (i = 0; i < MAX_EVENTS; i++) {
		if (ctx->events[i].id != (int)type)
			continue;
		if (layout_max_end(&ctx->events[i]) > raw_len) {
			fprintf(stderr,
				"dmrt-trace: %s raw truncated (%u < %u)\n",
				ctx->events[i].name, raw_len,
				layout_max_end(&ctx->events[i]));
			ctx->ring_error = true;
			return;
		}
		if (!strcmp(ctx->events[i].name, "rtier_dispatch"))
			handle_dispatch(ctx, &ctx->events[i], raw, raw_len,
					cpu, ts_ns);
		else if (!strcmp(ctx->events[i].name, "rtier_promote"))
			handle_promote(ctx, &ctx->events[i], raw, raw_len,
				       cpu, ts_ns);
		else if (!strcmp(ctx->events[i].name, "rtier_reclaim"))
			handle_reclaim(ctx, &ctx->events[i], raw, raw_len,
				       cpu, ts_ns);
		return;
	}
}

static void handle_sample(struct collect_ctx *ctx,
			  const struct perf_event_header *hdr,
			  const unsigned char *p, unsigned int cpu_hint)
{
	uint64_t time;
	uint32_t raw_size;
	unsigned int used = 0;

	if (hdr->size < sizeof(*hdr) + 8 + 4) {
		ctx->ring_error = true;
		return;
	}
	time = get64(p + used);
	used += 8;
	raw_size = get32(p + used);
	used += 4;
	if (hdr->size < sizeof(*hdr) + used + raw_size) {
		ctx->ring_error = true;
		return;
	}
	handle_raw(ctx, p + used, raw_size, cpu_hint, time);
}

static void drain_ring(struct collect_ctx *ctx, struct ev_fd *ev,
		       unsigned int cpu_hint)
{
	/* perf_event_header.size is __u16 (max 65535), so 65536 always fits. */
	unsigned char copy[65536];
	struct perf_event_mmap_page *meta = ev->meta;
	uint64_t head, tail, avail;
	unsigned char *data;
	size_t data_size;

	if (!meta)
		return;
	data = (unsigned char *)ev->base + meta->data_offset;
	data_size = meta->data_size;
	if (!data_size || data_size > ev->map_len - meta->data_offset) {
		ctx->ring_error = true;
		return;
	}

	head = meta->data_head;
	__sync_synchronize();		/* read barrier before touching data */
	tail = __atomic_load_n(&meta->data_tail, __ATOMIC_RELAXED);
	while (tail < head) {
		uint64_t off = tail % data_size;
		struct perf_event_header hdr;
		size_t first;

		avail = head - tail;
		if (avail < sizeof(hdr)) {
			ctx->ring_error = true;
			break;
		}
		first = data_size - off;
		if (first > sizeof(hdr))
			first = sizeof(hdr);
		memcpy(&hdr, data + off, first);
		if (first < sizeof(hdr))
			memcpy((unsigned char *)&hdr + first, data,
			       sizeof(hdr) - first);
		_Static_assert(sizeof(copy) > 0xffffU,
			       "copy buffer must hold max perf_event_header.size");
		if (hdr.size < sizeof(hdr) || hdr.size > avail ||
		    hdr.size > data_size) {
			ctx->ring_error = true;
			break;
		}
		if (hdr.size <= data_size - off) {
			memcpy(copy, data + off, hdr.size);
		} else {
			size_t n = data_size - off;

			memcpy(copy, data + off, n);
			memcpy(copy + n, data, hdr.size - n);
		}
		if (hdr.type == PERF_RECORD_SAMPLE) {
			handle_sample(ctx, &hdr, copy + sizeof(hdr),
				      cpu_hint);
		} else if (hdr.type == PERF_RECORD_LOST) {
			/* perf_event_lost: u64 id, u64 lost. Count the
			 * dropped events carried in the notification, not
			 * the number of LOST records. */
			if (hdr.size < sizeof(hdr) + 16) {
				ctx->ring_error = true;
				break;
			}
			ctx->lost += get64(copy + sizeof(hdr) + 8);
		} else if (hdr.type == PERF_RECORD_THROTTLE ||
			   hdr.type == PERF_RECORD_UNTHROTTLE) {
			/* Informational perf watermark notification; it does
			 * not carry an event and is accounted by the LOST
			 * record if the kernel actually drops samples. */
		}
		tail += hdr.size;
	}
	/* Publish the consumed tail only after all reads; perf UAPI requires
	 * the release barrier before the store, not after it. */
	__sync_synchronize();
	__atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
}

static int perf_open_one(struct collect_ctx *ctx, int event_idx, int cpu)
{
	struct perf_event_attr attr;
	struct ev_fd *ev;
	long fd;
	char filter[256];

	if (ctx->nr_fds >= MAX_CPUS)
		return -1;
	ev = &ctx->fds[ctx->nr_fds];

	memset(&attr, 0, sizeof(attr));
	attr.type = PERF_TYPE_TRACEPOINT;
	attr.size = sizeof(attr);
	attr.config = (uint64_t)ctx->events[event_idx].id;
	attr.sample_period = 1;
	/* Keep the sample layout trivial: TIME (u64) then RAW
	 * (u32 size + bytes). CPU comes from the per-CPU ring hint; TID is
	 * irrelevant for chunk events. */
	attr.sample_type = PERF_SAMPLE_TIME | PERF_SAMPLE_RAW;
	attr.disabled = 1;
	attr.wakeup_events = 1;
	attr.use_clockid = 1;
	attr.clockid = CLOCK_MONOTONIC;

	fd = syscall(__NR_perf_event_open, &attr, -1, cpu, -1, 0);
	if (fd < 0)
		return -1;
	ev->fd = (int)fd;
	ev->map_len = (1 + ctx->ring_pages) * (size_t)sysconf(_SC_PAGESIZE);
	ev->base = mmap(NULL, ev->map_len, PROT_READ | PROT_WRITE,
			MAP_SHARED, ev->fd, 0);
	if (ev->base == MAP_FAILED) {
		close(ev->fd);
		return -1;
	}
	ev->meta = ev->base;
	snprintf(filter, sizeof(filter),
		 "instance_id == %" PRIu64 " && session_id == %" PRIu64
		 " && session_generation == %" PRIu64,
		 ctx->instance_id, ctx->token, ctx->generation);
	if (ioctl(ev->fd, PERF_EVENT_IOC_SET_FILTER, filter)) {
		munmap(ev->base, ev->map_len);
		close(ev->fd);
		return -1;
	}
	ctx->nr_fds++;
	return 0;
}

static int session_read(struct collect_ctx *ctx, char *buf, size_t len)
{
	int fd;
	ssize_t n;

	memset(buf, 0, len);
	fd = open(ctx->trace_path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	return 0;
}

static int session_cmd(struct collect_ctx *ctx, const char *fmt, ...)
{
	char cmd[CMD_LEN];
	va_list ap;
	ssize_t n;

	va_start(ap, fmt);
	n = vsnprintf(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);
	if (n < 0 || n >= (ssize_t)sizeof(cmd))
		return -1;
	if (write_all(ctx->trace_fd, cmd, (size_t)n))
		return -1;
	return 0;
}

static int parse_state(const char *buf, const char *key, uint64_t *v)
{
	char pat[64];
	const char *p;
	char *end;

	snprintf(pat, sizeof(pat), "%s ", key);
	p = strstr(buf, pat);
	if (!p)
		return -1;
	p += strlen(pat);
	errno = 0;
	*v = strtoull(p, &end, 0);
	return (errno || end == p) ? -1 : 0;
}

static int instance_active(uint64_t id)
{
	char path[512], buf[32];
	uint64_t active = 0;

	snprintf(path, sizeof(path),
		 DEBUGFS_ROOT "/dm-rtier/instances/%" PRIu64 "/active", id);
	if (read_file(path, buf, sizeof(buf)) <= 0)
		return 0;
	(void)parse_u64(buf, &active);
	return active == 1;
}

static int discover_instance(const char *target, uint64_t *id)
{
	char path[512], buf[256];
	DIR *dir;
	struct dirent *de;
	uint64_t found = 0;
	unsigned int matches = 0;

	if (!target && *id) {
		if (!instance_active(*id))
			return -1;
		return 0;
	}
	if (target) {
		uint64_t direct;

		if (parse_u64(target, &direct) == 0) {
			if (!instance_active(direct))
				return -1;
			*id = direct;
			return 0;
		}
	}
	dir = opendir(DEBUGFS_ROOT "/dm-rtier/instances");
	if (!dir)
		return -1;
	while ((de = readdir(dir))) {
		uint64_t inst, active = 0;

		if (de->d_name[0] == '.')
			continue;
		if (parse_u64(de->d_name, &inst))
			continue;
		snprintf(path, sizeof(path),
			 DEBUGFS_ROOT "/dm-rtier/instances/%s/active",
			 de->d_name);
		if (read_file(path, buf, sizeof(buf)) <= 0)
			continue;
		(void)parse_u64(buf, &active);
		if (!active)
			continue;
		if (target) {
			snprintf(path, sizeof(path),
				 DEBUGFS_ROOT "/dm-rtier/instances/%s/label",
				 de->d_name);
			if (read_file(path, buf, sizeof(buf)) <= 0)
				continue;
			buf[strcspn(buf, "\n")] = 0;
			if (strcmp(buf, target))
				continue;
		}
		found = inst;
		matches++;
	}
	closedir(dir);
	if (matches > 1)
		return -2;	/* ambiguous label */
	if (matches == 0)
		return -1;
	*id = found;
	return 0;
}

static void collect_usage(void)
{
	fprintf(stderr,
		"usage: dmrt-trace collect [--target NAME|--instance-id N]\n"
		"       --out DIR [--mode sample:N|access] [--duration SEC]\n"
		"       [--rings PAGES] [--cpus LIST] [--allow-version-mismatch]\n"
		"       dmrt-trace decode FILE\n");
}

static int read_online_cpus(int *cpus, int max)
{
	FILE *f;
	char line[4096], *p;
	int n = 0;

	f = fopen("/sys/devices/system/cpu/online", "r");
	if (!f)
		return -1;
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	line[strcspn(line, "\n")] = 0;
	p = line;
	while (*p) {
		char *comma = strchr(p, ',');
		char *dash = strchr(p, '-');
		char *end;
		unsigned long first, last, v;

		if (comma)
			*comma = 0;
		first = strtoul(p, &end, 10);
		if (end == p)
			return -1;
		if (dash && dash < (comma ? comma : p + strlen(p))) {
			last = strtoul(dash + 1, &end, 10);
			if (end == dash + 1)
				return -1;
		} else {
			last = first;
		}
		if (last < first || last >= (unsigned long)max)
			return -1;
		for (v = first; v <= last; v++) {
			if (n >= max)
				return -1;
			cpus[n++] = (int)v;
		}
		if (!comma)
			break;
		p = comma + 1;
	}
	return n;
}

static bool online_cpus_changed(const int *cpus, int nr)
{
	int now[MAX_CPUS], n, i;

	n = read_online_cpus(now, MAX_CPUS);
	if (n != nr)
		return true;
	for (i = 0; i < n; i++)
		if (now[i] != cpus[i])
			return true;
	return false;
}

static void prepare_output_dir(const char *out)
{
	struct stat st;
	char path[700];
	int fd;

	if (stat(out, &st) < 0) {
		if (errno != ENOENT)
			die("stat %s: %s", out, strerror(errno));
		if (mkdir(out, 0777) && errno != EEXIST)
			die("mkdir %s: %s", out, strerror(errno));
	} else if (!S_ISDIR(st.st_mode)) {
		die("%s exists and is not a directory", out);
	}

	/* Take the exclusive lock BEFORE inspecting the directory. Checking
	 * first and locking later leaves a window where collector B sees an
	 * empty dir, collector A completes and publishes, then B locks and
	 * O_TRUNCs A's archive. The lock is the serialization point; after it
	 * is held, any existing run file means an old archive and is refused. */
	snprintf(g_lock_path, sizeof(g_lock_path), "%s/.dmrt-trace.lock",
		 out);
	fd = open(g_lock_path, O_CREAT | O_EXCL | O_WRONLY, 0600);
	if (fd < 0) {
		g_lock_path[0] = 0;
		die("%s is already in use (stale/active lock): %s",
		    out, strerror(errno));
	}
	close(fd);
	g_lock_owned = true;

	snprintf(path, sizeof(path), "%s/events.bin", out);
	if (!access(path, F_OK))
		die("%s already contains events.bin; use a fresh --out", out);
	snprintf(path, sizeof(path), "%s/meta.json", out);
	if (!access(path, F_OK))
		die("%s already contains meta.json; use a fresh --out", out);
}

static int cmd_collect(int argc, char **argv)
{
	struct collect_ctx ctx;
	char path[512], buf[4096], dirname[512];
	const char *target = NULL, *out = NULL, *mode = "sample:16";
	unsigned int duration = 10, ring_pages = RING_PAGES_DEFAULT;
	uint64_t instance = 0, tmp;
	int c, i;
	time_t start, now;
	int rc = 0;

	memset(&ctx, 0, sizeof(ctx));
	ctx.trace_fd = -1;
	ctx.out_fd = -1;
	ctx.sample = 16;

	static struct option opts[] = {
		{ "target", required_argument, NULL, 't' },
		{ "instance-id", required_argument, NULL, 'i' },
		{ "out", required_argument, NULL, 'o' },
		{ "mode", required_argument, NULL, 'm' },
		{ "duration", required_argument, NULL, 'd' },
		{ "rings", required_argument, NULL, 'r' },
		{ "cpus", required_argument, NULL, 'c' },
		{ "allow-version-mismatch", no_argument, NULL, 1000 },
		{ NULL, 0, NULL, 0 },
	};
	while ((c = getopt_long(argc, argv, "t:i:o:m:d:r:c:", opts, NULL)) != -1) {
		switch (c) {
		case 't': target = optarg; break;
		case 'i':
			if (parse_u64(optarg, &instance))
				die("bad instance id");
			break;
		case 'o': out = optarg; break;
		case 'm': mode = optarg; break;
		case 'd': duration = (unsigned int)atoi(optarg); break;
		case 'r': ring_pages = (unsigned int)atoi(optarg); break;
		case 'c': (void)optarg; break;
		case 1000: ctx.allow_version_mismatch = true; break;
		default: collect_usage(); return 2;
		}
	}
	ctx.ring_pages = ring_pages ? ring_pages : RING_PAGES_DEFAULT;
	if (!ctx.ring_pages || (ctx.ring_pages & (ctx.ring_pages - 1)))
		die("--rings must be a power of two");
	if (!out)
		die("--out is required");
	if (!target && !instance)
		die("need --target or --instance-id");
	if (target && instance)
		die("use only one of --target and --instance-id");
	{
		int found = discover_instance(target, &instance);

		if (found == -2)
			die("target label '%s' is ambiguous: multiple active instances; use --instance-id <N>",
			    target);
		if (found)
			die("no active trace instance for %s",
			    target ? target : "requested id");
	}

	if (!strcmp(mode, "access"))
		ctx.sample = 1;
	else if (sscanf(mode, "sample:%u", &ctx.sample) != 1 || !ctx.sample)
		die("unsupported mode %s (P0 accepts access/sample:N)", mode);
	if (!strncmp(mode, "agg", 3))
		die("P0 does not accept agg");

	ctx.instance_id = instance;
	g_ctx = &ctx;
	prepare_output_dir(out);

	snprintf(ctx.trace_path, sizeof(ctx.trace_path),
		 DEBUGFS_ROOT "/dm-rtier/instances/%" PRIu64 "/trace",
		 instance);
	ctx.trace_fd = open(ctx.trace_path, O_RDWR);
	if (ctx.trace_fd < 0)
		die("open %s: %s", ctx.trace_path, strerror(errno));

	if (session_read(&ctx, buf, sizeof(buf)))
		die("read trace control: %s", strerror(errno));
	if (parse_state(buf, "instance", &tmp) == 0)
		ctx.instance_id = tmp;

	ctx.token = (uint64_t)getpid() << 32 | clock_mono_ns();
	if (!ctx.token)
		ctx.token = 1;
	if (session_cmd(&ctx, "prepare %" PRIu64 " %s", ctx.token, mode))
		die("prepare failed: %s", strerror(errno));
	if (session_read(&ctx, buf, sizeof(buf)))
		die("read prepared state: %s", strerror(errno));
	if (parse_state(buf, "generation", &ctx.generation))
		die("cannot read session generation");
	if (parse_state(buf, "session", &tmp) || tmp != ctx.token)
		die("prepare did not establish our session");
	g_session = true;

	ctx.events[0].name = "rtier_dispatch";
	ctx.events[1].name = "rtier_promote";
	ctx.events[2].name = "rtier_reclaim";
	parse_format("rtier_dispatch", &ctx.events[0], dispatch_fields,
		     dispatch_widths, dispatch_signs);
	parse_format("rtier_promote", &ctx.events[1], promote_fields,
		     promote_widths, promote_signs);
	parse_format("rtier_reclaim", &ctx.events[2], reclaim_fields,
		     reclaim_widths, reclaim_signs);
	ctx.format_hash = fnv1a_update(FNV_OFFSET, "dmrt-format-v1",
				       sizeof("dmrt-format-v1") - 1);
	for (i = 0; i < MAX_EVENTS; i++) {
		ctx.format_hash = fnv1a_update(ctx.format_hash,
					       ctx.events[i].name,
					       strlen(ctx.events[i].name));
		ctx.format_hash = fnv1a_update(ctx.format_hash,
					       &ctx.events[i].format_hash,
					       sizeof(uint64_t));
	}
	{
		int n = read_file("/sys/module/dm_rtier/srcversion",
				  ctx.srcversion, sizeof(ctx.srcversion));

		if (n > 0) {
			while (n > 0 && (ctx.srcversion[n - 1] == '\n' ||
					 ctx.srcversion[n - 1] == '\r' ||
					 ctx.srcversion[n - 1] == ' '))
				ctx.srcversion[--n] = 0;
		} else {
			ctx.srcversion[0] = 0;
		}
	}

	ctx.nr_cpus = read_online_cpus(ctx.cpus, MAX_CPUS);
	if (ctx.nr_cpus <= 0)
		die("cannot parse online CPU list");
	if ((size_t)ctx.nr_cpus * MAX_EVENTS > MAX_CPUS)
		die("CPU/event ring count exceeds internal fd table");
	for (i = 0; i < ctx.nr_cpus; i++) {
		int ev;

		for (ev = 0; ev < MAX_EVENTS; ev++) {
			if (perf_open_one(&ctx, ev, ctx.cpus[i]))
				die("perf_event_open failed for cpu %d event %d",
				    ctx.cpus[i], ev);
		}
	}
	if (ctx.nr_fds != ctx.nr_cpus * MAX_EVENTS)
		die("not all CPU/event rings are ready (%d/%d)",
		    ctx.nr_fds, ctx.nr_cpus * MAX_EVENTS);

	for (i = 0; i < ctx.nr_fds; i++) {
		if (ioctl(ctx.fds[i].fd, PERF_EVENT_IOC_ENABLE, 0))
			die("PERF_EVENT_IOC_ENABLE failed: %s", strerror(errno));
	}
	if (session_cmd(&ctx, "activate %" PRIu64, ctx.token))
		die("activate failed: %s", strerror(errno));

	snprintf(path, sizeof(path), "%s/events.bin", out);
	ctx.out_fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
	if (ctx.out_fd < 0)
		die("open %s: %s", path, strerror(errno));
	ctx.start_mono = clock_mono_ns();
	write_file_header(&ctx);

	start = time(NULL);
	while (!stop_flag && duration) {
		now = time(NULL);
		if (now - start >= (time_t)duration)
			break;
		for (i = 0; i < ctx.nr_fds; i++)
			drain_ring(&ctx, &ctx.fds[i],
				   (unsigned int)ctx.cpus[i / MAX_EVENTS]);
		/* Define hotplug policy explicitly: a changed online set makes
		 * the collection range unverifiable, so stop early and mark
		 * the archive incomplete rather than silently missing a CPU. */
		if (online_cpus_changed(ctx.cpus, ctx.nr_cpus)) {
			ctx.early_stop = true;
			ctx.tail_unverified = true;
			break;
		}
		/* A target suspend/delete or lease expiry makes heartbeat
		 * fail. That is an early end, not a reason to skip the final
		 * drain and meta archive. */
		if (session_cmd(&ctx, "heartbeat %" PRIu64, ctx.token)) {
			ctx.early_stop = true;
			break;
		}
		usleep(200000);
	}

	/* Finalize even on early end: stop, verify ownership/state, then
	 * disable and drain. Missing/unverifiable final_seq is retained as
	 * tail_unverified, never replaced with a value from another session. */
	if (session_cmd(&ctx, "stop %" PRIu64, ctx.token))
		ctx.early_stop = true;
	ctx.final_seq = 0;
	if (session_read(&ctx, buf, sizeof(buf)) == 0) {
		uint64_t sid = 0, gen = 0, final = 0;
		bool drained = strstr(buf, "state drained") != NULL;
		bool same = !parse_state(buf, "session", &sid) &&
			    sid == ctx.token &&
			    !parse_state(buf, "generation", &gen) &&
			    gen == ctx.generation;
		bool has_final = !parse_state(buf, "final_seq", &final);

		if (drained && same && has_final) {
			ctx.final_seq = final;
			ctx.final_verified = true;
		} else {
			ctx.tail_unverified = true;
		}
	} else {
		ctx.tail_unverified = true;
	}

	for (i = 0; i < ctx.nr_fds; i++)
		ioctl(ctx.fds[i].fd, PERF_EVENT_IOC_DISABLE, 0);
	for (i = 0; i < ctx.nr_fds; i++)
		drain_ring(&ctx, &ctx.fds[i],
			   (unsigned int)ctx.cpus[i / MAX_EVENTS]);
	if (session_cmd(&ctx, "off %" PRIu64, ctx.token) == 0)
		g_session = false;

	if (!ctx.final_verified)
		ctx.tail_unverified = true;
	if (ctx.final_verified && ctx.final_seq != ctx.records)
		ctx.tail_unverified = true;
	if (ctx.lost)
		ctx.tail_unverified = true;
	if (ctx.ring_error)
		ctx.tail_unverified = true;
	if (ctx.final_verified && ctx.final_seq == ctx.records) {
		uint64_t s;

		for (s = 1; s <= ctx.final_seq; s++)
			if ((size_t)(s / 8) >= ctx.seq_bits_cap ||
			    !(ctx.seq_bits[s / 8] & (1U << (s % 8)))) {
				ctx.tail_unverified = true;
				break;
			}
	}
	ctx.end_mono = clock_mono_ns();
	rewrite_file_header(&ctx);
	if (fsync(ctx.out_fd))
		die("fsync events.bin: %s", strerror(errno));
	if (close(ctx.out_fd))
		die("close events.bin: %s", strerror(errno));
	ctx.out_fd = -1;
	free(ctx.seq_bits);
	for (i = 0; i < ctx.nr_fds; i++) {
		if (ctx.fds[i].base)
			munmap(ctx.fds[i].base, ctx.fds[i].map_len);
		close(ctx.fds[i].fd);
	}
	close(ctx.trace_fd);
	ctx.trace_fd = -1;
	g_ctx = NULL;

	snprintf(dirname, sizeof(dirname), "%s/meta.json", out);
	{
		char metatmp[700];
		int mfd;

		snprintf(metatmp, sizeof(metatmp), "%s/.meta.json.tmp.%ld",
			 out, (long)getpid());
		mfd = open(metatmp, O_CREAT | O_EXCL | O_WRONLY, 0644);
		if (mfd < 0)
			die("open %s: %s", metatmp, strerror(errno));
		FILE *mf = fdopen(mfd, "w");

		if (!mf) {
			close(mfd);
			die("fdopen %s: %s", metatmp, strerror(errno));
		}
		fprintf(mf,
		"{\n  \"instance_id\": %" PRIu64 ",\n"
		"  \"session_id\": %" PRIu64 ",\n"
		"  \"session_generation\": %" PRIu64 ",\n"
		"  \"mode\": \"%s\",\n"
		"  \"final_seq\": %" PRIu64 ",\n"
		"  \"final_verified\": %s,\n"
		"  \"records\": %" PRIu64 ",\n"
		"  \"lost\": %" PRIu64 ",\n"
		"  \"tail_unverified\": %s,\n"
		"  \"early_stop\": %s,\n"
		"  \"start_mono_ns\": %" PRIu64 ",\n"
		"  \"end_mono_ns\": %" PRIu64 ",\n"
		"  \"format_hash\": \"0x%016" PRIx64 "\",\n"
		"  \"srcversion\": \"%s\",\n"
		"  \"allow_version_mismatch\": %s,\n"
		"  \"file_schema_version\": %u\n}\n",
		ctx.instance_id, ctx.token, ctx.generation, mode,
		ctx.final_seq, ctx.final_verified ? "true" : "false",
		ctx.records, ctx.lost,
		ctx.tail_unverified ? "true" : "false",
		ctx.early_stop ? "true" : "false",
		ctx.first_mono, ctx.last_mono, ctx.format_hash, ctx.srcversion,
		ctx.allow_version_mismatch ? "true" : "false",
		(unsigned int)DMRT_FILE_SCHEMA_VERSION);
	if (fflush(mf))
		die("flush meta.json: %s", strerror(errno));
	if (fsync(fileno(mf)))
		die("fsync meta.json: %s", strerror(errno));
	if (fclose(mf))
		die("close meta.json: %s", strerror(errno));
	/* Publish atomically without replacing an existing final metadata:
	 * link() fails if meta.json already exists; only then remove tmp. */
	if (link(metatmp, dirname))
		die("publish meta.json: %s", strerror(errno));
	if (unlink(metatmp))
		die("unlink temp meta.json: %s", strerror(errno));
	{
		int dfd = open(out, O_RDONLY | O_DIRECTORY);

		if (dfd >= 0) {
			if (fsync(dfd))
				die("fsync output directory: %s", strerror(errno));
			close(dfd);
		}
	}
	}
	if (unlink(g_lock_path))
		die("unlink output lock: %s", strerror(errno));
	g_lock_owned = false;
	g_lock_path[0] = 0;
	{
		int dfd = open(out, O_RDONLY | O_DIRECTORY);

		if (dfd >= 0) {
			if (fsync(dfd))
				die("fsync output directory after lock removal: %s",
				    strerror(errno));
			close(dfd);
		}
	}
	printf("collected %" PRIu64 " records, lost %" PRIu64
	       ", final_seq %" PRIu64 "%s\n", ctx.records, ctx.lost,
	       ctx.final_seq, ctx.tail_unverified ? " (tail_unverified)" : "");
	return rc;
}

/*
 * The CSV is meant to be read by humans and by shell pipelines, so the enum
 * values are rendered as their symbolic names. The tables must stay in sync
 * with shared/dm-rtier-trace.h; an unknown value is reported as UNKNOWN
 * instead of being silently dropped.
 */
static const char *trace_type_name(unsigned int type)
{
	switch (type) {
	case DMRT_EV_DISPATCH: return "dispatch";
	case DMRT_EV_PROMOTE: return "promote";
	case DMRT_EV_RECLAIM: return "reclaim";
	default: return "UNKNOWN";
	}
}

static const char *dispatch_op_name(unsigned int op)
{
	switch (op) {
	case DMRT_OP_READ: return "READ";
	case DMRT_OP_WRITE: return "WRITE";
	case DMRT_OP_DISCARD: return "DISCARD";
	case DMRT_OP_WRITE_ZEROES: return "WRITE_ZEROES";
	case DMRT_OP_FLUSH: return "FLUSH";
	case DMRT_OP_OTHER: return "OTHER";
	default: return "UNKNOWN";
	}
}

static const char *dispatch_status_name(unsigned int st)
{
	switch (st) {
	case DMRT_DISPATCH_OK: return "OK";
	case DMRT_DISPATCH_KILL: return "KILL";
	case DMRT_DISPATCH_REQUEUE: return "REQUEUE";
	case DMRT_DISPATCH_EMPTY_FLUSH: return "EMPTY_FLUSH";
	case DMRT_DISPATCH_REMAP: return "REMAP";
	default: return "UNKNOWN";
	}
}

static const char *promote_action_name(unsigned int a)
{
	switch (a) {
	case DMRT_PA_GHOST_SUBMIT: return "GHOST_SUBMIT";
	case DMRT_PA_GHOST_SKIP_PROMOTING: return "GHOST_SKIP_PROMOTING";
	case DMRT_PA_GHOST_SKIP_COOLDOWN: return "GHOST_SKIP_COOLDOWN";
	case DMRT_PA_SCAN_CANDIDATE: return "SCAN_CANDIDATE";
	case DMRT_PA_SCAN_SKIP_COOLDOWN: return "SCAN_SKIP_COOLDOWN";
	case DMRT_PA_SCAN_SKIP_NOT_SMR: return "SCAN_SKIP_NOT_SMR";
	case DMRT_PA_SCAN_SKIP_HEAT_MIN: return "SCAN_SKIP_HEAT_MIN";
	case DMRT_PA_GATE_REJECT: return "GATE_REJECT";
	case DMRT_PA_SWAP_ATTEMPT: return "SWAP_ATTEMPT";
	case DMRT_PA_SWAP_VETO: return "SWAP_VETO";
	case DMRT_PA_ENQUEUE: return "ENQUEUE";
	case DMRT_PA_ENQUEUE_FAIL: return "ENQUEUE_FAIL";
	case DMRT_PA_START: return "START";
	case DMRT_PA_RETRY: return "RETRY";
	case DMRT_PA_MAP_PUBLISHED: return "MAP_PUBLISHED";
	case DMRT_PA_ABORT: return "ABORT";
	case DMRT_PA_GIVE_UP: return "GIVE_UP";
	default: return "UNKNOWN";
	}
}

static const char *reclaim_action_name(unsigned int a)
{
	switch (a) {
	case DMRT_RA_CANDIDATE: return "CANDIDATE";
	case DMRT_RA_START: return "START";
	case DMRT_RA_COPY_DONE: return "COPY_DONE";
	case DMRT_RA_RETIRE: return "RETIRE";
	case DMRT_RA_ERROR: return "ERROR";
	case DMRT_RA_REUSE: return "REUSE";
	default: return "UNKNOWN";
	}
}

static const char *origin_name(unsigned int o)
{
	switch (o) {
	case DMRT_ORIGIN_GHOST: return "GHOST";
	case DMRT_ORIGIN_HEAT: return "HEAT";
	case DMRT_ORIGIN_SWAP: return "SWAP";
	case DMRT_ORIGIN_RECLAIM: return "RECLAIM";
	default: return "UNKNOWN";
	}
}

static const char *reason_name(unsigned int r)
{
	switch (r) {
	case DMRT_REASON_NONE: return "NONE";
	case DMRT_REASON_HEAT: return "HEAT";
	case DMRT_REASON_GHOST: return "GHOST";
	case DMRT_REASON_SWAP: return "SWAP";
	case DMRT_REASON_BATCH: return "BATCH";
	case DMRT_REASON_GATE: return "GATE";
	case DMRT_REASON_COOLDOWN: return "COOLDOWN";
	case DMRT_REASON_NOT_SMR: return "NOT_SMR";
	case DMRT_REASON_HEAT_MIN: return "HEAT_MIN";
	case DMRT_REASON_VETO: return "VETO";
	case DMRT_REASON_CACHE: return "CACHE";
	case DMRT_REASON_RECLAIM: return "RECLAIM";
	case DMRT_REASON_QUEUED: return "QUEUED";
	case DMRT_REASON_FULL: return "FULL";
	case DMRT_REASON_OTHER: return "OTHER";
	case DMRT_REASON_EINTR: return "EINTR";
	case DMRT_REASON_ACTIVE: return "ACTIVE";
	default: return "UNKNOWN";
	}
}

/*
 * The promote/reclaim status is a (negative) errno for copy/attempt
 * outcomes; render the common ones as names and keep the number for
 * anything else so a new error path is never hidden by the mapping.
 * Decision actions (notably ENQUEUE_FAIL) carry status 0 and put their
 * reject class in the reason field instead.
 */
static void errno_str(int err, char *buf, size_t len)
{
	const char *name = NULL;

	switch (err) {
	case 0: name = "OK"; break;
	case -EINTR: name = "-EINTR"; break;
	case -EIO: name = "-EIO"; break;
	case -ENOMEM: name = "-ENOMEM"; break;
	case -ENOSPC: name = "-ENOSPC"; break;
	case -EINVAL: name = "-EINVAL"; break;
	case -EBUSY: name = "-EBUSY"; break;
	case -EROFS: name = "-EROFS"; break;
	case -ENODATA: name = "-ENODATA"; break;
	case -EAGAIN: name = "-EAGAIN"; break;
	case -ETIMEDOUT: name = "-ETIMEDOUT"; break;
	default: break;
	}
	if (name)
		snprintf(buf, len, "%s", name);
	else
		snprintf(buf, len, "%d", err);
}

static void print_dispatch(const unsigned char *b)
{
	uint32_t chunk = get32(b + 0), block = get32(b + 4),
		 nr = get32(b + 8);
	unsigned int op = b[12], st = b[13];
	uint16_t flags = get16(b + 14);

	printf("dispatch,chunk=%u,block=%u,nr_blocks=%u,op=%s,status=%s,flags=%u\n",
	       chunk, block, nr, dispatch_op_name(op),
	       dispatch_status_name(st), flags);
}

static void print_promote(const unsigned char *b)
{
	char stbuf[16];

	errno_str((int8_t)b[41], stbuf, sizeof(stbuf));
	printf("promote,req=%" PRIu64 ",chunk=%u,src=%u,dst=%u,bytes=%" PRIu64
	       ",heat=%u,score=%d,retry=%u,action=%s,origin=%s,reason=%s,"
	       "status=%s\n",
	       get64(b + 0), get32(b + 8), get32(b + 12), get32(b + 16),
	       get64(b + 20), get32(b + 28), (int32_t)get32(b + 32),
	       get16(b + 36), promote_action_name(b[38]),
	       origin_name(b[39]), reason_name(b[40]), stbuf);
}

static void print_reclaim(const unsigned char *b)
{
	char stbuf[16];

	errno_str((int8_t)b[37], stbuf, sizeof(stbuf));
	printf("reclaim,req=%" PRIu64 ",chunk=%u,src=%u,dst=%u,bytes=%" PRIu64
	       ",weight=%u,retry=%u,action=%s,origin=%s,reason=%s,status=%s\n",
	       get64(b + 0), get32(b + 8), get32(b + 12), get32(b + 16),
	       get64(b + 20), get32(b + 28), get16(b + 32),
	       reclaim_action_name(b[34]), origin_name(b[35]),
	       reason_name(b[36]), stbuf);
}

static int cmd_decode(int argc, char **argv)
{
	const char *file;
	FILE *f;
	unsigned char hdr[DMRT_FILE_HDR_SIZE];
	unsigned char rec[DMRT_MAX_RECORD_SIZE];
	uint64_t count = 0;
	uint32_t magic, endian, max_record;
	uint16_t file_version, header_size;
	uint64_t instance_id, session_id, session_generation, start_ns, end_ns;
	size_t n;

	if (argc < 2) {
		fprintf(stderr, "usage: dmrt-trace decode FILE\n");
		return 2;
	}
	file = argv[1];
	f = fopen(file, "rb");
	if (!f)
		die("open %s: %s", file, strerror(errno));
	n = fread(hdr, 1, sizeof(hdr), f);
	if (n != sizeof(hdr)) {
		if (n == 0 && feof(f))
			die("empty file (missing file header)");
		die("truncated file header (%zu of %u bytes)", n,
		    DMRT_FILE_HDR_SIZE);
	}
	magic = get32(hdr + 0);
	file_version = get16(hdr + 4);
	header_size = get16(hdr + 6);
	endian = get32(hdr + 12);
	instance_id = get64(hdr + 16);
	session_id = get64(hdr + 24);
	session_generation = get64(hdr + 32);
	start_ns = get64(hdr + 40);
	end_ns = get64(hdr + 48);
	max_record = get32(hdr + 56);
	if (magic != DMRT_FILE_MAGIC)
		die("bad file magic");
	if (file_version != DMRT_FILE_SCHEMA_VERSION)
		die("unsupported file schema %u", file_version);
	if (header_size != DMRT_FILE_HDR_SIZE)
		die("bad header size %u", header_size);
	if (endian != DMRT_ENDIAN_LITTLE)
		die("unsupported file endian 0x%08x", endian);
	if (max_record > sizeof(rec) || max_record < DMRT_REC_HDR_SIZE)
		die("bad max_record_size %u", max_record);
	printf("metadata,instance=%llu,session=%llu,generation=%llu,"
	       "start=%llu,end=%llu\n",
	       (unsigned long long)instance_id,
	       (unsigned long long)session_id,
	       (unsigned long long)session_generation,
	       (unsigned long long)start_ns,
	       (unsigned long long)end_ns);
	while ((n = fread(rec, 1, DMRT_REC_HDR_SIZE, f)) != 0) {
		uint16_t type, len;
		unsigned int body_len;
		unsigned int flags;
		uint64_t ts_ns;
		uint32_t cpu, reserved;
		uint64_t rec_instance, seq;

		if (n != DMRT_REC_HDR_SIZE)
			die("truncated record header (%zu of %u bytes)",
			    n, DMRT_REC_HDR_SIZE);
		type = get16(rec + 0);
		len = get16(rec + 2);
		flags = get32(rec + 4);
		ts_ns = get64(rec + 8);
		cpu = get32(rec + 16);
		reserved = get32(rec + 20);
		rec_instance = get64(rec + 24);
		seq = get64(rec + 32);
		(void)flags;
		(void)reserved;
		body_len = dmrt_body_size(type);
		if (!body_len || len != DMRT_REC_HDR_SIZE + body_len ||
		    len > max_record)
			die("bad record header (type=%u len=%u)", type, len);
		n = fread(rec + DMRT_REC_HDR_SIZE, 1, body_len, f);
		if (n != body_len)
			die("truncated record body (%zu of %u bytes)",
			    n, body_len);
		if (rec_instance != instance_id)
			die("record instance mismatch");
		printf("record,type=%s,seq=%llu,cpu=%u,ts=%llu,",
		       trace_type_name(type), (unsigned long long)seq, cpu,
		       (unsigned long long)ts_ns);
		if (type == DMRT_EV_DISPATCH)
			print_dispatch(rec + DMRT_REC_HDR_SIZE);
		else if (type == DMRT_EV_PROMOTE)
			print_promote(rec + DMRT_REC_HDR_SIZE);
		else if (type == DMRT_EV_RECLAIM)
			print_reclaim(rec + DMRT_REC_HDR_SIZE);
		count++;
	}
	if (ferror(f))
		die("read error");
	fclose(f);
	fprintf(stderr, "decoded %" PRIu64 " records\n", count);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		collect_usage();
		return 2;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	atexit(cleanup_session);
	if (!strcmp(argv[1], "collect"))
		return cmd_collect(argc - 1, argv + 1);
	if (!strcmp(argv[1], "decode"))
		return cmd_decode(argc - 1, argv + 1);
	collect_usage();
	return 2;
}
