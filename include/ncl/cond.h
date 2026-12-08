/*
 * Condition variables for NCL locks on non-coherent memory (no cross-node atomics,
 * no cross-node futex). Not model-checked.
 *
 * Shared state: per condition variable, one scan-region line per node (cfg.nconds;
 * ncl_cond_line). Node n's line holds a monotonic count of the wakeups node n issued;
 * only node n writes it (one 8-byte store, serialized within the node), nothing is
 * ever reset. A wait compares the sum of all counts with a snapshot:
 *
 *   wait:   snapshot = sum of the counts      (holding the lock)
 *           release the lock
 *           block until the sum differs from the snapshot
 *           reacquire the lock
 *   signal: own count + 1, written back       (with or without the lock)
 *
 * No lost wakeups: the predicate changes under the lock, and the waiter takes its
 * snapshot under the lock after seeing the predicate false, so a signal that follows
 * the change raises a count after the snapshot. Counts only grow, so the sum grows
 * past the snapshot exactly when some count did.
 *
 * Signal wakes every waiter (as broadcast; POSIX allows a signal to wake more than one,
 * and waiters re-check their predicate). Waiters on one node share the polling: one
 * polls the other nodes' lines (one batched read), the rest sleep on a node-local futex;
 * the node's own count is node-local, so a same-node signal wakes without the device.
 */
#ifndef NCL_COND_H
#define NCL_COND_H

#include <stdint.h>
#include <time.h>

#include "ncl/lock.h"

/* The polling waiter: after a spin phase of 64 polls (pause backoff), sleep this long
 * between polls (us; 0 = never sleep). Default 5. */
extern int ncl_cond_poll_us;
/* DEBUG, UNSAFE (must FAIL ncl_stress --cond): 1 = ncl_cond_wait takes its snapshot
 * after releasing the lock (lost wakeups; widen with ncl_debug_cond_delay), 2 = a
 * signal raises only the node-local count (other nodes' waiters never see it). */
extern int ncl_debug_cond;
/* DEBUG: cycles ncl_cond_wait spins between the snapshot and the release (bit 1: between
 * the release and the snapshot). */
extern uint64_t ncl_debug_cond_delay;

/* Wait on cond, releasing and reacquiring lock (q as ncl_acquire_q; NULL = t->q). The
 * release writes back the lock's whole data range (not with cfg.precise_data). abstime
 * (CLOCK_REALTIME, as pthread_cond_timedwait) may be NULL. Returns 0, or ETIMEDOUT
 * (lock held again either way). Wakeups may be spurious: re-check the predicate. */
int ncl_cond_wait(struct ncl_thread *t, int cond, int lock, struct ncl_qnode *q,
                  const struct timespec *abstime);

/* The two halves of ncl_cond_wait, for callers that release and reacquire the lock
 * themselves (the interposer): ncl_cond_prepare holding the lock, then release it,
 * then ncl_cond_block with the snapshot, then reacquire. Every prepare needs its block. */
uint64_t ncl_cond_prepare(struct ncl_thread *t, int cond);
int ncl_cond_block(struct ncl_thread *t, int cond, uint64_t snap, const struct timespec *abstime);

/* Wake the waiters of cond (all of them, both calls). With or without the lock. */
void ncl_cond_signal(struct ncl_thread *t, int cond);
void ncl_cond_broadcast(struct ncl_thread *t, int cond);

/* --cond-poll US, --debug-cond BITS. opt: "poll", "debug". 0 or -1 (message printed). */
int ncl_cond_opt(const char *opt, const char *arg);

struct ncl_cond_stats {
    uint64_t waits;       /* ncl_cond_block calls */
    uint64_t timeouts;    /* ...that returned ETIMEDOUT */
    uint64_t signals;     /* signal/broadcast calls (each one device store) */
    uint64_t polls;       /* batched reads of the other nodes' lines while waiting */
    uint64_t poll_news;   /* ...that found a higher sum */
    uint64_t sleeps;      /* futex waits */
};
/* Sum over the nodes of this process. */
void ncl_cond_stats(struct ncl_cond_stats *out);

#endif
