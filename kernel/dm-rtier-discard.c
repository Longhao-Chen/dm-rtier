// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Longhao Chen <Longhao.Chen@outlook.com>
 *
 * This file is released under the GPL.
 */

#include "dm-rtier-internal.h"

#define	DM_MSG_PREFIX		"rtier metadata"

/*
 * Maximum number of zones in one discard batch (the count cap of the dual
 * cap, the other being RTIER_DISCARD_BATCH_SECTORS). 0644 so tests can
 * shrink it at runtime to exercise the batching limits with small
 * devices. The pending-total bound holds for any value >= 1.
 */
static unsigned int discard_batch_count = RTIER_DISCARD_BATCH_COUNT;
module_param(discard_batch_count, uint, 0644);
MODULE_PARM_DESC(discard_batch_count,
		 "Maximum number of zones in one discard batch");

unsigned int rtier_discard_batch_count(struct rtier_metadata *zmd)
{
	return READ_ONCE(zmd->params.discard_batch_count);
}

void rtier_discard_batch_count_set(struct rtier_metadata *zmd, unsigned int v)
{
	WRITE_ONCE(zmd->params.discard_batch_count, v);
}


/*
 * Physical discard of free SSD space.
 *
 * A zone freed on a regular (non-zoned) device gets a full-zone discard
 * issued asynchronously, but only after the metadata state describing the
 * free ("unmapped, bitmap all zero") is durable on disk: discarding
 * before the unmap is flushed would lose live data on a crash rollback.
 * Free therefore only stages the zone; the splice into the discard queue
 * happens in rtier_flush_metadata() while the flush locks are held.
 *
 * Dual cap: one discard batch is at most RTIER_DISCARD_BATCH_COUNT zones
 * and at most RTIER_DISCARD_BATCH_SECTORS sectors. This keeps the number
 * of pending zones (and thus the alloc skip scan and any "all pending"
 * wait) bounded and decouples the batch I/O duration from the zone size.
 * The arithmetic itself lives in dm-rtier-discard-cap.h, shared with the
 * userspace unit tests.
 */
static unsigned int rtier_discard_cap(struct rtier_metadata *zmd)
{
	return rtier_discard_cap_calc(rtier_discard_batch_count(zmd),
				      zmd->zone_nr_sectors);
}

/*
 * Advance (or finish) the full-disk scan cursor when a zone is removed
 * from the unmap cache list. Must be called with the mapping lock held,
 * before the list_del. The unmap list is a conveyor belt (alloc consumes
 * from the head, free appends to the tail); the only places that remove
 * nodes from it must co-move the cursor. Today that is rtier_alloc_zone()
 * only. __rtier_lru_zone() moves nodes on the *mapped* lists exclusively,
 * and rtier_unmap_zone() on mapped lists only as well - any future
 * unmap-list removal site must call this helper too.
 */
void rtier_discard_cursor_remove(struct rtier_metadata *zmd,
					struct dm_zone *zone,
					struct list_head *list)
{
	if (zone != zmd->discard_scan_cursor)
		return;

	if (list_is_last(&zone->link, list)) {
		/*
		 * The scanned zone was the last one: end the scan cleanly.
		 * (NULL means "start from the head"; leaving scan_active set
		 * here would make the next refill rescan the whole covered
		 * area for no gain.)
		 */
		zmd->discard_scan_cursor = NULL;
		zmd->discard_scan_active = false;
	} else {
		zmd->discard_scan_cursor = list_next_entry(zone, link);
	}
}

/*
 * Splice up to "cap - current pending" staged zones into the discard
 * queue and wake the worker. Must be called from rtier_flush_metadata()
 * success paths only, while holding mblk_sem(w) and the flush lock: the
 * whole correctness argument of staging rests on "everything staged now
 * was freed before this flush's dirty snapshot", which only holds inside
 * the lock region. On error paths staging must be left untouched.
 *
 * This is one of the two enqueue sites bound by the dual cap (the other
 * is the scan refill in the worker): the pending total is therefore
 * always <= cap, so "all zones pending" can only happen transiently.
 *
 * The stop bit gates the splice: during suspend staged zones stay staged
 * (their unmap is made durable by the suspend's own flush) and are
 * drained by the next flush after resume.
 */
void rtier_discard_splice_staging(struct rtier_metadata *zmd)
{
	struct dm_zone *zone;
	unsigned int cap, budget;
	bool queued = false;

	rtier_lock_map(zmd);
	if (test_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state))
		goto out;

	/*
	 * Read the pending count under the mapping lock: the only pending
	 * *increments* (this helper and the worker refill) both run under
	 * the map lock, so the count cannot grow while it is held and the
	 * budget is exact. (The worker decrements concurrently, which only
	 * lowers the count.)
	 */
	cap = rtier_discard_cap(zmd);
	budget = cap - min_t(unsigned int, cap,
			     atomic_read(&zmd->nr_discard_pending));
	if (budget == 0)
		goto out;

	while (budget && !list_empty(&zmd->discard_staging_list)) {
		/*
		 * Reading the staging head (list_empty/list_first_entry)
		 * before taking discard_lock is safe only because every
		 * writer to the staging list - rtier_free_zone()'s list_add,
		 * the alloc path's list_del and this splice - runs under
		 * the mapping lock, which we hold. Nothing may be moved
		 * out from under us; discard_lock merely serializes the
		 * atomic accounting and the queue swap against the worker.
		 */
		zone = list_first_entry(&zmd->discard_staging_list,
					struct dm_zone, discard_link);
		spin_lock(&zmd->discard_lock);
		list_del_init(&zone->discard_link);
		list_add_tail(&zone->discard_link, &zmd->discard_list);
		atomic_dec(&zmd->nr_discard_staged);
		atomic_inc(&zmd->nr_discard_pending);
		if (zmd->discard_pending_max <
		    atomic_read(&zmd->nr_discard_pending))
			WRITE_ONCE(zmd->discard_pending_max,
				   atomic_read(&zmd->nr_discard_pending));
		/*
		 * Set the pending bit before the worker can see the node
		 * (it swaps the queue under discard_lock); the staged bit
		 * is only ever touched under the mapping lock.
		 */
		clear_bit(RTIER_DISCARD_STAGED, &zone->flags);
		set_bit(RTIER_DISCARD_PENDING, &zone->flags);
		spin_unlock(&zmd->discard_lock);
		queued = true;
		budget--;
	}

	if (queued)
		queue_work(zmd->discard_wq, &zmd->discard_work);
out:
	rtier_unlock_map(zmd);
}

/*
 * Refill the discard queue from the full-disk scan cursor. Called by the
 * discard worker after draining, with no locks held.
 *
 * The scan walks the unmap cache list (all cache zones live on the
 * regular device, so only the cache list needs to be walked) starting
 * at the cursor (NULL = list head), pending zones taken on the spot.
 * Correctness against alloc comes from the mapping lock: setting the
 * pending bit and alloc's removal are mutually exclusive, so alloc can
 * never hand out a zone a moment before it is marked pending.
 *
 * STAGED zones are always skipped, never absorbed: their unmap has not
 * been flushed yet, so handing them to the discard worker directly would
 * reintroduce the discard-before-durable-free window. They are drained
 * exclusively by flush-splice; the cursor moves past them.
 *
 * Every examined zone (taken or skipped) consumes one unit of the scan
 * budget: the unmap list is a conveyor belt (alloc consumes the head,
 * free appends to the tail) and without a quota the scan would never
 * terminate on a busy system. Running out of budget ends the scan.
 *
 * The walk bound is therefore the remaining scan budget (the unmap_nr_cache
 * snapshot taken by the message), not the cap: a single refill can walk
 * many zones while holding the mapping lock, which blocks the bio mapping
 * paths for that duration. This is a deliberate latency trade-off against
 * scan-termination guarantees: typical scans refill cap zones after
 * examining ~cap nodes, and keeping the whole walk in one critical
 * section is what guarantees that the scan always ends within this worker
 * call - a batched walk would need a deferred re-queue to keep
 * scan_active from hanging and add a liveness path of its own.
 *
 * Measured (ftrace, 512GB cache / 16MiB zones / 32750 free zones):
 * the degenerate one-shot walk (runtime no-discard backend, every node
 * skipped) holds the mapping lock for ~1.2-1.4ms; the same-size normal
 * scan refills in 513 calls of ~1.1us avg (max ~20us). A 2TiB/64MiB
 * worst case is the same ~1.4ms. Acceptable for a message-driven,
 * once-per-trigger event, but if the walk is ever bounded, it must be
 * re-armed from refill itself.
 *
 * Only enqueue while the stop bit is clear: suspend sets it and then
 * flushes this workqueue, so the stop check here closes the window
 * between the drain re-check and the refill that would otherwise allow
 * new enqueues after the stop.
 *
 * The mapping lock protects only list/bits/counters bookkeeping: no
 * discard I/O is issued while it is held.
 */
static void rtier_discard_refill(struct rtier_metadata *zmd)
{
	struct list_head *head = &zmd->unmap_cache_list;
	struct dm_zone *zone, *next;
	unsigned int cap, take_max, taken = 0;

	rtier_lock_map(zmd);

	if (!zmd->discard_scan_active)
		goto out;
	if (zmd->discard_scan_budget == 0) {
		/*
		 * Nothing left to scan (or the list was empty when the
		 * message snapshotted the budget): end the scan cleanly.
		 * Leaving scan_active set would hang it forever and make
		 * every future "discard" message a no-op.
		 */
		zmd->discard_scan_active = false;
		zmd->discard_scan_cursor = NULL;
		goto out;
	}
	if (atomic_read(&zmd->nr_discard_staged) != 0 ||
	    test_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state))
		goto out;

	/*
	 * Staging is drained first: while staged zones remain, the cap
	 * budget is left to the flush-splice so that a random flush in the
	 * middle of a long scan does not starve. (Safety does not depend
	 * on it: staged zones are merely trimmed later.)
	 */
	cap = rtier_discard_cap(zmd);
	if (atomic_read(&zmd->nr_discard_pending) >= cap)
		goto out;
	take_max = cap - atomic_read(&zmd->nr_discard_pending);

	zone = zmd->discard_scan_cursor;
	if (!zone) {
		zone = list_first_entry_or_null(head, struct dm_zone, link);
		if (!zone) {
			/*
			 * Empty list: end the scan cleanly (the message set
			 * scan_active with a NULL cursor meaning "start at
			 * the head", so an empty list ends here).
			 */
			zmd->discard_scan_active = false;
			zmd->discard_scan_cursor = NULL;
			goto out;
		}
	}

	while (zone && taken < take_max) {
		struct dm_zone *cur = zone;

		/* The node after cur; NULL when cur is the last node. */
		next = (cur->link.next == head) ? NULL :
			list_next_entry(cur, link);

		/* Scan termination quota: examined zones all count. */
		if (zmd->discard_scan_budget == 0) {
			zmd->discard_scan_active = false;
			zmd->discard_scan_cursor = NULL;
			break;
		}
		zmd->discard_scan_budget--;

		/*
		 * Skip zones that are staged (flush-splice owns them),
		 * already pending (splice got there first), mapped, bad,
		 * or on a device that must not be discarded. The pending
		 * guard uses test_and_set_bit: the walk re-encounters
		 * pending zones and must never add them twice. Under the
		 * mapping lock the check cannot race with splice.
		 */
		if (!test_bit(RTIER_DISCARD_STAGED, &cur->flags) &&
		    cur->chunk == RTIER_MAP_UNMAPPED &&
		    !rtier_is_offline(cur) &&
		    !rtier_is_readonly(cur) &&
		    !rtier_is_meta(cur) &&
		    (cur->dev->flags & RTIER_BDEV_REGULAR) &&
		    !test_bit(RTIER_BDEV_NO_DISCARD_BIT,
			      &cur->dev->discard_flags) &&
		    !test_and_set_bit(RTIER_DISCARD_PENDING, &cur->flags)) {
			spin_lock(&zmd->discard_lock);
			list_add_tail(&cur->discard_link, &zmd->discard_list);
			atomic_inc(&zmd->nr_discard_pending);
			if (zmd->discard_pending_max <
			    atomic_read(&zmd->nr_discard_pending))
				WRITE_ONCE(zmd->discard_pending_max,
					   atomic_read(&zmd->nr_discard_pending));
			spin_unlock(&zmd->discard_lock);
			taken++;
		}

		/* The cursor moves past this zone either way. */
		zmd->discard_scan_cursor = next;
		if (!next) {
			/* List end reached: the scan is done. */
			zmd->discard_scan_active = false;
			zmd->discard_scan_cursor = NULL;
		}
		zone = next;
	}
out:
	rtier_unlock_map(zmd);
}

/*
 * Discard worker: drains the discard queue into private batches and
 * issues one full-zone discard per zone, then refills from the scan
 * cursor if a full-disk scan is active.
 *
 * Staging is drained by the metadata flush (the drain rate on an idle
 * system is therefore ~cap per flush_period, ~410 MiB/s with the
 * default cap and 64 MiB zones - freeing ten thousand cache zones at
 * once takes ~26 minutes to fully trim, and rtier_status may show a
 * non-zero staging count for that long; this is expected, not stuck).
 *
 * The stop bit is checked at entry, between zones, in the drain loop
 * condition and in the refill: suspending waits at most for the current
 * batch (bounded by the cap) plus one in-flight discard.
 */
void rtier_discard_work(struct work_struct *work)
{
	struct rtier_metadata *zmd =
		container_of(work, struct rtier_metadata, discard_work);
	LIST_HEAD(local);
	struct dm_zone *zone;
	unsigned int noio_flag;
	int ret;

	if (test_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state))
		return;

drain:
	for (;;) {
		if (test_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state))
			return;

		/* Swap the queue into a private batch. */
		spin_lock(&zmd->discard_lock);
		list_splice_init(&zmd->discard_list, &local);
		spin_unlock(&zmd->discard_lock);

		if (list_empty(&local))
			break;

		while (!list_empty(&local)) {
			zone = list_first_entry(&local, struct dm_zone,
						discard_link);

			if (test_bit(RTIER_DISCARD_STOP_BIT,
				     &zmd->discard_state))
				goto stop;
			if (rtier_bdev_is_dying(zone->dev))
				goto finish;

			noio_flag = memalloc_noio_save();
			ret = blkdev_issue_discard(zone->dev->bdev,
						   rtier_start_sect(zmd, zone),
						   zmd->zone_nr_sectors,
						   GFP_NOIO);
			memalloc_noio_restore(noio_flag);
			if (ret == -EOPNOTSUPP) {
				/*
				 * Backend without discard support: stop
				 * enqueueing quietly (the ctr-time probe
				 * normally caught this already; this is
				 * the runtime fallback for backends that
				 * lose the capability later).
				 */
				if (!test_and_set_bit(RTIER_BDEV_NO_DISCARD_BIT,
						&zone->dev->discard_flags))
					rtier_dev_warn(zone->dev,
						       "Discard not supported, disabling");
			} else if (ret) {
				/*
				 * Other failures only lose the TRIM gain:
				 * the zone is unmapped with a zero bitmap,
				 * its data is never read again. Do not mark
				 * the device dying for it - the write path
				 * is usually still fine (e.g. USB bridges).
				 */
				rtier_dev_warn(zone->dev,
					       "Discard zone %u failed %d",
					       zone->id, ret);
			}

			/*
			 * Del before clearing the pending bit: once the
			 * bit is cleared the zone may be reallocated and
			 * freed again, which would reuse discard_link and
			 * tear the staging list apart. The del is lockless
			 * because the batch is private and the pending bit
			 * keeps alloc and free away until it is cleared.
			 */
			list_del_init(&zone->discard_link);
			clear_bit_unlock(RTIER_DISCARD_PENDING, &zone->flags);
			smp_mb__after_atomic();
			atomic_dec(&zmd->nr_discard_pending);
			wake_up_all(&zmd->free_wq);
		}
	}

	/* Drained: refill from the scan cursor, then keep draining. */
	rtier_discard_refill(zmd);
	if (!list_empty(&zmd->discard_list))
		goto drain;

	return;

stop:
	/*
	 * Suspending: return the rest of the batch to the queue head
	 * (FIFO preserved). Their unmap is already durable and they stay
	 * pending; resume clears the stop bit and requeues the worker.
	 */
	if (!list_empty(&local)) {
		spin_lock(&zmd->discard_lock);
		list_splice(&local, &zmd->discard_list);
		spin_unlock(&zmd->discard_lock);
	}
	return;

finish:
	/*
	 * Backing device dying: issue no more discard I/O, but still
	 * release the batch so that pending bits never leak (a leaked
	 * pending bit would make alloc skip the zone and fall into the
	 * 1s wait loops instead of the dying check). Also drop the scan
	 * state like rtier_discard_refill()'s teardown does: leaving
	 * scan_active set would hang future "discard" messages. The scan
	 * state is always written under the mapping lock (the message
	 * check+set and the refill teardown both hold it).
	 */
	while (!list_empty(&local)) {
		zone = list_first_entry(&local, struct dm_zone, discard_link);
		list_del_init(&zone->discard_link);
		clear_bit_unlock(RTIER_DISCARD_PENDING, &zone->flags);
		smp_mb__after_atomic();
		atomic_dec(&zmd->nr_discard_pending);
		wake_up_all(&zmd->free_wq);
	}
	rtier_lock_map(zmd);
	zmd->discard_scan_active = false;
	zmd->discard_scan_cursor = NULL;
	rtier_unlock_map(zmd);
}

/*
 * Suspend hook: stop all discard activity. Set in rtier_suspend() after
 * the chunk workqueue has drained (a chunk worker waiting for a free
 * cache zone must still be able to get one from this worker) and before
 * the final rtier_flush_metadata(), so that flush cannot splice and queue
 * new work after the workqueue was flushed.
 */
void rtier_discard_suspend(struct rtier_metadata *zmd)
{
	/* Order STOP against both staging splice and scan refill. */
	rtier_lock_map(zmd);
	set_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state);
	rtier_unlock_map(zmd);
}

/*
 * Wait for the discard worker to finish the batch in flight and release
 * every zone it left pending. After this and the stop bit, no discard I/O
 * is in flight until resume.
 *
 * The release is required for liveness, not for the TRIM: the stop path
 * deliberately keeps the pending bits for resume, but a chunk worker
 * enqueued after the chunk_wq drain - a bio unblocked by the suspend's
 * final rtier_flush_metadata() - would then wait in
 * rtier_wait_for_free_zones() with no wakeup source left (the discard
 * worker has stopped and no zone is freed), hanging
 * flush_workqueue(chunk_wq)/destroy_workqueue() and so dmsetup remove.
 * Handing the zones back keeps them allocatable; only the TRIM gain is
 * lost (their unmap is made durable by the suspend's flush).
 */
void rtier_discard_flush(struct rtier_metadata *zmd)
{
	struct dm_zone *zone;
	LIST_HEAD(local);

	flush_workqueue(zmd->discard_wq);

	spin_lock(&zmd->discard_lock);
	list_splice_init(&zmd->discard_list, &local);
	spin_unlock(&zmd->discard_lock);

	while (!list_empty(&local)) {
		zone = list_first_entry(&local, struct dm_zone, discard_link);
		/*
		 * del before clear-pending: once the bit is cleared the zone
		 * may be reallocated and freed again, which would reuse
		 * discard_link and tear this list.
		 */
		list_del_init(&zone->discard_link);
		clear_bit_unlock(RTIER_DISCARD_PENDING, &zone->flags);
		smp_mb__after_atomic();
		atomic_dec(&zmd->nr_discard_pending);
		wake_up_all(&zmd->free_wq);
	}
}

/*
 * Resume hook: allow discard work again and requeue the worker to drain
 * zones left pending by the suspend. Note this does nothing for staged
 * zones: staging is only drained by a metadata flush, which the target
 * resume schedules (with zero delay) when staging is not empty.
 */
void rtier_discard_resume(struct rtier_metadata *zmd)
{
	clear_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state);
	queue_work(zmd->discard_wq, &zmd->discard_work);
}

unsigned int rtier_discard_nr_staged(struct rtier_metadata *zmd)
{
	return atomic_read(&zmd->nr_discard_staged);
}

void rtier_discard_status(struct rtier_metadata *zmd, unsigned int *pending,
			  unsigned int *staged, unsigned int *pending_max,
			  bool *scan_active)
{
	*pending = atomic_read(&zmd->nr_discard_pending);
	*staged = atomic_read(&zmd->nr_discard_staged);
	*pending_max = READ_ONCE(zmd->discard_pending_max);
	*scan_active = READ_ONCE(zmd->discard_scan_active);
}

/*
 * Handle the "discard" target message: explicit full-disk trim of the
 * free cache space. This is never triggered automatically at load time:
 * a ctr() during a live reload reads on-disk metadata that may lag the
 * still-active old instance, so an automatic initial scan would TRIM
 * zones that are in use. The message goes to the active instance, which
 * flushes first and therefore has a self-consistent view.
 *
 * During suspend the command is a silent no-op (DM still delivers
 * messages to suspended devices; staged zones are drained by the
 * suspend's own flush / resume).
 *
 * If a scan is already running, the command is a no-op and the cursor is
 * not reset (resetting would restart the scan from the head).
 */
int rtier_discard_message(struct rtier_metadata *zmd)
{
	int ret;

	if (test_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state))
		return 0;

	rtier_lock_map(zmd);
	if (zmd->discard_scan_active) {
		rtier_unlock_map(zmd);
		return 0;
	}
	rtier_unlock_map(zmd);

	/*
	 * Flush first so every zone freed so far is durable before it can
	 * be handed to the discard worker. Staged zones are spliced by the
	 * flush itself (bounded by the cap; the remainder stays staged but
	 * is equally durable).
	 */
	ret = rtier_flush_metadata(zmd);
	if (ret)
		return ret;

	/*
	 * Check + set under the mapping lock: the worker clears the scan
	 * state under the same lock, so a check+set outside it could be
	 * cleared under our feet and the queued work would see no scan
	 * and exit - the message would be silently lost.
	 */
	rtier_lock_map(zmd);
	if (zmd->discard_scan_active ||
	    test_bit(RTIER_DISCARD_STOP_BIT, &zmd->discard_state)) {
		rtier_unlock_map(zmd);
		return 0;
	}
	zmd->discard_scan_active = true;
	zmd->discard_scan_budget = atomic_read(&zmd->unmap_nr_cache);
	queue_work(zmd->discard_wq, &zmd->discard_work);
	rtier_unlock_map(zmd);

	return 0;
}

void rtier_discard_params_ctr(struct rtier_metadata *zmd)
{
	rtier_discard_batch_count_set(zmd, discard_batch_count);
}
