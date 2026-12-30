#define _BSD_SOURCE
#include <signal.h>
#include <time.h>
#include "minano_internal.h"

extern hidden int __minano_reclaim_worker_state; /* 0 absent, 2 running */

static int try_lock(volatile int *lock)
{
	return a_cas(lock, 0, INT_MIN + 1) == 0;
}

/* Unlike ordinary libc locks, this lock is taken before the first internal
 * thread exists. Always acquire it, including in single-threaded mode. */
static void config_lock(void)
{
	while (a_cas(&__minano_reclaim_config_lock, 0, 1))
		__futexwait(&__minano_reclaim_config_lock, 1, 1);
}

static void config_unlock(void)
{
	a_store(&__minano_reclaim_config_lock, 0);
	__wake(&__minano_reclaim_config_lock, 1, 1);
}

/* +1 progress, -1 retry, 0 idle. Caller holds seg_lock. */
static int reclaim_global_step_locked(void)
{
	for (mi_segment_t *seg = __minano_free_segs; seg; seg = seg->next) {
		uint32_t mask = seg->dirty_slices;
		if (!mask)
			continue;
		__minano_seg_purge_slices(seg, mask & (0U - mask), 0);
		if (seg->dirty_slices == mask)
			return -1;
		if (!seg->dirty_slices)
			__atomic_sub_fetch(&__minano_warm_seg_cnt, 1, __ATOMIC_RELAXED);
		return 1;
	}
	return 0;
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

static int reclaim_round(size_t high, mi_segment_t **release)
{
	uint64_t now = 0;
	if (high && high != MI_RECLAIM_DISABLED) {
		struct timespec ts;
		if (__clock_gettime(CLOCK_MONOTONIC, &ts))
			return -1;
		now = (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
	}
	int work = 0, pending = 0;
	if (try_lock(__minano_heaps_lock)) {
		for (mi_heap_t *h = __minano_active_heaps; h; h = h->next_heap) {
			if (!try_lock(h->slice_lock)) {
				pending = 1;
				continue;
			}
			/* Always retire surplus/unbudgeted empty mappings, including
			 * those deferred before switching back to stock. */
			mi_segment_t *seg = __minano_reclaim_pick_empty_locked(h);
			if (seg) {
				pending = 1;
				work |= __minano_reclaim_empty_locked(h, seg, release);
			} else if (high != MI_RECLAIM_DISABLED &&
			    (h->reclaim_dirty > high ||
			    (h->reclaim_draining && h->reclaim_dirty > high / 2))) {
				pending = 1;
				if (heap_ready(h, high, now))
					work |= __minano_reclaim_heap_step_locked(h, high);
			} else {
				h->reclaim_draining = 0;
			}
			mi_slice_unlock(h);
		}
		mi_heaps_unlock();
	} else pending = 1;
	if (high != MI_RECLAIM_DISABLED) {
		if (try_lock(__minano_seg_lock)) {
			int r = __minano_reclaim_abandoned_step_locked();
			work |= r > 0;
			pending |= r < 0;
			if (!high) {
				r = reclaim_global_step_locked();
				work |= r > 0;
				pending |= r < 0;
			}
			mi_seg_unlock();
		} else pending = 1;
	}
	return work ? 1 : pending ? -1 : 0;
}

static void *reclaim_worker(void *arg)
{
	(void)arg;
	__pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, 0);
	for (;;) {
		int event = __atomic_load_n(&__minano_reclaim_event, __ATOMIC_SEQ_CST);
		mi_segment_t *release = 0;
		config_lock();
		/* Fork waits for detached worker mappings to be cached/released.
		 * No allocation path takes this gate. */
		LOCK(__minano_reclaim_release_lock);
		size_t high = __atomic_load_n(&__minano_reclaim_budget, __ATOMIC_ACQUIRE);
		int work = reclaim_round(high, &release);
		config_unlock();
		while (release) {
			mi_segment_t *next = release->next;
			release->next = 0;
			/* Both dirty-slice purge and __munmap run outside the
			 * allocator locks. Clean segments may be cached for reuse. */
			__minano_release_empty_segment(release, 0);
			release = next;
		}
		UNLOCK(__minano_reclaim_release_lock);
		if (work) {
			struct timespec delay = { .tv_nsec = work > 0 ? 1000000L : 50000000L };
			__clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, 0);
			continue;
		}
		/* Nothing to do: no periodic timer wakeups. Publish waiter
		 * state before checking the event to close the sleep race. */
		__atomic_store_n(&__minano_reclaim_waiting, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&__minano_reclaim_event, __ATOMIC_SEQ_CST) == event)
			__futexwait(&__minano_reclaim_event, event, 1);
		__atomic_store_n(&__minano_reclaim_waiting, 0, __ATOMIC_SEQ_CST);
	}
	return 0;
}

hidden int __minano_reclaim_set_budget(size_t high)
{
	int saved_errno = errno;
	sigset_t old;
	__block_app_sigs(&old);
	config_lock();
	int state = __minano_reclaim_worker_state;
	if (high != MI_RECLAIM_DISABLED && state != 2) {
		pthread_t thread;
		pthread_attr_t attr = { 0 };
		attr._a_stacksize = 32768;
		attr._a_guardsize = PAGE_SIZE;
		attr._a_detach = PTHREAD_CREATE_DETACHED;
		int err = __pthread_create_daemon(&thread, &attr, reclaim_worker, 0);
		if (err) {
			config_unlock();
			__restore_sigs(&old);
			errno = saved_errno;
			return 0;
		}
		__minano_reclaim_worker_state = 2;
	}
	/* Reset hysteresis/quiet history for a genuine policy transition. */
	if (high != __atomic_load_n(&__minano_reclaim_budget, __ATOMIC_RELAXED)) {
		mi_heaps_lock();
		for (mi_heap_t *h = __minano_active_heaps; h; h = h->next_heap) {
			mi_slice_lock(h);
			h->reclaim_draining = 0;
			h->reclaim_seen = h->reclaim_activity;
			h->reclaim_quiet_since = 0;
			mi_slice_unlock(h);
		}
		__atomic_store_n(&__minano_reclaim_budget, high, __ATOMIC_RELEASE);
		mi_heaps_unlock();
	}
	__minano_reclaim_notify();
	config_unlock();
	__restore_sigs(&old);
	errno = saved_errno;
	return 1;
}
