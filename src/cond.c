/*
 * Condition variables on non-coherent memory (ncl/cond.h). Not model-checked.
 *
 * Node-local state per (node, condition variable), ordinary coherent memory:
 *   mine    the node's own count (exact; the line on the device holds the same value)
 *   others  the highest sum of the other nodes' counts read so far (by the polling
 *           waiter or a snapshot)
 *   gen     futex word: bumped whenever mine or others grows or the polling role frees
 * A waiter with snapshot s is woken once others + mine > s. Both only grow, so a
 * stale `others` can only delay a wakeup, never lose one: the poller reads again.
 */
#define _GNU_SOURCE
#include "ncl/cond.h"

#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "ncl/base.h"
#include "ncl/mem.h"

int ncl_cond_poll_us = 5;
int ncl_debug_cond = 0;
uint64_t ncl_debug_cond_delay = 0;

#define SPIN_POLLS 64

struct cond_local {
    _Atomic uint64_t mine;
    _Atomic uint64_t others;
    _Atomic uint32_t gen;
    _Atomic int poller;   /* a waiter of this node polls the device */
    _Atomic int waiters;  /* between prepare and the end of block */
    _Atomic int siglock;  /* serializes this node's count updates */
} NCL_ALIGNED(NCL_CACHELINE);

struct cond_node {
    struct cond_local *c;
    _Atomic uint64_t waits, timeouts, signals, polls, poll_news, sleeps;
};

static struct cond_node nodes[NCL_MAX_NODES];
static _Atomic(struct cond_local *) tabs[NCL_MAX_NODES];

static struct cond_local *local(int node, int cond)
{
    struct cond_local *t = atomic_load_explicit(&tabs[node], memory_order_acquire);
    if (NCL_UNLIKELY(!t)) {
        int n = ncl_sys_cfg()->nconds;
        struct cond_local *x = aligned_alloc(NCL_CACHELINE, sizeof *x * (size_t)(n ? n : 1));
        if (!x)
            abort();
        memset(x, 0, sizeof *x * (size_t)(n ? n : 1));
        /* The device count may be nonzero: this node attached to an existing region. */
        for (int i = 0; i < n; i++)
            atomic_store_explicit(&x[i].mine, ncl_uc_load(ncl_cond_line(i, node)),
                                  memory_order_relaxed);
        struct cond_local *expect = NULL;
        if (atomic_compare_exchange_strong(&tabs[node], &expect, x)) {
            t = x;
        } else {
            free(x);
            t = expect;
        }
        nodes[node].c = t;
    }
    if (cond < 0 || cond >= ncl_sys_cfg()->nconds)
        abort();
    return &t[cond];
}

static void fetch_max(_Atomic uint64_t *a, uint64_t v)
{
    uint64_t cur = atomic_load_explicit(a, memory_order_relaxed);
    while (cur < v && !atomic_compare_exchange_weak_explicit(a, &cur, v, memory_order_release,
                                                             memory_order_relaxed))
        ;
}

/* Sum of the other nodes' counts: one batched read. */
static uint64_t read_others(int cond, int node)
{
    const int N = ncl_sys_cfg()->nnodes;
    ncl_line_t *ls[NCL_MAX_NODES];
    uint64_t v[NCL_MAX_NODES];
    int n = 0;
    for (int k = 0; k < N; k++)
        if (k != node)
            ls[n++] = ncl_cond_line(cond, k);
    ncl_uc_load_many(ls, n, v);
    uint64_t s = 0;
    for (int k = 0; k < n; k++)
        s += v[k];
    return s;
}

static int woken(struct cond_local *cl, uint64_t snap)
{
    uint64_t now = atomic_load_explicit(&cl->others, memory_order_acquire) +
                   atomic_load_explicit(&cl->mine, memory_order_acquire);
    return (int64_t)(now - snap) > 0;
}

static void bump_wake(struct cond_local *cl)
{
    atomic_fetch_add_explicit(&cl->gen, 1, memory_order_release);
    if (atomic_load_explicit(&cl->waiters, memory_order_relaxed) > 0)
        syscall(SYS_futex, (uint32_t *)&cl->gen, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

/* ns until abstime (CLOCK_REALTIME); <= 0 when past. */
static int64_t remaining_ns(const struct timespec *abstime)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (int64_t)(abstime->tv_sec - now.tv_sec) * 1000000000 + (abstime->tv_nsec - now.tv_nsec);
}

uint64_t ncl_cond_prepare(struct ncl_thread *t, int cond)
{
    struct cond_local *cl = local(t->node, cond);
    atomic_fetch_add_explicit(&cl->waiters, 1, memory_order_relaxed);
    uint64_t o = read_others(cond, t->node);
    fetch_max(&cl->others, o);
    return o + atomic_load_explicit(&cl->mine, memory_order_acquire);
}

/* The polling waiter: read until its own snapshot is passed (or time is up), waking the
 * node's sleepers whenever the sum grows. */
static void poll_until(struct cond_local *cl, struct cond_node *cn, int cond, int node, uint64_t snap,
                       const struct timespec *abstime)
{
    struct ncl_backoff bo;
    ncl_backoff_init(&bo);
    unsigned idle = 0;
    while (!woken(cl, snap)) {
        if (abstime && remaining_ns(abstime) <= 0)
            return;
        uint64_t o = read_others(cond, node);
        NCL_STAT(atomic_fetch_add_explicit(&cn->polls, 1, memory_order_relaxed));
        if (o > atomic_load_explicit(&cl->others, memory_order_relaxed)) {
            fetch_max(&cl->others, o);
            NCL_STAT(atomic_fetch_add_explicit(&cn->poll_news, 1, memory_order_relaxed));
            bump_wake(cl);
            idle = 0;
            ncl_backoff_init(&bo);
        } else if (++idle < SPIN_POLLS || ncl_cond_poll_us <= 0) {
            ncl_backoff_capped(&bo, 256);
        } else {
            struct timespec ts = {ncl_cond_poll_us / 1000000, (long)(ncl_cond_poll_us % 1000000) * 1000};
            nanosleep(&ts, NULL);
        }
    }
}

int ncl_cond_block(struct ncl_thread *t, int cond, uint64_t snap, const struct timespec *abstime)
{
    struct cond_local *cl = local(t->node, cond);
    struct cond_node *cn = &nodes[t->node];
    NCL_STAT(atomic_fetch_add_explicit(&cn->waits, 1, memory_order_relaxed));
    int rc = 0;
    for (;;) {
        uint32_t g = atomic_load_explicit(&cl->gen, memory_order_acquire);
        if (woken(cl, snap))
            break;
        int64_t left = abstime ? remaining_ns(abstime) : 10000000;
        if (left <= 0) {
            rc = ETIMEDOUT;
            NCL_STAT(atomic_fetch_add_explicit(&cn->timeouts, 1, memory_order_relaxed));
            break;
        }
        int z = 0;
        if (atomic_compare_exchange_strong(&cl->poller, &z, 1)) {
            poll_until(cl, cn, cond, t->node, snap, abstime);
            atomic_store_explicit(&cl->poller, 0, memory_order_release);
            bump_wake(cl); /* another waiter takes over the polling */
            continue;
        }
        /* Sleep until gen moves (a sum grew, or the polling role is free); the timeout
         * only bounds the wait for abstime. */
        if (left > 10000000)
            left = 10000000;
        struct timespec ts = {left / 1000000000, left % 1000000000};
        NCL_STAT(atomic_fetch_add_explicit(&cn->sleeps, 1, memory_order_relaxed));
        syscall(SYS_futex, (uint32_t *)&cl->gen, FUTEX_WAIT_PRIVATE, g, &ts, NULL, 0);
    }
    atomic_fetch_sub_explicit(&cl->waiters, 1, memory_order_relaxed);
    return rc;
}

int ncl_cond_wait(struct ncl_thread *t, int cond, int lock, struct ncl_qnode *q,
                  const struct timespec *abstime)
{
    uint64_t snap;
    if (NCL_UNLIKELY(ncl_debug_cond & 1)) {
        /* UNSAFE: a signal between the release and the snapshot is lost. */
        ncl_release(lock, NULL, 0);
        if (ncl_debug_cond_delay)
            ncl_lat_spin_cycles(ncl_debug_cond_delay);
        snap = ncl_cond_prepare(t, cond);
    } else {
        snap = ncl_cond_prepare(t, cond);
        if (ncl_debug_cond_delay)
            ncl_lat_spin_cycles(ncl_debug_cond_delay);
        ncl_release(lock, NULL, 0);
    }
    int rc = ncl_cond_block(t, cond, snap, abstime);
    if (q)
        ncl_acquire_q(t, lock, q);
    else
        ncl_acquire(t, lock);
    return rc;
}

void ncl_cond_signal(struct ncl_thread *t, int cond)
{
    struct cond_local *cl = local(t->node, cond);
    while (atomic_exchange_explicit(&cl->siglock, 1, memory_order_acquire))
        ncl_cpu_relax();
    uint64_t v = atomic_load_explicit(&cl->mine, memory_order_relaxed) + 1;
    if (!(ncl_debug_cond & 2)) {
        ncl_uc_store(ncl_cond_line(cond, t->node), v);
        ncl_fence(); /* written back before the count is published locally */
    }
    atomic_store_explicit(&cl->mine, v, memory_order_release);
    atomic_store_explicit(&cl->siglock, 0, memory_order_release);
    NCL_STAT(atomic_fetch_add_explicit(&nodes[t->node].signals, 1, memory_order_relaxed));
    if (atomic_load_explicit(&cl->waiters, memory_order_relaxed) > 0)
        bump_wake(cl);
}

void ncl_cond_broadcast(struct ncl_thread *t, int cond) { ncl_cond_signal(t, cond); }

int ncl_cond_opt(const char *opt, const char *arg)
{
    char *end;
    long v = strtol(arg, &end, 0);
    if (*end || v < 0) {
        fprintf(stderr, "--%s%s: expected a number >= 0\n", strcmp(opt, "poll") ? "debug-" : "",
                strcmp(opt, "poll") ? "cond" : "cond-poll");
        return -1;
    }
    if (!strcmp(opt, "poll"))
        ncl_cond_poll_us = (int)v;
    else if (!strcmp(opt, "debug"))
        ncl_debug_cond = (int)v;
    else
        return -1;
    return 0;
}

void ncl_cond_stats(struct ncl_cond_stats *out)
{
    memset(out, 0, sizeof *out);
    for (int n = 0; n < NCL_MAX_NODES; n++) {
        struct cond_node *cn = &nodes[n];
        out->waits += atomic_load(&cn->waits);
        out->timeouts += atomic_load(&cn->timeouts);
        out->signals += atomic_load(&cn->signals);
        out->polls += atomic_load(&cn->polls);
        out->poll_news += atomic_load(&cn->poll_news);
        out->sleeps += atomic_load(&cn->sleeps);
    }
}
