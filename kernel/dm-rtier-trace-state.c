// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * Per-instance trace state: instance debugfs directory, exclusive session
 * control, producer references and raw tracepoint emission.
 *
 * P0 dispatch semantics: rtier_map() snapshots the session triple and
 * fields before the chunk-work hand-off; the event is emitted after the
 * hand-off with that snapshot. Emission tries to pin the session the
 * snapshot names; if that session is no longer the active one the event is
 * dropped and is not numbered. stop() only waits for producers that have
 * entered this emission region, not for an entire map invocation.
 */
#include "dm-rtier-internal.h"
#include "dm-rtier-trace-events.h"
#include "dm-rtier-trace-state.h"

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/jump_label.h>
#include <linux/ktime.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define RTIER_TRACE_LEASE_MS	(10 * HZ)
#define RTIER_TRACE_LEASE_MAX	(30 * HZ)
#define RTIER_TRACE_STOP_WAIT	(5 * HZ)
#define RTIER_TRACE_CMD_LEN	128

/* Test-only: drop one dispatch/event after numbering it, so the tail-loss
 * check (final_seq > decoded records) is exercisable. Restored by tests. */
static unsigned int tier_debug_trace_drop_last;
module_param(tier_debug_trace_drop_last, uint, 0644);
static unsigned int tier_debug_trace_key_delay_ms;
module_param(tier_debug_trace_key_delay_ms, uint, 0644);
MODULE_PARM_DESC(tier_debug_trace_key_delay_ms,
		 "test-only: delay after STOPPING before key revoke");
MODULE_PARM_DESC(tier_debug_trace_drop_last,
		 "Debug: drop the next numbered trace event from the ring");

enum rtier_trace_mode {
	RTIER_TRACE_OFF,
	RTIER_TRACE_PREPARED,
	RTIER_TRACE_ACTIVE,
	RTIER_TRACE_STOPPING,
	RTIER_TRACE_DRAINED,
};

struct rtier_trace_state {
	struct rtier_metadata	*zmd;
	struct dentry		*dir;
	dev_t			dev;
	u64			instance_id;

	spinlock_t		lock;
	wait_queue_head_t	wait;
	enum rtier_trace_mode	mode;
	bool			table_active;
	bool			closing;
	u64			session_id;
	u64			session_generation;
	u32			sample_rate;
	atomic_t		producers;
	atomic64_t		event_seq;
	atomic64_t		request_seq;
	bool			keyed;
	u64			keyed_generation;
	bool			dispatch_fast;
	bool			off_in_progress;
	unsigned long		last_heartbeat;
	struct delayed_work	lease_work;
};

static struct dentry *rtier_trace_instances_dir;
static atomic64_t rtier_trace_instance_seq = ATOMIC64_INIT(0);

/* Global "someone is collecting" fast path for rtier_map: y+off must not
 * take the instance lock, read the clock or fill a snapshot on every bio. */
static DEFINE_STATIC_KEY_FALSE(rtier_trace_active_key);
static unsigned int rtier_trace_active_sessions;
static DEFINE_MUTEX(rtier_trace_key_lock);

/*
 * Session state and the global fast-path key must move together. A plain
 * atomic count allows this interleaving:
 *   A (last) dec -> 0, pause; B inc -> 1 (not 0->1, no enable);
 *   A disable -> key off while B is active.
 * Keep count, keyed flag and branch enable/disable under one mutex.
 */
static void rtier_trace_key_activate(struct rtier_trace_state *st,
				     u64 generation)
{
	bool inc = false;

	mutex_lock(&rtier_trace_key_lock);
	spin_lock(&st->lock);
	if (!st->closing && st->mode == RTIER_TRACE_ACTIVE &&
	    st->session_generation == generation && !st->keyed) {
		st->keyed = true;
		st->keyed_generation = generation;
		inc = true;
	}
	spin_unlock(&st->lock);
	if (inc && rtier_trace_active_sessions++ == 0)
		static_branch_enable(&rtier_trace_active_key);
	mutex_unlock(&rtier_trace_key_lock);
}

static void rtier_trace_key_deactivate(struct rtier_trace_state *st,
				       u64 generation)
{
	bool dec = false;

	mutex_lock(&rtier_trace_key_lock);
	spin_lock(&st->lock);
	if (st->keyed && st->keyed_generation == generation) {
		st->keyed = false;
		dec = true;
	}
	spin_unlock(&st->lock);
	if (dec && --rtier_trace_active_sessions == 0)
		static_branch_disable(&rtier_trace_active_key);
	mutex_unlock(&rtier_trace_key_lock);
}

static const char *rtier_trace_mode_name(enum rtier_trace_mode mode)
{
	switch (mode) {
	case RTIER_TRACE_PREPARED:
		return "prepared";
	case RTIER_TRACE_ACTIVE:
		return "active";
	case RTIER_TRACE_STOPPING:
		return "stopping";
	case RTIER_TRACE_DRAINED:
		return "drained";
	default:
		return "off";
	}
}

static bool rtier_trace_arm_lease(struct rtier_trace_state *st)
{
	bool armed = false;

	spin_lock(&st->lock);
	if (!st->closing) {
		armed = true;
		spin_unlock(&st->lock);
		schedule_delayed_work(&st->lease_work, RTIER_TRACE_LEASE_MS);
		return true;
	}
	spin_unlock(&st->lock);
	return armed;
}

static int rtier_trace_wait_producers(struct rtier_trace_state *st)
{
	long left = wait_event_timeout(st->wait,
				       atomic_read(&st->producers) == 0,
				       RTIER_TRACE_STOP_WAIT);

	/* A producer stuck past the timeout means final_seq is not final:
	 * report failure instead of letting stop() pretend the tail is
	 * complete. The collector marks such a run tail_unverified. */
	return left ? 0 : -ETIMEDOUT;
}

static bool rtier_trace_mark_drained(struct rtier_trace_state *st)
{
	bool drained = false;

	spin_lock(&st->lock);
	if (st->mode == RTIER_TRACE_STOPPING &&
	    atomic_read(&st->producers) == 0)
		st->mode = RTIER_TRACE_DRAINED;
	drained = st->mode == RTIER_TRACE_DRAINED;
	spin_unlock(&st->lock);
	return drained;
}

/*
 * Stop a session. STOPPING means "no new producers"; only after the
 * producer count reaches zero does it become DRAINED. off() requires
 * DRAINED, so a timed-out stop can never clear a session while an old
 * producer still holds the shared event_seq.
 */
static int rtier_trace_stop_session(struct rtier_trace_state *st, u64 token,
				    bool enforce_owner)
{
	int ret = 0;

	spin_lock(&st->lock);
	if (enforce_owner && st->session_id != token) {
		ret = -EPERM;
		goto out;
	}
	if (st->mode == RTIER_TRACE_OFF) {
		ret = -EINVAL;
		goto out;
	}
	if (st->mode == RTIER_TRACE_DRAINED) {
		spin_unlock(&st->lock);
		return 0;
	}
	if (st->mode != RTIER_TRACE_PREPARED &&
	    st->mode != RTIER_TRACE_ACTIVE &&
	    st->mode != RTIER_TRACE_STOPPING) {
		ret = -EINVAL;
		goto out;
	}
	{
		bool was_stopping = st->mode == RTIER_TRACE_STOPPING;
		u64 gen = st->session_generation;

		if (!was_stopping) {
			st->mode = RTIER_TRACE_STOPPING;
			smp_store_release(&st->dispatch_fast, false);
		}
		spin_unlock(&st->lock);
		if (!was_stopping && tier_debug_trace_key_delay_ms)
			msleep(tier_debug_trace_key_delay_ms);
		/* An off()+new prepare() may complete while this stop waits;
		 * never revoke the key of a different generation. */
		rtier_trace_key_deactivate(st, gen);
	}

	ret = rtier_trace_wait_producers(st);
	if (ret)
		return ret;
	(void)rtier_trace_mark_drained(st);
	return 0;
out:
	spin_unlock(&st->lock);
	return ret;
}

static int rtier_trace_clear_session(struct rtier_trace_state *st,
				     u64 token, u64 generation, bool from_off)
{
	int ret = 0;

	spin_lock(&st->lock);
	if (st->mode != RTIER_TRACE_DRAINED ||
	    atomic_read(&st->producers) != 0 ||
	    st->session_id != token ||
	    st->session_generation != generation ||
	    (st->off_in_progress && !from_off)) {
		ret = -EBUSY;
	} else {
		st->mode = RTIER_TRACE_OFF;
		st->dispatch_fast = false;
		st->session_id = 0;
		st->sample_rate = 1;
		if (from_off)
			st->off_in_progress = false;
	}
	spin_unlock(&st->lock);
	return ret;
}

/*
 * Lease expiry: stop and reclaim the owner. Runs from a workqueue, so it
 * may sleep waiting for producers. It also reclaims STOPPING/DRAINED
 * sessions whose collector never completed off(), so suspend/reload cannot
 * leave the instance permanently busy. It never clears a live producer.
 */
static void rtier_trace_lease_work(struct work_struct *work)
{
	struct rtier_trace_state *st =
		container_of(work, struct rtier_trace_state, lease_work.work);
	bool expired = false;

	spin_lock(&st->lock);
	if (st->closing || st->mode == RTIER_TRACE_OFF) {
		spin_unlock(&st->lock);
		return;
	}
	if (time_after(jiffies, st->last_heartbeat + RTIER_TRACE_LEASE_MAX))
		expired = true;
	if (!expired) {
		spin_unlock(&st->lock);
		rtier_trace_arm_lease(st);
		return;
	}
	{
		u64 lease_session;
		u64 lease_gen;

		if (st->mode == RTIER_TRACE_PREPARED ||
		    st->mode == RTIER_TRACE_ACTIVE) {
			st->mode = RTIER_TRACE_STOPPING;
			smp_store_release(&st->dispatch_fast, false);
		}
		lease_session = st->session_id;
		lease_gen = st->session_generation;
		spin_unlock(&st->lock);
		rtier_trace_key_deactivate(st, lease_gen);

		if (rtier_trace_wait_producers(st)) {
			pr_warn_ratelimited("dm_rtier trace: lease stop timed out with producers still active\n");
			rtier_trace_arm_lease(st);
			return;
		}
		(void)rtier_trace_mark_drained(st);
		if (rtier_trace_clear_session(st, lease_session, lease_gen, false))
			rtier_trace_arm_lease(st);
	}
}

static bool rtier_trace_enter(struct rtier_trace_state *st,
			      const struct dmrt_trace_snapshot *s,
			      u64 *event_seq, bool *dropped)
{
	u32 sample;

	spin_lock(&st->lock);
	if (st->closing || st->mode != RTIER_TRACE_ACTIVE ||
	    !st->table_active ||
	    st->instance_id != s->instance_id ||
	    st->session_id != s->session_id ||
	    st->session_generation != s->session_generation) {
		spin_unlock(&st->lock);
		return false;
	}
	atomic_inc(&st->producers);
	sample = s->pre_sampled ? 1 : st->sample_rate;
	spin_unlock(&st->lock);

	/* Dispatch sampling already happened in dispatch_snapshot before the
	 * lock/clock. Promote/reclaim retain the in-enter sampling path. */
	if (sample > 1 && get_random_u32_below(sample)) {
		if (atomic_dec_and_test(&st->producers))
			wake_up_all(&st->wait);
		return false;
	}

	*event_seq = (u64)atomic64_inc_return(&st->event_seq);
	*dropped = false;
	if (tier_debug_trace_drop_last) {
		tier_debug_trace_drop_last = 0;
		*dropped = true;
	}
	return true;
}

static void rtier_trace_leave(struct rtier_trace_state *st)
{
	if (atomic_dec_and_test(&st->producers))
		wake_up_all(&st->wait);
}

bool rtier_trace_dispatch_snapshot(struct rtier_metadata *zmd,
				   struct dmrt_trace_snapshot *s)
{
	struct rtier_trace_state *st;
	u32 sample;
	u64 generation;

	if (!static_branch_unlikely(&rtier_trace_active_key))
		return false;
	st = zmd->trace;
	if (!st)
		return false;
	/* Instance-level early reject: the global key only says some target is
	 * collecting. This read-only flag avoids taking A's instance lock for
	 * every bio when A is off and B is active. It is only a fast path; the
	 * real emission path still rechecks mode/session/generation under the
	 * lock in rtier_trace_enter(). */
	if (!smp_load_acquire(&st->dispatch_fast))
		return false;

	/* Sample before taking the instance lock, the clock or a producer
	 * reference. Capture the generation together with the rate and
	 * revalidate both under the lock: a bio that was sampled with A's
	 * rate must never be adopted by a later B session whose own rate
	 * would have skipped it. A sampled-out bio still pays only these
	 * two reads. */
	generation = READ_ONCE(st->session_generation);
	sample = READ_ONCE(st->sample_rate);
	if (sample > 1 && get_random_u32_below(sample))
		return false;

	spin_lock(&st->lock);
	if (st->closing || st->mode != RTIER_TRACE_ACTIVE ||
	    !st->table_active || st->session_generation != generation ||
	    st->sample_rate != sample) {
		spin_unlock(&st->lock);
		return false;
	}
	memset(s, 0, sizeof(*s));
	s->instance_id = st->instance_id;
	s->session_id = st->session_id;
	s->session_generation = st->session_generation;
	s->dispatch_ts_ns = ktime_get_ns();
	s->pre_sampled = true;
	spin_unlock(&st->lock);
	return true;
}

void rtier_trace_dispatch_emit(struct rtier_metadata *zmd,
			       const struct dmrt_trace_snapshot *s,
			       u8 status)
{
	struct rtier_trace_state *st = zmd->trace;
	u64 seq;
	bool dropped;

	if (!st || !rtier_trace_enter(st, s, &seq, &dropped))
		return;
	if (dropped)
		goto out;

	trace_rtier_dispatch(s->instance_id, s->session_id,
			     s->session_generation, seq, s->dispatch_ts_ns,
			     s->chunk, s->block, s->nr_blocks,
			     s->op, status, s->flags);
out:
	rtier_trace_leave(st);
}

u64 rtier_trace_new_request(struct rtier_metadata *zmd)
{
	struct rtier_trace_state *st = zmd->trace;

	return st ? (u64)atomic64_inc_return(&st->request_seq) : 0;
}

bool rtier_trace_session_get(struct rtier_metadata *zmd, u64 *session_id,
			     u64 *generation)
{
	struct rtier_trace_state *st;
	bool ok = false;

	if (!static_branch_unlikely(&rtier_trace_active_key))
		return false;
	st = zmd->trace;
	if (!st)
		return false;
	if (!smp_load_acquire(&st->dispatch_fast))
		return false;
	spin_lock(&st->lock);
	if (!st->closing && st->mode == RTIER_TRACE_ACTIVE &&
	    st->table_active) {
		*session_id = st->session_id;
		*generation = st->session_generation;
		ok = true;
	}
	spin_unlock(&st->lock);
	return ok;
}

static u64 rtier_trace_meta(u16 retry, u8 action, u8 origin, u8 reason,
			    s8 status)
{
	return (u64)retry | ((u64)action << 16) | ((u64)origin << 24) |
	       ((u64)reason << 32) | ((u64)(u8)status << 40);
}

static bool rtier_trace_current_snapshot(struct rtier_metadata *zmd,
					 struct dmrt_trace_snapshot *s)
{
	struct rtier_trace_state *st;

	if (!static_branch_unlikely(&rtier_trace_active_key))
		return false;
	st = zmd->trace;
	if (!st)
		return false;
	if (!smp_load_acquire(&st->dispatch_fast))
		return false;
	spin_lock(&st->lock);
	if (st->mode != RTIER_TRACE_ACTIVE || !st->table_active) {
		spin_unlock(&st->lock);
		return false;
	}
	memset(s, 0, sizeof(*s));
	s->instance_id = st->instance_id;
	s->session_id = st->session_id;
	s->session_generation = st->session_generation;
	s->dispatch_ts_ns = ktime_get_ns();
	spin_unlock(&st->lock);
	return true;
}

static void rtier_trace_promote_common(struct rtier_metadata *zmd,
				       u64 request_id, u64 session_id,
				       u64 generation, u32 chunk,
				       u32 src_zone, u32 dst_zone, u64 bytes,
				       u32 heat, s32 score, u16 retry,
				       u8 action, u8 origin, u8 reason,
				       s8 status)
{
	struct rtier_trace_state *st = zmd->trace;
	struct dmrt_trace_snapshot s;
	u64 seq;
	bool dropped;

	if (!st)
		return;
	if (session_id) {
		memset(&s, 0, sizeof(s));
		s.instance_id = st->instance_id;
		s.session_id = session_id;
		s.session_generation = generation;
		s.dispatch_ts_ns = ktime_get_ns();
	} else if (!rtier_trace_current_snapshot(zmd, &s)) {
		return;
	}
	if (!rtier_trace_enter(st, &s, &seq, &dropped))
		return;
	if (dropped)
		goto out;

	trace_rtier_promote(s.instance_id, s.session_id,
			    s.session_generation, seq, request_id,
			    chunk, src_zone, dst_zone, bytes, heat, score,
			    rtier_trace_meta(retry, action, origin, reason,
					     status));
out:
	rtier_trace_leave(st);
}

void rtier_trace_promote(struct rtier_metadata *zmd, u64 request_id,
			 u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			 u32 heat, s32 score, u16 retry,
			 u8 action, u8 origin, u8 reason, s8 status)
{
	rtier_trace_promote_common(zmd, request_id, 0, 0, chunk, src_zone,
				   dst_zone, bytes, heat, score, retry,
				   action, origin, reason, status);
}

void rtier_trace_promote_bound(struct rtier_metadata *zmd, u64 request_id,
			       u64 session_id, u64 generation,
			       u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			       u32 heat, s32 score, u16 retry,
			       u8 action, u8 origin, u8 reason, s8 status)
{
	if (!session_id)
		return;
	rtier_trace_promote_common(zmd, request_id, session_id, generation,
				   chunk, src_zone, dst_zone, bytes, heat,
				   score, retry, action, origin, reason,
				   status);
}

static void rtier_trace_reclaim_common(struct rtier_metadata *zmd,
				       u64 request_id, u64 session_id,
				       u64 generation, u32 chunk,
				       u32 src_zone, u32 dst_zone, u64 bytes,
				       u32 weight, u16 retry,
				       u8 action, u8 origin, u8 reason,
				       s8 status)
{
	struct rtier_trace_state *st = zmd->trace;
	struct dmrt_trace_snapshot s;
	u64 seq;
	bool dropped;

	if (!st)
		return;
	if (session_id) {
		memset(&s, 0, sizeof(s));
		s.instance_id = st->instance_id;
		s.session_id = session_id;
		s.session_generation = generation;
		s.dispatch_ts_ns = ktime_get_ns();
	} else if (!rtier_trace_current_snapshot(zmd, &s)) {
		return;
	}
	if (!rtier_trace_enter(st, &s, &seq, &dropped))
		return;
	if (dropped)
		goto out;

	trace_rtier_reclaim(s.instance_id, s.session_id,
			    s.session_generation, seq, request_id,
			    chunk, src_zone, dst_zone, bytes, weight,
			    rtier_trace_meta(retry, action, origin, reason,
					     status));
out:
	rtier_trace_leave(st);
}

void rtier_trace_reclaim(struct rtier_metadata *zmd, u64 request_id,
			 u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			 u32 weight, u16 retry,
			 u8 action, u8 origin, u8 reason, s8 status)
{
	rtier_trace_reclaim_common(zmd, request_id, 0, 0, chunk, src_zone,
				   dst_zone, bytes, weight, retry, action,
				   origin, reason, status);
}

void rtier_trace_reclaim_bound(struct rtier_metadata *zmd, u64 request_id,
			       u64 session_id, u64 generation,
			       u32 chunk, u32 src_zone, u32 dst_zone, u64 bytes,
			       u32 weight, u16 retry,
			       u8 action, u8 origin, u8 reason, s8 status)
{
	if (!session_id)
		return;
	rtier_trace_reclaim_common(zmd, request_id, session_id, generation,
				   chunk, src_zone, dst_zone, bytes, weight,
				   retry, action, origin, reason, status);
}

void rtier_trace_set_active(struct rtier_metadata *zmd, bool active)
{
	struct rtier_trace_state *st = zmd->trace;

	if (!st)
		return;
	spin_lock(&st->lock);
	st->table_active = active;
	if (!active && (st->mode == RTIER_TRACE_PREPARED ||
			st->mode == RTIER_TRACE_ACTIVE)) {
		st->mode = RTIER_TRACE_STOPPING;
		smp_store_release(&st->dispatch_fast, false);
	}
	if (!active) {
		u64 gen = st->session_generation;
		spin_unlock(&st->lock);
		rtier_trace_key_deactivate(st, gen);
	} else {
		spin_unlock(&st->lock);
	}
	if (!active) {
		/* Do not cancel the lease: a suspended/reloaded target whose
		 * collector never sends off must still be reclaimable. If
		 * the in-flight producers do not drain, the lease retries. */
		(void)rtier_trace_wait_producers(st);
		(void)rtier_trace_mark_drained(st);
	}
}

/* ---------------------------------------------------------------- debugfs */

static ssize_t rtier_trace_state_read_impl(struct rtier_trace_state *st,
					   char __user *buf, size_t count,
					   loff_t *ppos)
{
	char tmp[256];
	enum rtier_trace_mode mode;
	u64 sess, gen, seq, inst;
	bool active;
	u32 sample;
	int len;

	spin_lock(&st->lock);
	mode = st->mode;
	sess = st->session_id;
	gen = st->session_generation;
	seq = (u64)atomic64_read(&st->event_seq);
	inst = st->instance_id;
	active = st->table_active;
	sample = st->sample_rate;
	spin_unlock(&st->lock);

	if (sample <= 1)
		len = scnprintf(tmp, sizeof(tmp),
			"state %s owner %llu session %llu generation %llu final_seq %llu instance %llu active %d mode access\n",
			rtier_trace_mode_name(mode),
			(unsigned long long)sess,
			(unsigned long long)sess,
			(unsigned long long)gen,
			(unsigned long long)seq,
			(unsigned long long)inst, active ? 1 : 0);
	else
		len = scnprintf(tmp, sizeof(tmp),
			"state %s owner %llu session %llu generation %llu final_seq %llu instance %llu active %d mode sample:%u\n",
			rtier_trace_mode_name(mode),
			(unsigned long long)sess,
			(unsigned long long)sess,
			(unsigned long long)gen,
			(unsigned long long)seq,
			(unsigned long long)inst, active ? 1 : 0, sample);

	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t rtier_trace_state_write_impl(struct rtier_trace_state *st,
					    const char __user *buf,
					    size_t count)
{
	char *cmd, *arg;
	u64 token;
	unsigned int sample = 1;
	int ret = count;

	if (count == 0 || count > RTIER_TRACE_CMD_LEN)
		return -EINVAL;

	cmd = kmalloc(count + 1, GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;
	if (copy_from_user(cmd, buf, count)) {
		kfree(cmd);
		return -EFAULT;
	}
	cmd[count] = 0;
	arg = strim(cmd);

	if (!strncmp(arg, "off", 3) && (arg[3] == 0 || arg[3] == ' ')) {
		u64 off_token = 0;

		/* off must be authenticated by the owner token: an
		 * unauthenticated off could clear a session while an old
		 * producer is still in flight and let a new prepare reset
		 * event_seq under it. */
		if (arg[3] != ' ' ||
		    sscanf(arg + 4, "%llu", &off_token) != 1 ||
		    !off_token) {
			ret = -EPERM;
			goto out;
		}
		spin_lock(&st->lock);
		if (st->off_in_progress) {
			spin_unlock(&st->lock);
			ret = -EBUSY;
			goto out;
		}
		st->off_in_progress = true;
		spin_unlock(&st->lock);
		ret = rtier_trace_stop_session(st, off_token, true);
		if (ret)
			goto off_reset;
		spin_lock(&st->lock);
		u64 off_gen = st->session_generation;
		spin_unlock(&st->lock);
		/* Cancel the old session's lease before clearing the state:
		 * after clear a new prepare is allowed and could arm its own
		 * lease, which this cancel must not touch. */
		cancel_delayed_work_sync(&st->lease_work);
		ret = rtier_trace_clear_session(st, off_token, off_gen, true);
		if (ret)
			goto off_reset;
		ret = count;
		goto out;
off_reset:
		spin_lock(&st->lock);
		st->off_in_progress = false;
		spin_unlock(&st->lock);
		goto out;
	}

	if (!strncmp(arg, "prepare ", 8)) {
		char mode[32];

		if (sscanf(arg + 8, "%llu %31s", &token, mode) != 2 ||
		    !token) {
			ret = -EINVAL;
			goto out;
		}
		if (!strcmp(mode, "access"))
			sample = 1;
		else if (sscanf(mode, "sample:%u", &sample) != 1 ||
			 sample < 1) {
			ret = -EINVAL;
			goto out;
		}
		spin_lock(&st->lock);
		if (st->closing || !st->table_active ||
		    st->mode != RTIER_TRACE_OFF || st->off_in_progress) {
			bool active = st->table_active;

			spin_unlock(&st->lock);
			ret = active ? -EBUSY : -ENODEV;
			goto out;
		}
		st->session_id = token;
		st->session_generation++;
		st->sample_rate = sample;
		atomic64_set(&st->event_seq, 0);
		/* request_seq is per-instance and must not reset across sessions:
		 * old promote requests can outlive a session and must never
		 * reuse an id in a later session. */
		st->dispatch_fast = false;
		st->mode = RTIER_TRACE_PREPARED;
		st->last_heartbeat = jiffies;
		spin_unlock(&st->lock);
		rtier_trace_arm_lease(st);
		goto out;
	}

	if (!strncmp(arg, "activate ", 9)) {
		if (sscanf(arg + 9, "%llu", &token) != 1) {
			ret = -EINVAL;
			goto out;
		}
		spin_lock(&st->lock);
		if (st->closing || st->mode != RTIER_TRACE_PREPARED ||
		    st->session_id != token) {
			spin_unlock(&st->lock);
			ret = -EPERM;
			goto out;
		}
		st->mode = RTIER_TRACE_ACTIVE;
		smp_store_release(&st->dispatch_fast, true);
		st->last_heartbeat = jiffies;
		{
			u64 gen = st->session_generation;
			spin_unlock(&st->lock);
			rtier_trace_key_activate(st, gen);
		}
		rtier_trace_arm_lease(st);
		goto out;
	}

	if (!strncmp(arg, "heartbeat ", 10)) {
		if (sscanf(arg + 10, "%llu", &token) != 1) {
			ret = -EINVAL;
			goto out;
		}
		spin_lock(&st->lock);
		if (st->closing || st->session_id != token ||
		    (st->mode != RTIER_TRACE_PREPARED &&
		     st->mode != RTIER_TRACE_ACTIVE)) {
			spin_unlock(&st->lock);
			ret = -EPERM;
			goto out;
		}
		st->last_heartbeat = jiffies;
		spin_unlock(&st->lock);
		rtier_trace_arm_lease(st);
		goto out;
	}

	if (!strncmp(arg, "stop ", 5)) {
		if (sscanf(arg + 5, "%llu", &token) != 1) {
			ret = -EINVAL;
			goto out;
		}
		ret = rtier_trace_stop_session(st, token, true);
		if (ret)
			goto out;
		ret = count;
		goto out;
	}

	ret = -EINVAL;
out:
	kfree(cmd);
	return ret;
}

static ssize_t rtier_trace_dev_read_impl(struct rtier_trace_state *st,
					 char __user *buf, size_t count,
					 loff_t *ppos)
{
	char tmp[64];
	int len;

	len = scnprintf(tmp, sizeof(tmp), "%u:%u\n",
			MAJOR(st->dev), MINOR(st->dev));
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t rtier_trace_label_read_impl(struct rtier_trace_state *st,
					  char __user *buf, size_t count,
					  loff_t *ppos)
{
	const char *label = rtier_metadata_label(st->zmd);
	char tmp[256];
	int len;

	len = scnprintf(tmp, sizeof(tmp), "%s\n", label);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t rtier_trace_active_read_impl(struct rtier_trace_state *st,
					    char __user *buf, size_t count,
					    loff_t *ppos)
{
	char tmp[8];
	bool active;
	int len;

	spin_lock(&st->lock);
	active = st->table_active;
	spin_unlock(&st->lock);
	len = scnprintf(tmp, sizeof(tmp), "%d\n", active ? 1 : 0);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

/*
 * File operations take a debugfs_file_get() reference only for the duration
 * of one read/write, never for the open file's lifetime. An idle collector
 * fd (or a paused process) therefore cannot pin the target's trace state and
 * block debugfs_remove_recursive() in dtr. State teardown is serialized by
 * that per-operation reference plus the producer count.
 */
static struct rtier_trace_state *rtier_trace_op_begin(struct file *file)
{
	struct rtier_trace_state *st;
	int ret = debugfs_file_get(file_dentry(file));

	if (ret)
		return ERR_PTR(ret);
	st = file->f_inode->i_private;
	if (!st) {
		debugfs_file_put(file_dentry(file));
		return ERR_PTR(-ENODEV);
	}
	if (st->closing) {
		debugfs_file_put(file_dentry(file));
		return ERR_PTR(-ENODEV);
	}
	return st;
}

static void rtier_trace_op_end(struct file *file)
{
	debugfs_file_put(file_dentry(file));
}

static ssize_t rtier_trace_state_read(struct file *file, char __user *buf,
				      size_t count, loff_t *ppos)
{
	struct rtier_trace_state *st = rtier_trace_op_begin(file);
	ssize_t ret;

	if (IS_ERR(st))
		return PTR_ERR(st);
	ret = rtier_trace_state_read_impl(st, buf, count, ppos);
	rtier_trace_op_end(file);
	return ret;
}

static ssize_t rtier_trace_state_write(struct file *file,
				       const char __user *buf,
				       size_t count, loff_t *ppos)
{
	struct rtier_trace_state *st = rtier_trace_op_begin(file);
	ssize_t ret;

	if (IS_ERR(st))
		return PTR_ERR(st);
	ret = rtier_trace_state_write_impl(st, buf, count);
	rtier_trace_op_end(file);
	return ret;
}

static ssize_t rtier_trace_dev_read(struct file *file, char __user *buf,
				    size_t count, loff_t *ppos)
{
	struct rtier_trace_state *st = rtier_trace_op_begin(file);
	ssize_t ret;

	if (IS_ERR(st))
		return PTR_ERR(st);
	ret = rtier_trace_dev_read_impl(st, buf, count, ppos);
	rtier_trace_op_end(file);
	return ret;
}

static ssize_t rtier_trace_label_read(struct file *file, char __user *buf,
				      size_t count, loff_t *ppos)
{
	struct rtier_trace_state *st = rtier_trace_op_begin(file);
	ssize_t ret;

	if (IS_ERR(st))
		return PTR_ERR(st);
	ret = rtier_trace_label_read_impl(st, buf, count, ppos);
	rtier_trace_op_end(file);
	return ret;
}

static ssize_t rtier_trace_active_read(struct file *file, char __user *buf,
				       size_t count, loff_t *ppos)
{
	struct rtier_trace_state *st = rtier_trace_op_begin(file);
	ssize_t ret;

	if (IS_ERR(st))
		return PTR_ERR(st);
	ret = rtier_trace_active_read_impl(st, buf, count, ppos);
	rtier_trace_op_end(file);
	return ret;
}

static int rtier_trace_file_open(struct inode *inode, struct file *file)
{
	return 0;
}

static int rtier_trace_file_release(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations rtier_trace_ctl_fops = {
	.owner		= THIS_MODULE,
	.open		= rtier_trace_file_open,
	.read		= rtier_trace_state_read,
	.write		= rtier_trace_state_write,
	.release	= rtier_trace_file_release,
	.llseek		= noop_llseek,
};

static const struct file_operations rtier_trace_dev_fops = {
	.owner		= THIS_MODULE,
	.open		= rtier_trace_file_open,
	.read		= rtier_trace_dev_read,
	.release	= rtier_trace_file_release,
	.llseek		= noop_llseek,
};

static const struct file_operations rtier_trace_label_fops = {
	.owner		= THIS_MODULE,
	.open		= rtier_trace_file_open,
	.read		= rtier_trace_label_read,
	.release	= rtier_trace_file_release,
	.llseek		= noop_llseek,
};

static const struct file_operations rtier_trace_active_fops = {
	.owner		= THIS_MODULE,
	.open		= rtier_trace_file_open,
	.read		= rtier_trace_active_read,
	.release	= rtier_trace_file_release,
	.llseek		= noop_llseek,
};

int rtier_trace_init(void)
{
	if (!rtier_debugfs_root())
		return 0;
	rtier_trace_instances_dir =
		debugfs_create_dir("instances", rtier_debugfs_root());
	if (IS_ERR_OR_NULL(rtier_trace_instances_dir)) {
		rtier_trace_instances_dir = NULL;
		return 0;
	}
	return 0;
}

void rtier_trace_exit(void)
{
	if (rtier_trace_instances_dir)
		debugfs_remove_recursive(rtier_trace_instances_dir);
	rtier_trace_instances_dir = NULL;
}

int rtier_trace_ctr(struct rtier_metadata *zmd, dev_t dev)
{
	struct rtier_trace_state *st;
	char name[32];

	if (!rtier_trace_instances_dir)
		return 0;

	st = kzalloc_obj(struct rtier_trace_state);
	if (!st)
		return 0;

	st->zmd = zmd;
	st->dev = dev;
	st->instance_id = (u64)atomic64_inc_return(&rtier_trace_instance_seq);
	st->sample_rate = 1;
	st->mode = RTIER_TRACE_OFF;
	spin_lock_init(&st->lock);
	init_waitqueue_head(&st->wait);
	atomic_set(&st->producers, 0);
	atomic64_set(&st->event_seq, 0);
	atomic64_set(&st->request_seq, 0);
	INIT_DELAYED_WORK(&st->lease_work, rtier_trace_lease_work);

	snprintf(name, sizeof(name), "%llu",
		 (unsigned long long)st->instance_id);
	st->dir = debugfs_create_dir(name, rtier_trace_instances_dir);
	if (IS_ERR_OR_NULL(st->dir)) {
		kfree(st);
		return 0;
	}

	if (IS_ERR_OR_NULL(debugfs_create_file("trace", 0600, st->dir, st,
					       &rtier_trace_ctl_fops)) ||
	    IS_ERR_OR_NULL(debugfs_create_file("dev", 0444, st->dir, st,
					       &rtier_trace_dev_fops)) ||
	    IS_ERR_OR_NULL(debugfs_create_file("label", 0444, st->dir, st,
					       &rtier_trace_label_fops)) ||
	    IS_ERR_OR_NULL(debugfs_create_file("active", 0444, st->dir, st,
					       &rtier_trace_active_fops))) {
		debugfs_remove_recursive(st->dir);
		kfree(st);
		return 0;
	}

	zmd->trace = st;
	return 0;
}

void rtier_trace_dtr(struct rtier_metadata *zmd)
{
	struct rtier_trace_state *st = zmd->trace;

	if (!st)
		return;

	/*
	 * Close the entry and block lease re-arm first, then drain both
	 * file operations (debugfs_remove_recursive waits for the
	 * per-operation debugfs_file_get references) and background
	 * producers. Only then cancel the work and free. Otherwise a
	 * heartbeat/prepare that passed its check could re-arm the lease
	 * after cancel, and the work would run on freed state.
	 */
	spin_lock(&st->lock);
	st->closing = true;
	smp_store_release(&st->dispatch_fast, false);
	{
		u64 gen = st->keyed_generation;
		spin_unlock(&st->lock);
		debugfs_remove_recursive(st->dir);
		cancel_delayed_work_sync(&st->lease_work);
		(void)rtier_trace_wait_producers(st);
		rtier_trace_key_deactivate(st, gen);
	}
	zmd->trace = NULL;
	kfree(st);
}
