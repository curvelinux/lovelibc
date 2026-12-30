#define _BSD_SOURCE
#include "minano_internal.h"

/* The default preserves the existing reuse policy. All queue fields are
 * protected by the owning heap's slice lock, even when reclamation is off.
 * Entries are merely free/dirty masks, never pointers into user storage. */
hidden size_t __minano_reclaim_budget = MI_RECLAIM_DISABLED;
hidden volatile int __minano_reclaim_event;
hidden volatile int __minano_reclaim_waiting;
hidden volatile int __minano_reclaim_config_lock;
hidden volatile int __minano_reclaim_release_lock[1];

/* Increment before waking, so a wake racing the wait cannot be lost.
 * Only the optional worker waits on this futex. */
hidden void __minano_reclaim_notify(void)
{
	a_inc(&__minano_reclaim_event);
	if (__atomic_load_n(&__minano_reclaim_waiting, __ATOMIC_SEQ_CST) &&
	    a_swap(&__minano_reclaim_waiting, 0))
		__wake(&__minano_reclaim_event, 1, 1);
}

static void unlink_dirty(mi_heap_t *h, mi_segment_t *seg)
{
	if (seg->reclaim_prev)
		seg->reclaim_prev->reclaim_next = seg->reclaim_next;
	else
		h->reclaim_head = seg->reclaim_next;
	if (seg->reclaim_next)
		seg->reclaim_next->reclaim_prev = seg->reclaim_prev;
	else
		h->reclaim_tail = seg->reclaim_prev;
	seg->reclaim_next = seg->reclaim_prev = 0;
}

static void append_dirty(mi_heap_t *h, mi_segment_t *seg)
{
	seg->reclaim_prev = h->reclaim_tail;
	seg->reclaim_next = 0;
	if (h->reclaim_tail)
		h->reclaim_tail->reclaim_next = seg;
	else
		h->reclaim_head = seg;
	h->reclaim_tail = seg;
}

hidden void __minano_reclaim_sync_locked(mi_heap_t *h, mi_segment_t *seg)
{
	if (!seg->reclaim_tracked)
		return;
	unsigned empty = !seg->used_slices;
	if (seg->reclaim_empty != empty) {
		if (empty) {
			h->reclaim_empty++;
			if (mi_reclaim_enabled()) __minano_reclaim_notify();
		}
		else
			h->reclaim_empty--;
		seg->reclaim_empty = (uint8_t)empty;
	}
	uint32_t old = seg->reclaim_mask;
	uint32_t now = seg->free_slices & seg->dirty_slices;
	if (old == now)
		return;
	h->reclaim_dirty -= (unsigned)__builtin_popcount(old);
	h->reclaim_dirty += (unsigned)__builtin_popcount(now);
	/* Prefer older segments. Newly freed slices refresh a segment's age. */
	if (old && (!now || (now & ~old)))
		unlink_dirty(h, seg);
	if (now && (!old || (now & ~old)))
		append_dirty(h, seg);
	seg->reclaim_mask = now;
	if ((now & ~old) && mi_reclaim_enabled())
		__minano_reclaim_notify();
}

hidden void __minano_reclaim_untrack_locked(mi_heap_t *h, mi_segment_t *seg)
{
	if (seg->reclaim_mask) {
		h->reclaim_dirty -= (unsigned)__builtin_popcount(seg->reclaim_mask);
		unlink_dirty(h, seg);
	}
	if (seg->reclaim_empty)
		h->reclaim_empty--;
	seg->reclaim_empty = 0;
	seg->reclaim_mask = 0;
	seg->reclaim_tracked = 0;
}

hidden int __minano_reclaim_heap_step_locked(mi_heap_t *h, size_t high)
{
	if (high == MI_RECLAIM_DISABLED) {
		h->reclaim_draining = 0;
		return 0;
	}
	size_t low = high / 2;
	if (h->reclaim_dirty > high)
		h->reclaim_draining = 1;
	if (h->reclaim_dirty <= low)
		h->reclaim_draining = 0;
	if (!h->reclaim_draining || !h->reclaim_head)
		return 0;
	mi_segment_t *seg = h->reclaim_head;
	uint32_t mask = seg->reclaim_mask;
	size_t before = h->reclaim_dirty;
	__minano_seg_purge_slices(seg, mask & (0U - mask), 0);
	if (h->reclaim_dirty == before) {
		/* A failed advisory must not starve other candidates. */
		unlink_dirty(h, seg);
		append_dirty(h, seg);
		return 0;
	}
	return 1;
}

/* Only mallopt's opt-in worker sets this state. Keep the fork reset in
 * the core so ordinary static allocations do not pull in thread creation. */
hidden int __minano_reclaim_worker_state;

hidden void __minano_reclaim_fork_child(void)
{
	/* The worker does not survive fork(). The child stays on the original
	 * policy until it explicitly opts in again. No thread creation here. */
	__atomic_store_n(&__minano_reclaim_budget, MI_RECLAIM_DISABLED, __ATOMIC_RELAXED);
	__atomic_store_n(&__minano_reclaim_worker_state, 0, __ATOMIC_RELAXED);
	__minano_reclaim_config_lock = 0;
	__minano_reclaim_release_lock[0] = 0;
	__minano_reclaim_event = 0;
	__minano_reclaim_waiting = 0;
}
