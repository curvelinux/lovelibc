#define _BSD_SOURCE
#include <signal.h>
#include <time.h>
#include "minano_internal.h"

/* Start only from explicit mallopt(), outside the allocator lock hierarchy.
 * A worker is kept dormant if reclamation is subsequently disabled. */
extern hidden int __minano_reclaim_worker_state; /* 0 absent, 1 starting, 2 running */

static int try_lock(volatile int *lock)
{
	/* The worker only exists in a multi-threaded process. Match __lock's
	 * uncontended acquisition, leaving contended heaps to their owners. */
	return a_cas(lock, 0, INT_MIN + 1) == 0;
}

static int reclaim_global_step(void)
{
	int work = 0;
	if (!try_lock(__minano_seg_lock))
		return 0;
	for (mi_segment_t *seg = __minano_free_segs; seg; seg = seg->next) {
		uint32_t mask = seg->dirty_slices;
		if (!mask)
			continue;
		__minano_seg_purge_slices(seg, mask & (0U - mask), 0);
		if (seg->dirty_slices != mask) {
			if (!seg->dirty_slices &&
			    __atomic_load_n(&__minano_warm_seg_cnt, __ATOMIC_RELAXED))
				__atomic_sub_fetch(&__minano_warm_seg_cnt, 1, __ATOMIC_RELAXED);
			work = 1;
		}
		break;
	}
	mi_seg_unlock();
	return work;
}

/* Positive budgets favor quiet heaps. Observe slice transitions rather than
 * taking clocks in malloc/free. Emergency excess retention skips the delay. */
static int heap_ready(mi_heap_t *h, size_t high, uint64_t now)
{
	if (!high || (h->reclaim_dirty > high &&
			h->reclaim_dirty - high > MI_RECLAIM_URGENT_SLICES))
		return 1;
	if (h->reclaim_seen != h->reclaim_activity || !h->reclaim_quiet_since) {
		h->reclaim_seen = h->reclaim_activity;
		h->reclaim_quiet_since = now;
		return 0;
	}
	return now - h->reclaim_quiet_since >= MI_RECLAIM_QUIET_NS;
}

static int reclaim_round(size_t high)
{
	uint64_t now = 0;
	if (high) {
		struct timespec ts;
		if (clock_gettime(CLOCK_MONOTONIC, &ts))
			return 0;
		now = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
	}
	int work = 0;
	if (try_lock(__minano_heaps_lock)) {
		for (mi_heap_t *h = __minano_active_heaps; h; h = h->next_heap) {
			if (!try_lock(h->slice_lock))
				continue;
			if (!heap_ready(h, high, now)) {
				mi_slice_unlock(h);
				continue;
			}
			/* The first two empty segments remain reusable. Retire excess
			 * empty mappings even when their payload is already clean. */
			mi_segment_t *seg = h->avail_bins[MI_MAX_SPAN_SLICES];
			for (unsigned n = 0; seg && n < MI_HEAP_WARM_EMPTY_SEGS; n++)
				seg = seg->avail_next;
			if (seg)
				work |= __minano_reclaim_empty_locked(h, seg);
			else
				work |= __minano_reclaim_heap_step_locked(h, high);
			mi_slice_unlock(h);
		}
		mi_heaps_unlock();
	}
	if (!high)
		work |= reclaim_global_step();
	return work;
}

static void *reclaim_worker(void *arg)
{
	(void)arg;
	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, 0);
	for (;;) {
		size_t high = __atomic_load_n(&__minano_reclaim_budget, __ATOMIC_ACQUIRE);
		int work = high != MI_RECLAIM_DISABLED && reclaim_round(high);
		/* Limit worker duty cycle; failed advice retries after the idle delay. */
		struct timespec delay = { .tv_sec = 0, .tv_nsec = work ? 1000000L : 100000000L };
		nanosleep(&delay, 0);
	}
	return 0;
}

hidden int __minano_reclaim_set_budget(size_t high)
{
	if (high != MI_RECLAIM_DISABLED) {
		int state = __atomic_load_n(&__minano_reclaim_worker_state, __ATOMIC_ACQUIRE);
		if (state != 2) {
			int expected = 0;
			if (!__atomic_compare_exchange_n(&__minano_reclaim_worker_state, &expected, 1,
					0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
				return 0;
			pthread_t thread;
			pthread_attr_t attr;
			sigset_t old;
			int saved_errno = errno;
			int err = pthread_attr_init(&attr);
			if (!err) {
				err = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
				if (!err) {
					__block_app_sigs(&old);
					err = __pthread_create(&thread, &attr, reclaim_worker, 0);
					__restore_sigs(&old);
				}
				pthread_attr_destroy(&attr);
			}
			errno = saved_errno;
			__atomic_store_n(&__minano_reclaim_worker_state, err ? 0 : 2, __ATOMIC_RELEASE);
			if (err)
				return 0;
		}
	}
	__atomic_store_n(&__minano_reclaim_budget, high, __ATOMIC_RELEASE);
	return 1;
}
