/*
 * Barriers on non-coherent memory (ncl/barrier.h). Not model-checked.
 *
 * Node-local state per (node, barrier), ordinary coherent memory:
 *   ep      the node's current episode (advanced when the node sees it complete)
 *   cnt     arrivals of this node's threads in ep (under siglock)
 *   lowest  per parity: lowest node with arrivals in the last completed episode of that
 *           parity (for the serial thread)
 *   gen     futex word: bumped when ep advances or the polling role frees
 */
#define _GNU_SOURCE
#include "ncl/barrier.h"

#include <limits.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "ncl/base.h"
#include "ncl/cond.h"
#include "ncl/mem.h"

int ncl_debug_barrier = 0;

#define SPIN_POLLS 64

struct bar_local {
    _Atomic uint32_t ep;
    _Atomic uint32_t gen;
    uint32_t cnt;          /* under siglock */
    _Atomic int lowest[2];
    _Atomic int poller;
    _Atomic int waiters;
    _Atomic int siglock;
} NCL_ALIGNED(NCL_CACHELINE);

struct bar_node {
    _Atomic uint64_t waits, serials, catchups, polls, sleeps;
};

static struct bar_node nodes[NCL_MAX_NODES];
static _Atomic(struct bar_local *) tabs[NCL_MAX_NODES];

static struct bar_local *local(int node, int b)
{
    struct bar_local *t = atomic_load_explicit(&tabs[node], memory_order_acquire);
    if (NCL_UNLIKELY(!t)) {
        int n = ncl_sys_cfg()->nbarriers;
        size_t sz = sizeof *t * (size_t)(n ? n : 1);
        struct bar_local *x = aligned_alloc(NCL_CACHELINE, sz);
        if (!x)
            abort();
        memset(x, 0, sz);
        struct bar_local *expect = NULL;
        if (atomic_compare_exchange_strong(&tabs[node], &expect, x))
            t = x;
        else {
            free(x);
            t = expect;
        }
    }
    if (b < 0 || b >= ncl_sys_cfg()->nbarriers)
        abort();
    return &t[b];
}

static inline uint32_t tag_of(uint64_t w) { return (uint32_t)(w >> 32); }
static inline uint32_t cnt_of(uint64_t w) { return (uint32_t)w; }

static void lock_sig(struct bar_local *bl)
{
    while (atomic_exchange_explicit(&bl->siglock, 1, memory_order_acquire))
        ncl_cpu_relax();
}
static void unlock_sig(struct bar_local *bl)
{
    atomic_store_explicit(&bl->siglock, 0, memory_order_release);
}

static void bump_wake(struct bar_local *bl)
{
    atomic_fetch_add_explicit(&bl->gen, 1, memory_order_release);
    if (atomic_load_explicit(&bl->waiters, memory_order_relaxed) > 0)
        syscall(SYS_futex, (uint32_t *)&bl->gen, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

/* Move the node from its episode to `to` (> ep), recording the lowest node with
 * arrivals in episode to - 1. Under siglock. Returns 1 if it moved. */
static int advance(struct bar_local *bl, uint32_t to, int lowest)
{
    uint32_t ep = atomic_load_explicit(&bl->ep, memory_order_relaxed);
    if ((int32_t)(to - ep) <= 0)
        return 0;
    atomic_store_explicit(&bl->lowest[(to - 1) & 1], lowest, memory_order_relaxed);
    bl->cnt = 0;
    atomic_store_explicit(&bl->ep, to, memory_order_release);
    return 1;
}

/* Arrivals tagged e in the parity-(e & 1) words v[0..N); *lowest = first node with any. */
static uint64_t arrivals(const uint64_t *v, int N, uint32_t e, int *lowest, int exact)
{
    uint64_t s = 0;
    *lowest = -1;
    for (int k = 0; k < N; k++) {
        if (!cnt_of(v[k]))
            continue;
        if (tag_of(v[k]) != e && (exact || !(ncl_debug_barrier & 1)))
            continue;
        s += cnt_of(v[k]);
        if (*lowest < 0)
            *lowest = k;
    }
    return s;
}

static void read_parity(int b, int parity, int N, uint64_t *v)
{
    ncl_line_t *ls[NCL_MAX_NODES];
    for (int k = 0; k < N; k++)
        ls[k] = ncl_barrier_line(b, parity, k);
    ncl_uc_load_many(ls, N, v);
}

/* The polling waiter of episode e: until it completes (or the node moved on). */
static void poll_episode(struct bar_local *bl, struct bar_node *bn, int b, uint32_t e,
                         unsigned count)
{
    const int N = ncl_sys_cfg()->nnodes;
    uint64_t v[NCL_MAX_NODES];
    struct ncl_backoff bo;
    ncl_backoff_init(&bo);
    unsigned idle = 0;
    while (atomic_load_explicit(&bl->ep, memory_order_acquire) == e) {
        read_parity(b, e & 1, N, v);
        NCL_STAT(atomic_fetch_add_explicit(&bn->polls, 1, memory_order_relaxed));
        int lowest;
        if (arrivals(v, N, e, &lowest, 0) >= count) {
            ncl_fence_acq(); /* the episode's completion read before anything after it */
            lock_sig(bl);
            advance(bl, e + 1, lowest);
            unlock_sig(bl);
            return;
        }
        if (++idle < SPIN_POLLS || ncl_cond_poll_us <= 0) {
            ncl_backoff_capped(&bo, 256);
        } else {
            struct timespec ts = {ncl_cond_poll_us / 1000000, (long)(ncl_cond_poll_us % 1000000) * 1000};
            nanosleep(&ts, NULL);
        }
    }
}

int ncl_barrier_wait(struct ncl_thread *t, int b, unsigned count)
{
    const int node = t->node, N = ncl_sys_cfg()->nnodes;
    struct bar_local *bl = local(node, b);
    struct bar_node *bn = &nodes[node];
    if (!count)
        abort();
    NCL_STAT(atomic_fetch_add_explicit(&bn->waits, 1, memory_order_relaxed));
    atomic_fetch_add_explicit(&bl->waiters, 1, memory_order_relaxed);

    /* The current episode, from the device: the highest tag E, or E + 1 if E's
     * arrivals already reach count. */
    uint32_t cur = 0;
    int cur_lowest = -1, have_cur = 0;
    if (!(ncl_debug_barrier & 2)) {
        uint64_t v[2 * NCL_MAX_NODES];
        ncl_line_t *ls[2 * NCL_MAX_NODES];
        for (int p = 0; p < 2; p++)
            for (int k = 0; k < N; k++)
                ls[p * N + k] = ncl_barrier_line(b, p, k);
        ncl_uc_load_many(ls, 2 * N, v);
        uint32_t E = 0;
        for (int k = 0; k < 2 * N; k++)
            if (cnt_of(v[k]) && tag_of(v[k]) > E)
                E = tag_of(v[k]);
        int lowest;
        uint64_t s = arrivals(v + (E & 1) * N, N, E, &lowest, 1);
        cur = s >= count ? E + 1 : E;
        /* For waiters of cur - 1 on this node (it may complete here, not in their
         * poll): the lowest node with arrivals in it. Its parity lines still hold it
         * (cur + 1 has not started). */
        if (cur != E + 1 && cur > 0)
            arrivals(v + ((cur - 1) & 1) * N, N, cur - 1, &lowest, 1);
        cur_lowest = lowest;
        have_cur = 1;
    }

    lock_sig(bl);
    int moved = 0;
    if (have_cur && advance(bl, cur, cur_lowest)) {
        moved = 1;
        NCL_STAT(atomic_fetch_add_explicit(&bn->catchups, 1, memory_order_relaxed));
    }
    const uint32_t e = atomic_load_explicit(&bl->ep, memory_order_relaxed);
    const uint32_t idx = ++bl->cnt;
    if (!(ncl_debug_barrier & 4)) {
        ncl_uc_store(ncl_barrier_line(b, e & 1, node), ((uint64_t)e << 32) | idx);
        ncl_fence(); /* written back before anyone waits on it */
    }
    unlock_sig(bl);
    if (moved)
        bump_wake(bl);

    for (;;) {
        uint32_t g = atomic_load_explicit(&bl->gen, memory_order_acquire);
        if (atomic_load_explicit(&bl->ep, memory_order_acquire) != e)
            break;
        int z = 0;
        if (atomic_compare_exchange_strong(&bl->poller, &z, 1)) {
            poll_episode(bl, bn, b, e, count);
            atomic_store_explicit(&bl->poller, 0, memory_order_release);
            bump_wake(bl); /* the episode moved on, or another waiter takes over */
            continue;
        }
        NCL_STAT(atomic_fetch_add_explicit(&bn->sleeps, 1, memory_order_relaxed));
        syscall(SYS_futex, (uint32_t *)&bl->gen, FUTEX_WAIT_PRIVATE, g, NULL, NULL, 0);
    }
    atomic_fetch_sub_explicit(&bl->waiters, 1, memory_order_relaxed);
    /* lowest[e & 1] is episode e's until e + 2 completes, which needs this thread. */
    int serial = idx == 1 && atomic_load_explicit(&bl->lowest[e & 1], memory_order_relaxed) == node;
    if (serial)
        NCL_STAT(atomic_fetch_add_explicit(&bn->serials, 1, memory_order_relaxed));
    return serial;
}

void ncl_barrier_stats(struct ncl_barrier_stats *out)
{
    memset(out, 0, sizeof *out);
    for (int n = 0; n < NCL_MAX_NODES; n++) {
        struct bar_node *bn = &nodes[n];
        out->waits += atomic_load(&bn->waits);
        out->serials += atomic_load(&bn->serials);
        out->catchups += atomic_load(&bn->catchups);
        out->polls += atomic_load(&bn->polls);
        out->sleeps += atomic_load(&bn->sleeps);
    }
}
