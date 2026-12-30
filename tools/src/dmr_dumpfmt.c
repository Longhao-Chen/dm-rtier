// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * This file is part of dm-rtier tools.
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Pure formatting/parsing helpers for dmradm --dump and --status: zone
 * role classification, JSON string escaping and the "tier" status
 * segment token parser. No I/O and no global state, so the unit tests
 * (tests/unit) can exercise this file directly.
 */
#include "dmr_internal.h"

#include <stdio.h>
#include <string.h>

const char *dmr_dump_role_name(enum dmr_dump_role role)
{
	switch (role) {
	case DMR_DUMP_ROLE_META_SET0:
		return "meta-set0";
	case DMR_DUMP_ROLE_META_SET1:
		return "meta-set1";
	case DMR_DUMP_ROLE_TERTIARY_CKPT:
		return "tertiary+ckpt";
	case DMR_DUMP_ROLE_CACHE:
		return "cache";
	case DMR_DUMP_ROLE_BUFFER:
		return "buffer";
	case DMR_DUMP_ROLE_DATA:
		return "data";
	case DMR_DUMP_ROLE_READONLY:
		return "readonly";
	case DMR_DUMP_ROLE_OFFLINE:
		return "offline";
	case DMR_DUMP_ROLE_RUNT:
		return "runt";
	case DMR_DUMP_ROLE_FREE:
		return "free";
	case DMR_DUMP_ROLE_SHADOW_RESIDUE:
		return "shadow-residue";
	default:
		return "unknown";
	}
}

/*
 * Classify one zone by what the on-disk metadata says about it. The
 * reclaim reserve is intentionally absent (see the enum comment in
 * dmr_internal.h): unmapped sequential zones are reported as "free".
 *
 * Zone ids 0..nr_zoned_zones-1 belong to the zoned device and the rest
 * to the regular device, which is what the geometry, the metadata zone
 * extent and the chunk mapping checks below rely on.
 */
enum dmr_dump_role dmr_dump_zone_role(struct dmr_dev *dev,
				      struct blk_zone *zone,
				      const struct dmr_dump_geo *geo,
				      const struct dmr_dump_map_view *map)
{
	unsigned int id = dmr_zone_id(dev, zone);
	unsigned int c;

	if (dmr_zone_cond(zone) == BLK_ZONE_COND_READONLY)
		return DMR_DUMP_ROLE_READONLY;
	if (dmr_zone_cond(zone) == BLK_ZONE_COND_OFFLINE)
		return DMR_DUMP_ROLE_OFFLINE;
	if (dmr_zone_is_runt(dev, zone))
		return DMR_DUMP_ROLE_RUNT;

	/*
	 * The first zone of the zoned device carries the tertiary super
	 * block and both checkpoint slots; it has no data bitmap.
	 */
	if (dmr_zone_is_tertiary(dev, zone))
		return DMR_DUMP_ROLE_TERTIARY_CKPT;

	/* The two metadata sets occupy consecutive cache zones starting
	 * at the first cache zone. */
	if (geo->valid) {
		unsigned int sb_zone = dmr_block_zone_id(dev, geo->sb_block);
		unsigned int set1 = sb_zone + geo->nr_meta_zones;

		if (id >= sb_zone && id < set1)
			return DMR_DUMP_ROLE_META_SET0;
		if (id >= set1 && id < set1 + geo->nr_meta_zones)
			return DMR_DUMP_ROLE_META_SET1;
	}

	/* A chunk's data zone, then its write buffer. */
	if (map->valid) {
		for (c = 0; c < map->nr_chunks; c++) {
			if (map->dzone_id[c] == id)
				return DMR_DUMP_ROLE_DATA;
			if (map->bzone_id[c] == id)
				return DMR_DUMP_ROLE_BUFFER;
		}
	}

	if (dmr_zone_is_cache(dev, zone))
		return DMR_DUMP_ROLE_CACHE;

	return DMR_DUMP_ROLE_FREE;
}

/*
 * Escape a string for inclusion in a JSON string literal. Returns the
 * length the escaped text would need (excluding the terminating NUL);
 * at most size bytes (including the NUL) are written to dst.
 */
int dmr_dump_json_escape(const char *src, char *dst, size_t size)
{
	size_t need = 0, o = 0, i, len = strlen(src);

	for (i = 0; i < len; i++) {
		unsigned char ch = src[i];
		size_t n = 1;

		if (ch == '"' || ch == '\\' ||
		    ch == '\b' || ch == '\f' || ch == '\n' ||
		    ch == '\r' || ch == '\t')
			n = 2;
		else if (ch < 0x20)
			n = 6;

		if (o + n + 1 <= size) {
			if (n == 1) {
				dst[o++] = ch;
			} else if (n == 2) {
				dst[o++] = '\\';
				dst[o++] = (ch == '"') ? '"' :
					    (ch == '\\') ? '\\' :
					    (ch == '\b') ? 'b' :
					    (ch == '\f') ? 'f' :
					    (ch == '\n') ? 'n' :
					    (ch == '\r') ? 'r' : 't';
			} else {
				o += snprintf(dst + o, size - o,
					      "\\u%04x", ch);
			}
		}
		need += n;
	}

	if (o < size)
		dst[o] = '\0';

	return (int)need;
}

/*
 * Parse the --status "tier" debug segment from a strtok tokenizer
 * state: "hwm N free N gated yes|no [cache-weight N bzone-weight N
 * cache-free N]". The kernel appends this segment after weight-sum;
 * the caller has already consumed the "tier" token and passes the
 * tokenizer state on. The byte-accounting tail is an append-only
 * extension: an older kernel simply does not emit it and the base
 * segment still parses (weights_seen stays false). Pure (no I/O, no
 * globals). The next unconsumed token is handed back through *tok so
 * the caller can continue with the following segment.
 *
 * Return 0 on success, 1 when the tokens run out before a complete
 * segment - the caller then treats the segment as absent (an older or
 * degenerate kernel module simply does not emit it) - and -1 on a
 * malformed segment, which the caller reports as a parse failure like
 * for any other fixed segment.
 */
int dmr_status_parse_tier(char **save, char **tok,
			  struct dmr_status_tier *t)
{
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "hwm") != 0)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (sscanf(*tok, "%u", &t->hwm) != 1)
		return -1;

	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "free") != 0)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (sscanf(*tok, "%u", &t->free_pct) != 1)
		return -1;

	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "gated") != 0)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "yes") == 0)
		t->gated = true;
	else if (strcmp(*tok, "no") == 0)
		t->gated = false;
	else
		return -1;

	/* Optional byte-accounting extension. Peek the next token: it
	 * is the next segment (or NULL) on an older kernel. */
	*tok = strtok_r(NULL, " ", save);
	if (!*tok || strcmp(*tok, "cache-weight") != 0)
		return 0;

	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (sscanf(*tok, "%llu", &t->cache_weight) != 1)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "bzone-weight") != 0)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (sscanf(*tok, "%llu", &t->bzone_weight) != 1)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "cache-free") != 0)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (sscanf(*tok, "%llu", &t->cache_free) != 1)
		return -1;
	t->weights_seen = true;

	*tok = strtok_r(NULL, " ", save);

	return 0;
}

/*
 * Parse the --status "promote" debug segment (see dmr_internal.h for
 * the contract and the token list). The eff-* tokens carry an "eff-"
 * prefix precisely so they cannot be confused with the counter token
 * "ghost" of this segment or the surrounding ones; the lenient parser
 * would otherwise mis-consume and succeed silently.
 */
int dmr_status_parse_promote(char **save, char **tok,
			     struct dmr_status_promote *p)
{
	char *t;
	unsigned int h;

#define COUNTER(label, field)						\
	do {								\
		t = strtok_r(NULL, " ", save);				\
		if (!t)							\
			return 1;					\
		if (strcmp(t, (label)) != 0)				\
			return -1;					\
		t = strtok_r(NULL, " ", save);				\
		if (!t)							\
			return 1;					\
		if (sscanf(t, "%llu", &(field)) != 1)			\
			return -1;					\
	} while (0)

	COUNTER("scans", p->scans);
	COUNTER("moved", p->moved);
	COUNTER("ghost", p->ghost);
	COUNTER("submits", p->submits);
	COUNTER("retries", p->retries);
	COUNTER("aborts", p->aborts);
	COUNTER("cooldowns", p->cooldowns);
	COUNTER("gated", p->gated);
	COUNTER("alloc_fail", p->alloc_fail);
	COUNTER("heat-sum", p->heat_sum);

#undef COUNTER

#define PARSE_FLAG(label, field)					\
	do {								\
		t = strtok_r(NULL, " ", save);				\
		if (!t)							\
			return 1;					\
		if (strcmp(t, (label)) != 0)				\
			return -1;					\
		t = strtok_r(NULL, " ", save);				\
		if (!t)							\
			return 1;					\
		if (strcmp(t, "on") == 0 || strcmp(t, "open") == 0)	\
			(field) = true;					\
		else if (strcmp(t, "off") == 0 ||			\
			 strcmp(t, "closed") == 0)			\
			(field) = false;				\
		else							\
			return -1;					\
	} while (0)

	PARSE_FLAG("eff-ghost", p->eff_ghost);
	PARSE_FLAG("eff-heat", p->eff_heat);
	PARSE_FLAG("eff-gate", p->gate_open);

#undef PARSE_FLAG

	t = strtok_r(NULL, " ", save);
	if (!t)
		return 1;
	if (strcmp(t, "degraded") != 0)
		return -1;
	t = strtok_r(NULL, " ", save);
	if (!t)
		return 1;
	if (strcmp(t, "yes") == 0)
		p->degraded = true;
	else if (strcmp(t, "no") == 0)
		p->degraded = false;
	else
		return -1;

	/* Optional append-only extension: queue occupancy, resident
	 * target count, the give-up/error/drop/drain counters, the
	 * scan-side gate counter and the suspend flag. Peek the next
	 * token: it is NULL (or nothing we know) on an older kernel.
	 * The tokenizer cannot peek without consuming, so hand the
	 * consumed token back through *tok for the caller to continue. */
	t = strtok_r(NULL, " ", save);
	if (!t || strcmp(t, "queued") != 0) {
		*tok = t;
		return 0;
	}

	/* t is the "queued" label; parse its value, then the rest. */
	t = strtok_r(NULL, " ", save);
	if (!t)
		return 1;
	if (sscanf(t, "%llu", &p->queued) != 1)
		return -1;

#define COUNTER(label, field)						\
	do {								\
		t = strtok_r(NULL, " ", save);				\
		if (!t)							\
			return 1;					\
		if (strcmp(t, (label)) != 0)				\
			return -1;					\
		t = strtok_r(NULL, " ", save);				\
		if (!t)							\
			return 1;					\
		if (sscanf(t, "%llu", &(field)) != 1)			\
			return -1;					\
	} while (0)

	COUNTER("resident", p->resident);
	COUNTER("gave-up", p->gave_up);
	COUNTER("promote-err", p->promote_err);
	COUNTER("ghost-drops", p->ghost_drops);
	COUNTER("drained", p->drained);
	COUNTER("gated-scan", p->gated_scan);

#undef COUNTER

	t = strtok_r(NULL, " ", save);
	if (!t)
		return 1;
	if (strcmp(t, "suspended") != 0)
		return -1;
	t = strtok_r(NULL, " ", save);
	if (!t)
		return 1;
	if (strcmp(t, "yes") == 0)
		p->suspended = true;
	else if (strcmp(t, "no") == 0)
		p->suspended = false;
	else
		return -1;
	p->ext_seen = true;

	/* Observability-gap extension (append-only tail): the
	 * batch enqueue failure and the ghost hit-on-promoting/cooldown
	 * skips. Absent on kernels without them. */
	t = strtok_r(NULL, " ", save);
	if (t && strcmp(t, "batch-enq-fail") == 0) {
		t = strtok_r(NULL, " ", save);
		if (!t)
			return 1;
		if (sscanf(t, "%llu", &p->batch_enq_fail) != 1)
			return -1;

		t = strtok_r(NULL, " ", save);
		if (!t || strcmp(t, "ghost-hit-promoting") != 0)
			return -1;
		t = strtok_r(NULL, " ", save);
		if (!t)
			return 1;
		if (sscanf(t, "%llu", &p->ghost_hit_promoting) != 1)
			return -1;

		t = strtok_r(NULL, " ", save);
		if (!t || strcmp(t, "ghost-hit-cooldown") != 0)
			return -1;
		t = strtok_r(NULL, " ", save);
		if (!t)
			return 1;
		if (sscanf(t, "%llu", &p->ghost_hit_cooldown) != 1)
			return -1;

		p->enq_ext_seen = true;
		/* Advance past the last new counter to the "heat-hist"
		 * label (or the next segment's token). */
		t = strtok_r(NULL, " ", save);
	}

	/* Heat snapshot extension (append-only tail): absent on
	 * kernels without it. */
	if (!t || strcmp(t, "heat-hist") != 0) {
		*tok = t;
		return 0;
	}
	for (h = 0; h < DMR_HEAT_HIST_BUCKETS; h++) {
		t = strtok_r(NULL, " ", save);
		if (!t)
			return 1;
		if (sscanf(t, "%u", &p->heat_hist[h]) != 1)
			return -1;
	}

	t = strtok_r(NULL, " ", save);
	if (!t || strcmp(t, "heat-top") != 0) {
		*tok = t;
		return 0;
	}

	p->heat_top_nr = 0;
	while (p->heat_top_nr < 16 &&
	       (t = strtok_r(NULL, " ", save)) != NULL) {
		unsigned int chunk, heat;

		if (sscanf(t, "%u:%u", &chunk, &heat) != 2)
			break;
		p->heat_top[p->heat_top_nr].chunk = chunk;
		p->heat_top[p->heat_top_nr].heat = heat;
		p->heat_top_nr++;
	}
	p->heat_ext_seen = true;

	/* When the array fills exactly (16 pairs), the loop exits on the
	 * count bound without consuming the terminator token (the next
	 * segment, e.g. "shadow-obs"); *tok would then point at the last
	 * "chunk:heat" pair and every subsequent segment (shadow-obs /
	 * shadow / bio-path / cw-work / pathb / migrate) would be silently
	 * dropped. Consume the terminator so the caller keeps parsing. */
	if (p->heat_top_nr == 16)
		t = strtok_r(NULL, " ", save);

	*tok = t;

	return 0;
}

/*
 * Parse the --status "shadow-obs" debug segment: "reads N writes N
 * discards N", the unconditional cache hit-rate observation. Same
 * contract as dmr_status_parse_tier() (0 = parsed, 1 = tokens ran out
 * = absent, -1 = malformed). The next unconsumed token is handed back
 * through *tok so the caller can continue with the "shadow" segment.
 */
int dmr_status_parse_shadow_obs(char **save, char **tok,
				struct dmr_status_shadow_obs *s)
{
#define OBS(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%llu", &(field)) != 1)		\
			return -1;					\
	} while (0)

	OBS("reads", s->reads);
	OBS("writes", s->writes);
	OBS("discards", s->discards);
#undef OBS

	/* smr-reads/smr-writes are append-only (absent on older
	 * kernels, which hand straight to the next segment token). */
	*tok = strtok_r(NULL, " ", save);
	if (*tok && strcmp(*tok, "smr-reads") == 0) {
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%llu", &s->smr_reads) != 1)
			return -1;
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (strcmp(*tok, "smr-writes") != 0)
			return -1;
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%llu", &s->smr_writes) != 1)
			return -1;
		s->misses_seen = true;
		*tok = strtok_r(NULL, " ", save);
	}

	return 0;
}

/*
 * Parse the --status "shadow" debug segment:
 * "held N evictions N invals N reaped N eff on|off". Same contract;
 * the "shadow" token was consumed by the caller (note it must be
 * tested before the "shadow-obs" test: "shadow" is not a prefix of
 * "shadow-obs" under strtok, but the caller compares whole tokens, so
 * order does not matter - both are matched exactly). The next
 * unconsumed token (the "bio-path" segment, or NULL) is handed back
 * through *tok so the caller can continue.
 */
int dmr_status_parse_shadow(char **save, char **tok,
			    struct dmr_status_shadow *s)
{
#define CNT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%llu", &(field)) != 1)		\
			return -1;					\
	} while (0)

	CNT("held", s->held);
	CNT("evictions", s->evictions);
	CNT("invals", s->invals);
	CNT("reaped", s->reaped);
#undef CNT

	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "eff") != 0)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "on") == 0)
		s->eff = true;
	else if (strcmp(*tok, "off") == 0)
		s->eff = false;
	else
		return -1;

	/*
	 * Optional append-only tail: "poisoned <N>". Absent (older
	 * kernel / never quarantined) is not a failure.
	 */
	*tok = strtok_r(NULL, " ", save);
	if (*tok && strcmp(*tok, "poisoned") == 0) {
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%llu", &s->poisoned) != 1)
			return -1;
		s->has_poisoned = true;
		*tok = strtok_r(NULL, " ", save);
	}

	return 0;
}

/*
 * Parse the --status "bio-path" debug segment (the append-only tail
 * of the debug extension, appended after the shadow segments):
 * "fast N slow N defer N defer-write N inline_us N". Same contract
 * as dmr_status_parse_tier(); the "bio-path" token was consumed by
 * the caller and the next unconsumed token is handed back through
 * *tok so the caller can continue.
 */
int dmr_status_parse_biopath(char **save, char **tok,
			     struct dmr_status_biopath *b)
{
#define CNT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%llu", &(field)) != 1)		\
			return -1;					\
	} while (0)

	CNT("fast", b->fast);
	CNT("slow", b->slow);
	CNT("defer", b->defer);
	CNT("defer-write", b->defer_write);
	CNT("inline_us", b->inline_us);
#undef CNT

	*tok = strtok_r(NULL, " ", save);

	return 0;
}

/*
 * Parse the --status "cw-work" debug segment (the append-only tail,
 * after "bio-path"): "create N reuse N collide N destroy N". Same
 * contract; the "cw-work" token was consumed by the caller and the
 * next unconsumed token is handed back through *tok.
 */
int dmr_status_parse_cwwork(char **save, char **tok,
			    struct dmr_status_cwwork *c)
{
#define CNT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%llu", &(field)) != 1)		\
			return -1;					\
	} while (0)

	CNT("create", c->create);
	CNT("reuse", c->reuse);
	CNT("collide", c->collide);
	CNT("destroy", c->destroy);
#undef CNT

	*tok = strtok_r(NULL, " ", save);

	return 0;
}

/*
 * Parse the --status "pathb" debug segment (the append-only tail,
 * after "cw-work"): "readers-hi N writers-hi N". Same contract;
 * the "pathb" token was consumed by the caller and the next unconsumed
 * token is handed back through *tok.
 */
int dmr_status_parse_pathb(char **save, char **tok,
			   struct dmr_status_pathb *p)
{
#define CNT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%llu", &(field)) != 1)		\
			return -1;					\
	} while (0)

	CNT("readers-hi", p->readers_peak);
	CNT("writers-hi", p->writers_peak);
#undef CNT

	*tok = strtok_r(NULL, " ", save);

	return 0;
}

int dmr_status_parse_migrate(char **save, char **tok,
			     struct dmr_status_migrate *m)
{
#define CNT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%llu", &(field)) != 1)		\
			return -1;					\
	} while (0)

	CNT("promoted", m->promoted);
	CNT("swapped", m->swapped);
	CNT("cooldown-skip", m->cooldown_skip);
	CNT("no-candidate", m->no_candidate);
#undef CNT

	/* vetoed is append-only (absent on older kernels, which
	 * go straight from no-candidate to emergency). */
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "vetoed") == 0) {
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%llu", &m->vetoed) != 1)
			return -1;
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
	}

	/* Swap observability tokens are append-only (absent on
	 * older kernels, which go straight from vetoed to ssd-read-sectors /
	 * emergency). */
	if (strcmp(*tok, "swap-attempt") == 0) {
		/* The "swap-attempt" label is already in *tok (consumed by
		 * the vetoed block); read its value, then the six
		 * label/value pairs that follow. */
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%llu", &m->swap_attempts) != 1)
			return -1;
#define SWCNT(label, field)						\
		do {							\
			*tok = strtok_r(NULL, " ", save);		\
			if (!*tok)					\
				return 1;				\
			if (strcmp(*tok, (label)) != 0)			\
				return -1;				\
			*tok = strtok_r(NULL, " ", save);		\
			if (!*tok)					\
				return 1;				\
			if (sscanf(*tok, "%llu", &(field)) != 1)	\
				return -1;				\
		} while (0)
		SWCNT("swap-enq-fail", m->swap_enq_fail);
		SWCNT("swap-enq-cache", m->swap_enq_fail_cache);
		SWCNT("swap-enq-reclaim", m->swap_enq_fail_reclaim);
		SWCNT("swap-enq-queued", m->swap_enq_fail_queued);
		SWCNT("swap-enq-full", m->swap_enq_fail_full);
		SWCNT("swap-enq-other", m->swap_enq_fail_other);
#undef SWCNT
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
	}

	/* ssd-read-sectors/ssd-write-sectors are append-only
	 * (absent on older kernels, which go straight from vetoed to
	 * emergency). */
	if (strcmp(*tok, "ssd-read-sectors") == 0) {
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%llu", &m->ssd_read_sectors) != 1)
			return -1;
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (strcmp(*tok, "ssd-write-sectors") != 0)
			return -1;
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%llu", &m->ssd_write_sectors) != 1)
			return -1;
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
	}

	/* emergency <yes|no> */
	if (strcmp(*tok, "emergency") != 0)
		return -1;
	*tok = strtok_r(NULL, " ", save);
	if (!*tok)
		return 1;
	if (strcmp(*tok, "yes") == 0)
		m->emergency = true;
	else if (strcmp(*tok, "no") == 0)
		m->emergency = false;
	else
		return -1;

	*tok = strtok_r(NULL, " ", save);

	return 0;
}

/*
 * Parse the "param" status segment: 18 unsigned
 * key/value pairs. Absent keys report seen=false without failing the
 * whole status parse, so an old kernel without the segment still
 * parses (the caller falls back to sysfs for those).
 */
int dmr_status_parse_params(char **save, char **tok,
			    struct dmr_status_params *p)
{
#define UINT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%u", &(field)) != 1)			\
			return -1;					\
	} while (0)

	UINT("tier_enable", p->tier_enable);
	UINT("tier_promote_ghost", p->tier_promote_ghost);
	UINT("tier_promote_heat", p->tier_promote_heat);
	UINT("tier_shadow", p->tier_shadow);
	UINT("tier_shadow_pressure", p->tier_shadow_pressure);
	UINT("tier_promote_free_hwm", p->tier_promote_free_hwm);
	UINT("tier_promote_heat_min", p->tier_promote_heat_min);
	UINT("migrate_batch", p->migrate_batch);
	UINT("tier_heat_age_period", p->tier_heat_age_period);
	UINT("reclaim_cache_free_hwm", p->reclaim_cache_free_hwm);
	UINT("reclaim_heartbeat", p->reclaim_heartbeat);
	UINT("migrate_emergency_free_hwm", p->migrate_emergency_free_hwm);
	UINT("discard_batch_count", p->discard_batch_count);
	UINT("ckpt_disable", p->ckpt_disable);
	UINT("ckpt_interval_ms", p->ckpt_interval_ms);
	UINT("lru_throttle_hz", p->lru_throttle_hz);
	UINT("flush_period", p->flush_period);
	UINT("copy_throttle", p->copy_throttle);
#undef UINT

	/*
	 * swap_heat_margin (append-only tail, absent on kernels without
	 * it): peek the next token - when it is not the extension label
	 * (an old kernel whose param segment ends at copy_throttle), hand
	 * it back to the caller so the parse continues with the next
	 * segment (qos). Same pattern as the promote heat-hist tail.
	 */
	*tok = strtok_r(NULL, " ", save);
	if (*tok && strcmp(*tok, "swap_heat_margin") == 0) {
		*tok = strtok_r(NULL, " ", save);
		if (!*tok)
			return 1;
		if (sscanf(*tok, "%u", &p->swap_heat_margin) != 1)
			return -1;
		*tok = strtok_r(NULL, " ", save);
	}
	/* else *tok already holds the next segment's label (e.g. "qos")
	 * or NULL - the caller continues from *tok. */

	return 0;
}

/*
 * Pure parser for the "qos" segment, same contract as
 * dmr_status_parse_params(). Each entry is a label ("reclaim0",
 * "reclaim1", "promote") followed by "class N throttle N jobs N".
 */
int dmr_status_parse_qos(char **save, char **tok, struct dmr_status_qos *q)
{
#define UINT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%u", &(field)) != 1)			\
			return -1;					\
	} while (0)
#define ENTRY(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		UINT("class", (field).qos_class);			\
		UINT("throttle", (field).throttle);			\
		UINT("jobs", (field).num_io_jobs);			\
	} while (0)

	ENTRY("reclaim0", q->reclaim[0]);
	ENTRY("reclaim1", q->reclaim[1]);
	ENTRY("promote", q->promote);
#undef ENTRY
#undef UINT

	*tok = strtok_r(NULL, " ", save);

	return 0;
}

/*
 * Pure parser for the "geometry" segment (see dmr_internal.h). The two
 * names are copied through a bounded buffer: an unknown/oversized name is
 * a malformed segment (-1), never a truncated value that would print as a
 * different geometry source.
 */
int dmr_status_parse_geometry(char **save, char **tok,
			      struct dmr_status_geometry *g)
{
#define UINT(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (sscanf(*tok, "%u", &(field)) != 1)			\
			return -1;					\
	} while (0)
#define NAME(label, field)						\
	do {								\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strcmp(*tok, (label)) != 0)				\
			return -1;					\
		*tok = strtok_r(NULL, " ", save);			\
		if (!*tok)						\
			return 1;					\
		if (strlen(*tok) >= sizeof(field))			\
			return -1;					\
		strcpy(field, *tok);					\
	} while (0)

	UINT("zone-blocks", g->zone_nr_blocks);
	UINT("zone-mb", g->zone_mb);
	NAME("src", g->src);
	NAME("secondary", g->secondary);
#undef NAME
#undef UINT

	*tok = strtok_r(NULL, " ", save);

	return 0;
}

/*
 * Display row range of the power-law heat histogram. The row split
 * points mirror the 64 lower bounds in shared/dm-rtier-tier-heat.h
 * (8 rows x 8 buckets); keep them in sync when the bucket formula
 * changes. Pure formatting helper so tests/unit can pin every row.
 */
void dmr_heat_hist_row_range(unsigned int row, unsigned int *lo,
			     unsigned int *hi)
{
	static const unsigned int row_lo[DMR_HEAT_HIST_ROWS] = {
		0, 101, 788, 2789, 6960, 14252, 25700, 42406
	};
	static const unsigned int row_hi[DMR_HEAT_HIST_ROWS] = {
		100, 787, 2788, 6959, 14251, 25699, 42405, 65535
	};

	if (row >= DMR_HEAT_HIST_ROWS) {
		*lo = *hi = 0;
		return;
	}
	*lo = row_lo[row];
	*hi = row_hi[row];
}

/*
 * Format a byte count for the human-readable status output: auto-scale
 * to K/M/G/T (1024-based, 3 decimals) above 1 KiB, plain "N B" below.
 * Display-only: the JSON output keeps the exact byte count, so the
 * machine-readable side never round-trips through this formatting.
 */
const char *dmr_fmt_bytes(unsigned long long bytes, char *buf, size_t size)
{
	static const char units[] = "KMGTPE";
	double v = (double)bytes;
	int i = -1;

	if (bytes < 1024) {
		snprintf(buf, size, "%llu B", bytes);
		return buf;
	}
	do {
		v /= 1024.0;
		i++;
	} while (v >= 1024.0 && i < 5);
	snprintf(buf, size, "%.3f%c", v, units[i]);

	return buf;
}
