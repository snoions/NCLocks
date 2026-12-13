#define _GNU_SOURCE /* sched_getcpu */
#include "ncl/base.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

unsigned ncl_backoff_cap = 1024;
unsigned ncl_backoff_yield_every = 8;

_Atomic unsigned long long ncl_yield_count, ncl_yield_shared_waits;
_Atomic uint64_t ncl_yield_shared_cpus[NCL_YIELD_CPU_WORDS];

void ncl_backoff_yield(struct ncl_backoff *bo)
{
    atomic_fetch_add_explicit(&ncl_yield_count, 1, memory_order_relaxed);
    if (bo->shared) {
        sched_yield();
        return;
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    sched_yield();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if ((t1.tv_sec - t0.tv_sec) * 1000000000LL + (t1.tv_nsec - t0.tv_nsec) >= NCL_BACKOFF_SHARED_NS) {
        bo->shared = 1; /* another thread ran: yield on every poll from now on */
        atomic_fetch_add_explicit(&ncl_yield_shared_waits, 1, memory_order_relaxed);
        int c = sched_getcpu(); /* diagnostics: where waits found their CPU shared */
        if (c >= 0 && c < 64 * NCL_YIELD_CPU_WORDS)
            atomic_fetch_or_explicit(&ncl_yield_shared_cpus[c / 64], 1ull << (c % 64), memory_order_relaxed);
    }
}
int ncl_fast_release = NCL_FASTREL_SCAN; /* hint/always are UNSAFE, see base.h */
uint64_t ncl_debug_reset_delay = 0;

const char *const ncl_path_names[NCL_PATH__COUNT] = {
    [NCL_PATH_LAMPORT_FAST] = "lamport_fast",
    [NCL_PATH_LAMPORT_SLOW] = "lamport_slow",
    [NCL_PATH_TOURNAMENT] = "tournament",
    [NCL_PATH_HYBRID_FAST] = "hybrid_fast",
    [NCL_PATH_HYBRID_SLOW] = "hybrid_slow",
    [NCL_PATH_SERVER] = "server",
    [NCL_PATH_FASTSRV_FAST] = "fastsrv_fast",
    [NCL_PATH_FASTSRV_SLOW] = "fastsrv_slow",
    [NCL_PATH_LOCAL_HANDOFF] = "local_handoff",
    [NCL_PATH_GLOBAL_HANDOFF] = "global_handoff",
    [NCL_PATH_PTHREAD] = "pthread",
    [NCL_PATH_BAKERY_FAST] = "bakery_fast",
    [NCL_PATH_BAKERY_WAIT] = "bakery_wait",
};

static int pow2ceil(int n)
{
    int p = 1;
    while (p < n)
        p <<= 1;
    return p;
}

static size_t lam_lines(int P) { (void)P; return 2; }   /* x, y; b[] is in scan */
static size_t split_lines(int P) { (void)P; return 2; } /* race, door; present[] in scan */
static size_t tree_lines(int P) { return 3 * (size_t)(pow2ceil(P) - 1); }
static size_t top_lines(void) { return 3; }
static size_t ak_lines(int P) { return 4 + 2 * (size_t)P; }

int ncl_bakery_arity = 0;

/* BAKERY tree (arity k; k < 2 or k >= P: one flat node): level l has cnt[l]
 * entities (cnt[0] = P participants, cnt[l+1] = ceil(cnt[l] / k)); its nodes
 * hold the cnt[l] seats in groups of k, so a node's width is the number of
 * children that exist. Levels stop when one entity is left (the holder).
 * Returns the slot lines (sum of cnt[l] over the levels). */
static size_t bak_tree_lines(int P, int k, int *levels, int *cnt)
{
    if (k < 2 || k >= P)
        k = P;
    size_t lines = 0;
    int n = P, L = 0;
    while (n > 1) {
        if (cnt)
            cnt[L] = n;
        lines += (size_t)n;
        L++;
        n = (n + k - 1) / k;
    }
    if (P == 1) { /* one participant: one node of width 1 */
        if (cnt)
            cnt[0] = 1;
        lines = 1;
        L = 1;
    }
    if (levels)
        *levels = L;
    return lines;
}

size_t ncl_base_nlines(ncl_alg_t alg, int P)
{
    switch (alg) {
    case NCL_ALG_LAMPORT: return lam_lines(P);
    case NCL_ALG_TOURNAMENT:
        return (ncl_tour_hot_probe ? 1 : 0) + (ncl_hot_k ? 4 * (size_t)ncl_hot_k + 1 : 0) +
               (tree_lines(P) ? tree_lines(P) : 1);
    case NCL_ALG_REACTIVE: /* the tournament part as TOURNAMENT's (g2: hot lines too) */
        return 1 + lam_lines(P) + (ncl_hot_k ? 4 * (size_t)ncl_hot_k + 1 : 0) +
               (tree_lines(P) ? tree_lines(P) : 1);
    case NCL_ALG_HYBRID: return split_lines(P) + tree_lines(P) + top_lines();
    case NCL_ALG_SERVER: return 0;
    case NCL_ALG_FASTSRV: return split_lines(P) + top_lines();
    case NCL_ALG_AK: return ak_lines(P) + tree_lines(P) + top_lines();
    case NCL_ALG_AKSRV: return ak_lines(P) + top_lines();
    case NCL_ALG_PTHREAD: return 1;
    case NCL_ALG_BAKERY: return 0; /* slots are in scan */
    }
    return 0;
}

/* REACTIVE: the bakery is a third mode for this lock (ncl_react_bak). */
static int rx_bak_on(int P) { return ncl_react_bak && P <= ncl_react_bak; }

size_t ncl_base_nscan(ncl_alg_t alg, int P)
{
    switch (alg) {
    case NCL_ALG_REACTIVE: /* Lamport's b[], then (ncl_react_bak) the flat bakery's slots */
        return (size_t)P * (rx_bak_on(P) ? 2 : 1);
    case NCL_ALG_LAMPORT:            /* b[] */
    case NCL_ALG_HYBRID: return (size_t)P; /* present[] */
    case NCL_ALG_BAKERY: return bak_tree_lines(P, ncl_bakery_arity, NULL, NULL);
    case NCL_ALG_FASTSRV: return (size_t)P + 1; /* present[] + server reset marker */
    case NCL_ALG_TOURNAMENT:
    case NCL_ALG_SERVER:
    case NCL_ALG_AK:
    case NCL_ALG_AKSRV:
    case NCL_ALG_PTHREAD: return 0;
    }
    return 0;
}

/* TOURNAMENT and REACTIVE's tournament part: [tree], or (ncl_hot_k)
 * [hot_mode][hot_owner[k]][R][H][tree]. */
static void bind_tour(struct ncl_base *b, ncl_line_t *lines)
{
    b->hot_mode = NULL;
    if (ncl_hot_k) {
        b->hot_mode = lines;
        b->hot_owner = lines + 1;
        b->hot_r = b->hot_owner + ncl_hot_k;
        b->hot_tree = b->hot_r + 3;
        b->tree = b->hot_tree + 3 * (ncl_hot_k - 1);
    } else {
        b->tree = lines;
    }
}

/* Node-wide reactive state when the caller sets none (one node per process). */
static struct ncl_rx_node rx_node_default;

void ncl_base_bind(struct ncl_base *b, ncl_alg_t alg, int P, ncl_line_t *lines, ncl_line_t *scan)
{
    memset(b, 0, sizeof *b);
    b->rxn = &rx_node_default;
    b->alg = alg;
    b->P = P;
    b->leaves = pow2ceil(P);
    b->reset_hint = -1;
    /* g2: no slot. Set for every algorithm: with per-lock algorithms the detach and
     * the lease scan look at every lock's my_slot. */
    atomic_store_explicit(&b->my_slot, -1, memory_order_relaxed);
    switch (alg) {
    case NCL_ALG_LAMPORT:
        b->lam = lines;
        b->lam_b = scan;
        break;
    case NCL_ALG_TOURNAMENT: /* [hot_mode (ncl_tour_hot_probe)][tree], or (ncl_hot_k)
                                [hot_mode][hot_owner[k]][R][H][tree] */
        b->mode = NULL;
        b->hot_mode = NULL;
        if (ncl_tour_hot_probe) {
            b->mode = lines;
            b->tree = lines + 1;
        } else {
            bind_tour(b, lines);
        }
        break;
    case NCL_ALG_HYBRID:
        b->split = lines;
        b->present = scan;
        b->npresent = P;
        b->tree = lines + split_lines(P);
        b->top = b->tree + tree_lines(P);
        break;
    case NCL_ALG_SERVER:
        break;
    case NCL_ALG_FASTSRV:
        b->split = lines;
        b->present = scan;
        b->npresent = P + 1;
        b->top = lines + split_lines(P);
        break;
    case NCL_ALG_AK:
        b->ak = lines;
        b->tree = lines + ak_lines(P);
        b->top = b->tree + tree_lines(P);
        break;
    case NCL_ALG_AKSRV:
        b->ak = lines;
        b->top = lines + ak_lines(P);
        break;
    case NCL_ALG_PTHREAD:
        b->mtx = (pthread_mutex_t *)(void *)lines;
        break;
    case NCL_ALG_BAKERY:
        b->bak = scan;
        bak_tree_lines(P, ncl_bakery_arity, &b->bak_levels, b->bak_cnt);
        b->bak_k = ncl_bakery_arity >= 2 && ncl_bakery_arity < P ? ncl_bakery_arity : P;
        break;
    case NCL_ALG_REACTIVE: /* [mode][x, y][tour] or (ncl_react_layout) [x, y][mode][tour]; b[] in
                              scan; [tour] as TOURNAMENT's (bind_tour) */
        if (ncl_react_layout) {
            b->lam = lines;
            b->mode = lines + lam_lines(P);
        } else {
            b->mode = lines;
            b->lam = lines + 1;
        }
        b->lam_b = scan;
        b->bak = rx_bak_on(P) ? scan + P : NULL;
        bind_tour(b, lines + 1 + lam_lines(P));
        /* Start from the current mode (set by the creator, or 0). */
        {
            uint64_t m0 = ncl_uc_load(b->mode);
            b->rx_guess = b->rx_lastm = m0 == 1 || (m0 == 2 && b->bak) ? (int)m0 : 0;
        }
        break;
    }
}

_Static_assert(sizeof(pthread_mutex_t) <= sizeof(ncl_line_t), "pthread_mutex_t must fit one line");

int ncl_base_init_shared(ncl_alg_t alg, ncl_line_t *lines)
{
    if (alg != NCL_ALG_PTHREAD)
        return 0;
    pthread_mutexattr_t a;
    int rc = pthread_mutexattr_init(&a);
    if (!rc)
        rc = pthread_mutexattr_setpshared(&a, PTHREAD_PROCESS_SHARED);
    if (!rc)
        rc = pthread_mutex_init((pthread_mutex_t *)(void *)lines, &a);
    pthread_mutexattr_destroy(&a);
    if (rc)
        fprintf(stderr, "ncl: pthread_mutex_init: %s\n", strerror(rc));
    return rc ? -1 : 0;
}

static void await_eq(ncl_line_t *l, uint64_t v)
{
    struct ncl_backoff bo;
    ncl_backoff_init(&bo);
    while (ncl_uc_load(l) != v)
        ncl_backoff(&bo);
}

/* ---- (a) Lamport's fast mutex ------------------------------------------ */

#define LAM_X(b) (&(b)->lam[0])
#define LAM_Y(b) (&(b)->lam[1])
#define LAM_B(b, i) (&(b)->lam_b[(i)])
/* REACTIVE: y while the tournament is active (never a participant + 1). */
#define RX_INVALID (~(uint64_t)0)

/* Wait until y == 0 (returns 0) or y == RX_INVALID (returns 1). */
static int await_y_free(struct ncl_base *b)
{
    struct ncl_backoff bo;
    ncl_backoff_init(&bo);
    for (;;) {
        uint64_t v = ncl_uc_load(LAM_Y(b));
        if (v == 0)
            return 0;
        if (v == RX_INVALID)
            return 1;
        ncl_backoff(&bo);
    }
}

uint64_t ncl_debug_lamport_delay = 0, ncl_debug_mode_delay = 0;
static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* REACTIVE timing: the TSC (ncl_cycles, a few ns; clock_gettime costs ~20 ns, two per
 * acquisition were ~7% of a bakery-mode acquisition on cached-flush), converted to ns
 * where stored. 0 means "not timed". */
static inline uint64_t rx_now(void) { return ncl_cycles(); }
static inline uint64_t rx_ns_since(uint64_t t0) { return ncl_cycles_to_ns(ncl_cycles() - t0); }

/* REACTIVE latency trigger (ncl_react_lat_win): Lamport slow time is timed from the
 * first contention seen (a retry or the slow path) to the return. Nothing is timed
 * on an uncontended acquisition. */
static inline void lat_mark(uint64_t *ts)
{
    if (ncl_react_lat_win && !*ts)
        *ts = rx_now();
}
static inline void lat_done(uint64_t ts, struct ncl_base_stats *st)
{
    if (ts)
        st->react_slow_ns += rx_ns_since(ts);
}

int ncl_debug_react = 0;

/* Returns the path, or -1 if the Lamport lock is RX_INVALID (REACTIVE: the
 * tournament is active; we hold nothing and b[i] is 0). Plain Lamport never
 * sees it. takeover (REACTIVE, a tournament holder switching back): treat
 * RX_INVALID as free.
 * A late y store can overwrite RX_INVALID: a node reads y == 0, stalls, and
 * stores y = me after another node acquired, switched to the tournament and
 * released y = RX_INVALID. That node wrote x after ours, so the late node
 * always takes the slow path; a slow-path success therefore re-reads `mode`
 * and, if the tournament is active, restores RX_INVALID (it holds the Lamport
 * lock by Lamport's rules, so nobody else writes y meanwhile) and gives up. A
 * fast-path success needs x unchanged since our store, so no switch can have
 * happened in between. */
static int lamport_lock_x(struct ncl_base *b, int i, struct ncl_base_stats *st, int takeover)
{
    const uint64_t me = (uint64_t)i + 1; /* 0 means empty */
    int slow = 0;
    uint64_t ts = 0;
start:
    ncl_uc_store(LAM_B(b, i), 1);
    ncl_fence_ss();
    ncl_uc_store(LAM_X(b), me);
    ncl_fence(); /* (1) x = me before reading y */
    uint64_t y = ncl_uc_load(LAM_Y(b));
    if (y != 0 && !(takeover && y == RX_INVALID)) {
        lat_mark(&ts);
        ncl_uc_store(LAM_B(b, i), 0);
        if ((y == RX_INVALID || await_y_free(b)) && !takeover) {
            lat_done(ts, st);
            return -1;
        }
        NCL_STAT(st->lamport_retries++);
        st->contended++;
        st->retried++;
        goto start;
    }
    if (NCL_UNLIKELY(ncl_debug_lamport_delay))
        ncl_lat_spin_cycles(ncl_debug_lamport_delay); /* widen the late-y-store window */
    ncl_uc_store(LAM_Y(b), me);
    ncl_fence(); /* (2) y = me before reading x */
    if (ncl_uc_load(LAM_X(b)) != me) {
        lat_mark(&ts);
        slow = 1;
        st->contended++;
        ncl_uc_store(LAM_B(b, i), 0);
        ncl_fence(); /* b[i] = 0 before scanning b[] */
        /* Wait for every b[j] == 0, in index order. A batched first pass
         * reads all slots at once; only nonzero ones are then awaited. */
        uint64_t nl = 0;
        for (int j = 0; (j = ncl_uc_scan_first(LAM_B(b, 0), b->P, j, b->P - j, -1, &nl)) >= 0; j++)
            await_eq(LAM_B(b, j), 0);
        if (ncl_uc_load(LAM_Y(b)) != me) {
            if (await_y_free(b) && !takeover) {
                lat_done(ts, st);
                return -1;
            }
            NCL_STAT(st->lamport_retries++);
            st->retried++;
            goto start;
        }
        if (b->alg == NCL_ALG_REACTIVE && !takeover)
            NCL_STAT(st->react_slow_mode_reads++);
        if (b->alg == NCL_ALG_REACTIVE && !takeover && !(ncl_debug_react & 16) &&
            ncl_uc_load(b->mode) != 0) {
            /* Our y overwrote RX_INVALID: restore it and go to the active mode. */
            ncl_fence();
            ncl_uc_store(LAM_Y(b), RX_INVALID);
            ncl_fence();
            lat_done(ts, st);
            return -1;
        }
    }
    ncl_fence_acq(); /* lock acquired (by a load) before critical-section accesses */
    lat_done(ts, st);
    return slow ? NCL_PATH_LAMPORT_SLOW : NCL_PATH_LAMPORT_FAST;
}

static int lamport_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    return lamport_lock_x(b, i, st, 0);
}

static void lamport_unlock(struct ncl_base *b, int i)
{
    ncl_fence(); /* critical-section effects (incl. data writeback) first */
    ncl_uc_store(LAM_Y(b), 0);
    ncl_fence_ss();
    ncl_uc_store(LAM_B(b, i), 0);
}

/* ---- (b) Tournament of Peterson locks ---------------------------------- */

/* Internal node k (1..leaves-1): [flag0, flag1, turn]. */
#define T_FLAG(b, k, s) (&(b)->tree[3 * ((k) - 1) + (s)])
#define T_TURN(b, k) (&(b)->tree[3 * ((k) - 1) + 2])

static void peterson_announce(ncl_line_t *flag_me, ncl_line_t *turn, uint64_t side)
{
    ncl_uc_store(flag_me, 1);
    ncl_fence_ss();
    ncl_uc_store(turn, side); /* "victim" convention */
    ncl_fence();
}

static int peterson_may_enter(ncl_line_t *flag_other, ncl_line_t *turn, uint64_t side)
{
    if (ncl_meta_batching_for(flag_other)) { /* both reads in one batch; either order is safe */
        ncl_line_t *ls[2] = {flag_other, turn};
        uint64_t v[2];
        ncl_uc_load_many(ls, 2, v);
        return !(v[0] && v[1] == side);
    }
    return !(ncl_uc_load(flag_other) && ncl_uc_load(turn) == side);
}

/* Returns 1 if it had to wait (the other side was competing). */
static int peterson_lock(ncl_line_t *flag_me, ncl_line_t *flag_other, ncl_line_t *turn,
                         uint64_t side)
{
    peterson_announce(flag_me, turn, side);
    struct ncl_backoff bo;
    ncl_backoff_init(&bo);
    int waited = 0;
    while (!peterson_may_enter(flag_other, turn, side)) {
        waited = 1;
        ncl_backoff(&bo);
    }
    return waited;
}

static void tournament_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    for (int pos = b->leaves + i; pos > 1; pos >>= 1) {
        int k = pos >> 1, s = pos & 1;
        if (peterson_lock(T_FLAG(b, k, s), T_FLAG(b, k, 1 - s), T_TURN(b, k), (uint64_t)s) && st)
            st->contended++;
    }
    ncl_fence_acq(); /* the last level's entry check (loads) decided */
}

/* Release root to leaf: releasing a lower level first would let a sibling
 * climb onto a side we still occupy higher up. Store-store ordered. */
static void tournament_unlock_nofence(struct ncl_base *b, int i)
{
    int path[32], depth = 0;
    for (int pos = b->leaves + i; pos > 1; pos >>= 1)
        path[depth++] = pos;
    for (int d = depth - 1; d >= 0; d--) {
        int pos = path[d];
        ncl_uc_store(T_FLAG(b, pos >> 1, pos & 1), 0);
        if (d)
            ncl_fence_ss();
    }
}

/* ---- (b) with prefix retention (design §4g g1) ---------------------------
 * Level l (1 = leaf, depth = root) of participant i: position pos = (leaves +
 * i) >> (l - 1) in the heap-numbered tree; node pos >> 1, side pos & 1. */

int ncl_retain = 0;
int ncl_retain_check = NCL_RETAIN_CHECK_ACQUIRE; /* measured on CXL: the release check costs more than it saves */
int ncl_retain_max = 0;
int ncl_retain_probe = 16;
int ncl_tour_hot_probe;
int ncl_hot_k, ncl_hot_window_us = 100, ncl_hot_lease_us = 250, ncl_hot_admit_always;
uint64_t ncl_hot_window_cycles, ncl_hot_lease_cycles;
_Atomic int ncl_hot_held;
int ncl_debug_hot;
uint64_t ncl_debug_hot_delay;
_Atomic int ncl_retained_locks;
int ncl_debug_retain = 0;
uint64_t ncl_debug_retain_delay = 0;

int ncl_tour_depth(const struct ncl_base *b) { return __builtin_ctz((unsigned)b->leaves); }

static int lvl_pos(const struct ncl_base *b, int i, int l) { return (b->leaves + i) >> (l - 1); }
static ncl_line_t *lvl_flag_me(const struct ncl_base *b, int i, int l)
{
    int pos = lvl_pos(b, i, l);
    return T_FLAG(b, pos >> 1, pos & 1);
}
static ncl_line_t *lvl_flag_other(const struct ncl_base *b, int i, int l)
{
    int pos = lvl_pos(b, i, l);
    return T_FLAG(b, pos >> 1, 1 - (pos & 1));
}

void ncl_tour_kept_lines(const struct ncl_base *b, int i, int kept, ncl_line_t **out)
{
    for (int l = 1; l <= kept; l++)
        out[l - 1] = lvl_flag_other(b, i, l);
}


static void set_kept(struct ncl_base *b, int kept)
{
    int old = atomic_load_explicit(&b->kept_levels, memory_order_relaxed);
    if (!old && kept)
        atomic_fetch_add_explicit(&ncl_retained_locks, 1, memory_order_relaxed);
    else if (old && !kept)
        atomic_fetch_sub_explicit(&ncl_retained_locks, 1, memory_order_relaxed);
    atomic_store_explicit(&b->kept_levels, kept, memory_order_relaxed);
}

/* Release levels hi down to lo (hi >= lo), root side first. A store-store fence
 * separates levels: a sibling must not win a lower level while we still occupy
 * its side higher up. */
static void drop_levels(struct ncl_base *b, int i, int hi, int lo)
{
    for (int l = hi; l >= lo; l--) {
        ncl_uc_store(lvl_flag_me(b, i, l), 0);
        if (l > lo)
            ncl_fence_ss();
    }
}

/* Learned keep height (holding the submutex). keep_need == 0: not set up. */
static void keep_setup(struct ncl_base *b, int depth)
{
    if (!b->keep_need) {
        b->keep_cap = depth - 1;
        b->keep_need = ncl_retain_probe;
        b->keep_run = 0;
        b->keep_probing = 0;
    }
}

/* A waiter on level w: keep below it, probe again later. */
static void keep_lower(struct ncl_base *b, int w, struct ncl_base_stats *st)
{
    if (ncl_retain_probe <= 0 || !b->keep_need || w < 1)
        return;
    if (w - 1 < b->keep_cap) {
        b->keep_cap = w - 1;
        if (st)
            NCL_STAT(st->ret_cap_lowers++);
    }
    if (b->keep_need < NCL_RETAIN_PROBE_MAX)
        b->keep_need *= 2;
    b->keep_run = 0;
    b->keep_probing = 0;
}

/* At every global release: the cap for this release. */
static int keep_tick(struct ncl_base *b, int depth, struct ncl_base_stats *st)
{
    if (ncl_retain_probe <= 0)
        return depth - 1;
    keep_setup(b, depth);
    if (++b->keep_run >= b->keep_need) {
        b->keep_run = 0;
        if (b->keep_probing && b->keep_need > ncl_retain_probe)
            b->keep_need /= 2; /* the last probe held for a whole interval */
        b->keep_probing = 0;
        if (b->keep_cap < depth - 1) {
            b->keep_cap++;
            b->keep_probing = 1;
            NCL_STAT(st->ret_cap_raises++);
        }
    }
    return b->keep_cap;
}

void ncl_tour_drop(struct ncl_base *b, int i, int lowest, int waiter, struct ncl_base_stats *st)
{
    int kept = atomic_load_explicit(&b->kept_levels, memory_order_relaxed);
    if (lowest < 1)
        lowest = 1;
    if (kept < lowest)
        return;
    if (waiter)
        keep_lower(b, waiter, st);
    drop_levels(b, i, kept, lowest);
    ncl_fence(); /* the drop is visible before the submutex goes to a climber */
    set_kept(b, lowest - 1);
}

/* Wait at level l (announced) until Peterson lets us in. At C's top with g2
 * (ncl_hot_k), the entry check also reads hot_mode, ordered after the level's
 * flag and turn (ncl_fence_ll; one round trip on cached-flush), exactly as
 * reactive reads `mode` (tournament_lock_mode): the value of the successful
 * check counts. Returns hot_mode (0 elsewhere). */
static uint64_t level_wait(struct ncl_base *b, int i, int l, int depth, int waited,
                           struct ncl_base_stats *st)
{
    const int pos = lvl_pos(b, i, l);
    const uint64_t side = (uint64_t)(pos & 1);
    ncl_line_t *fot = lvl_flag_other(b, i, l), *turn = T_TURN(b, pos >> 1);
    struct ncl_backoff bo;
    ncl_backoff_init(&bo);
    /* REACTIVE with g1/g2: reactive's `mode` in the same batch, last (as
     * tournament_lock_mode reads it at the root). */
    const int rx = b->alg == NCL_ALG_REACTIVE;
    if ((!ncl_hot_k && !rx) || l != depth) {
        while (!peterson_may_enter(fot, turn, side)) {
            waited = 1;
            ncl_backoff(&bo);
        }
        if (waited && st)
            st->contended++;
        return 0;
    }
    uint64_t stale = 0;
    if (ncl_hot_k && NCL_UNLIKELY(ncl_debug_hot & 8)) {
        /* UNSAFE: hot_mode read before the entry check, so it can predate the
         * release the check observes (a claim in between is missed). */
        stale = ncl_uc_load(b->hot_mode);
        if (ncl_debug_hot_delay)
            ncl_lat_spin_cycles(ncl_debug_hot_delay);
    }
    const int hm = ncl_hot_k && !(ncl_debug_hot & 8);
    for (;;) {
        ncl_line_t *ls[4] = {fot, turn};
        uint64_t v[4];
        int n = 2;
        if (hm)
            ls[n++] = b->hot_mode;
        if (rx)
            ls[n++] = b->mode;
        ncl_uc_load_many_ordered(ls, n, v);
        if (!(v[0] && v[1] == side)) {
            if (waited && st)
                st->contended++;
            if (rx)
                b->rx_seen = v[n - 1];
            return !ncl_hot_k ? 0 : hm ? v[2] : stale;
        }
        waited = 1;
        ncl_backoff(&bo);
    }
}

/* Climb levels from..depth with plain Peterson. Returns hot_mode as read at C's
 * top (level_wait), 0 if from > depth. */
static uint64_t climb(struct ncl_base *b, int i, int from, int depth, struct ncl_base_stats *st)
{
    uint64_t mode = 0;
    for (int l = from; l <= depth; l++) {
        int pos = lvl_pos(b, i, l);
        peterson_announce(lvl_flag_me(b, i, l), T_TURN(b, pos >> 1), (uint64_t)(pos & 1));
        mode = level_wait(b, i, l, depth, 0, st);
    }
    return mode;
}

/* Returns hot_mode as read at C's top (g2), else 0. */
static uint64_t tournament_lock_retain(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    const int depth = ncl_tour_depth(b);
    uint64_t mode;
    int j = atomic_load_explicit(&b->kept_levels, memory_order_relaxed);
    if (NCL_UNLIKELY(ncl_debug_retain_delay) && j)
        ncl_lat_spin_cycles(ncl_debug_retain_delay); /* widen read-kept -> climb */
    if (!j) {
        mode = climb(b, i, 1, depth, st);
        ncl_fence_acq(); /* acquired by the last level's entry check (loads) */
        return mode;
    }
    NCL_STAT(st->ret_hits++);
    NCL_STAT(st->ret_levels_skipped += (uint64_t)j);
    const int l = j + 1, pos = lvl_pos(b, i, l);
    const uint64_t side = (uint64_t)(pos & 1);
    ncl_line_t *fme = lvl_flag_me(b, i, l), *fot = lvl_flag_other(b, i, l), *turn = T_TURN(b, pos >> 1);
    const int top_mode = ncl_hot_k && l == depth && !(ncl_debug_hot & 8);
    const int rx_top = b->alg == NCL_ALG_REACTIVE && l == depth; /* reactive's mode, last */
    peterson_announce(fme, turn, side);
    int ok, waited = 1;
    mode = 0;
    if (ncl_retain_check & NCL_RETAIN_CHECK_ACQUIRE) {
        /* Level l's entry check plus the kept levels' opposing flags, one batch;
         * at C's top with g2 also hot_mode, last, ordered after flag and turn. */
        ncl_line_t *ls[36];
        uint64_t v[36];
        ls[0] = fot;
        ls[1] = turn;
        ncl_tour_kept_lines(b, i, j, ls + 2);
        int n = j + 2;
        if (top_mode)
            ls[n++] = b->hot_mode;
        if (rx_top)
            ls[n++] = b->mode;
        if (n > j + 2)
            ncl_uc_load_many_ordered(ls, n, v);
        else
            ncl_uc_load_many(ls, n, v);
        int w = 0;
        for (int k = 1; k <= j && !w; k++)
            if (v[k + 1])
                w = k;
        if (w) {
            /* A waiter on kept level w: withdraw from l, drop j..w, climb again
             * from w (Peterson's turn lets the waiter go first). */
            NCL_STAT(st->ret_acq_drops++);
            keep_lower(b, w, st);
            ncl_uc_store(fme, 0);
            ncl_fence_ss();
            drop_levels(b, i, j, w);
            ncl_fence();
            set_kept(b, 0);
            mode = climb(b, i, w, depth, st);
            ncl_fence_acq(); /* acquired by the last level's entry check (loads) */
            return mode;
        }
        ok = !(v[0] && v[1] == side);
        if (ok && top_mode)
            mode = v[j + 2];
        if (ok && rx_top)
            b->rx_seen = v[n - 1];
    } else {
        ok = !top_mode && !rx_top && peterson_may_enter(fot, turn, side);
        waited = ok || !(top_mode || rx_top); /* else the check happens in level_wait */
    }
    if (ok && ncl_hot_k && l == depth && (ncl_debug_hot & 8)) {
        ok = 0; /* DEBUG: take level_wait's stale hot_mode read */
        waited = 0;
    }
    set_kept(b, 0); /* held now: the whole path */
    if (!ok)
        mode = level_wait(b, i, l, depth, waited, st);
    if (l < depth)
        mode = climb(b, i, l + 1, depth, st);
    ncl_fence_acq(); /* acquired by an entry check (loads) */
    return mode;
}

static void tournament_unlock_retain(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    const int depth = ncl_tour_depth(b);
    ncl_fence(); /* critical-section effects (incl. data writeback) first */
    if (depth == 0)
        return;
    ncl_uc_store(lvl_flag_me(b, i, depth), 0); /* the root: the lock is free */
    int keep = keep_tick(b, depth, st);
    if (b->hot_keep0) { /* g2: this release claimed a hot slot; C is not used again */
        b->hot_keep0 = 0;
        keep = 0;
    }
    if (!keep && depth > 1)
        NCL_STAT(st->ret_policy_skips++); /* learned: nothing to keep, no release check */
    if (keep && ncl_retain_max &&
        atomic_load_explicit(&ncl_retained_locks, memory_order_relaxed) >= ncl_retain_max) {
        NCL_STAT(st->ret_cap_skips++);
        keep = 0;
    }
    if (keep && (ncl_retain_check & NCL_RETAIN_CHECK_RELEASE)) {
        ncl_line_t *ls[32];
        uint64_t v[32];
        ncl_tour_kept_lines(b, i, keep, ls);
        ncl_uc_load_many(ls, keep, v);
        for (int k = 1; k <= keep; k++)
            if (v[k - 1]) {
                NCL_STAT(st->ret_rel_drops++);
                keep_lower(b, k, st);
                if (NCL_UNLIKELY(ncl_debug_retain & 2)) {
                    /* UNSAFE: drop only the waiter's level, keep the ones above. */
                    ncl_fence_ss();
                    drop_levels(b, i, depth - 1, keep + 1);
                    ncl_fence_ss();
                    ncl_uc_store(lvl_flag_me(b, i, k), 0);
                    set_kept(b, keep);
                    atomic_store_explicit(&b->kept_since, mono_ns(), memory_order_relaxed);
                    return;
                }
                keep = k - 1;
                break;
            }
    }
    if (keep < depth - 1) {
        ncl_fence_ss();
        drop_levels(b, i, depth - 1, keep + 1);
    }
    if (keep)
        atomic_store_explicit(&b->kept_since, mono_ns(), memory_order_relaxed);
    set_kept(b, keep);
}

/* ---- splitter + top lock (shared by (d) and (e)) -------------------------
 * Design §4d. race: 0 = none, else participant+1. door: OPEN = 0 (the
 * zeroed initial state), CLOSED = 1. */

#define SP_RACE(b) (&(b)->split[0])
#define SP_DOOR(b) (&(b)->split[1])
#define SP_PRESENT(b, i) (&(b)->present[(i)])
#define TOP_FLAG(b, s) (&(b)->top[(s)])
#define TOP_TURN(b) (&(b)->top[2])
enum { DOOR_OPEN = 0, DOOR_CLOSED = 1 };

int ncl_splitter_enter(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    const uint64_t me = (uint64_t)i + 1;
    ncl_uc_store(SP_PRESENT(b, i), 1); /* visible before touching the splitter */
    ncl_fence_ss();
    ncl_uc_store(SP_RACE(b), me);
    ncl_fence(); /* (1) */
    if (ncl_uc_load(SP_DOOR(b)) == DOOR_CLOSED) {
        NCL_STAT(st->split_fail_closed++); /* "right" */
        return 0;
    }
    ncl_uc_store(SP_DOOR(b), DOOR_CLOSED);
    ncl_fence(); /* (2) */
    if (ncl_uc_load(SP_RACE(b)) != me) {
        NCL_STAT(st->split_fail_lost++); /* "down" */
        return 0;
    }
    return 1; /* "stop" */
}

void ncl_splitter_open(struct ncl_base *b) { ncl_uc_store(SP_DOOR(b), DOOR_OPEN); }

void ncl_splitter_open_unless_others(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    /* Start at the slot last seen set: under contention one load decides. */
    const int np = b->npresent;
    int start = b->reset_hint >= 0 && b->reset_hint != i ? b->reset_hint : (i + 1) % np;
    if (ncl_fast_release == NCL_FASTREL_ALWAYS) {
        ncl_splitter_open(b);
        NCL_STAT(st->split_resets++);
        return;
    }
    if (ncl_fast_release == NCL_FASTREL_HINT) {
        /* Probe only the remembered slot; a miss reopens even if some other
         * node is present. UNSAFE: that node may be a slow releaser in the
         * middle of its reset check (see base.h). Measurement only. */
        if (start != i) {
            NCL_STAT(st->split_scan_loads++);
            if (ncl_uc_load(SP_PRESENT(b, start))) {
                NCL_STAT(st->split_fast_keep_closed++);
                return;
            }
        }
        ncl_fence();
        ncl_uc_store(SP_DOOR(b), DOOR_OPEN);
        return;
    }
    int j = ncl_uc_scan_first(SP_PRESENT(b, 0), np, start, np, i, &st->split_scan_loads);
    if (j >= 0) {
        b->reset_hint = j;
        NCL_STAT(st->split_fast_keep_closed++);
        return; /* leave CLOSED: someone is on the slow path */
    }
    ncl_fence_acq(); /* scan before the store (load->store order) */
    ncl_uc_store(SP_DOOR(b), DOOR_OPEN);
}

void ncl_present_clear(struct ncl_base *b, int i) { ncl_uc_store(SP_PRESENT(b, i), 0); }

void ncl_splitter_server_reset(struct ncl_base *b, struct ncl_base_stats *st)
{
    const int m = b->npresent - 1; /* the server's marker slot */
    ncl_uc_store(SP_PRESENT(b, m), 1);
    ncl_fence(); /* marker visible before the door read and scan (Dekker with the
                    fast winner: its present[] set, fence, scan incl. slot m) */
    ncl_splitter_reset_if_quiet(b, m, st);
    ncl_fence_ss(); /* any door = OPEN store before the marker clears */
    ncl_present_clear(b, m);
}

void ncl_splitter_reset_if_quiet(struct ncl_base *b, int skip, struct ncl_base_stats *st)
{
    /* Pre-check (optimization only): under contention some other node is
     * almost always present, typically the one seen last time. One load, no
     * fence, instead of door load + fence + scan. Skipping is always safe: it
     * only leaves the fast path closed longer. */
    const int np = b->npresent;
    int hint = b->reset_hint;
    if (hint < 0 || hint == skip)
        hint = skip >= 0 ? (skip + 1) % np : 0;
    if (hint != skip && ncl_uc_load(SP_PRESENT(b, hint))) {
        NCL_STAT(st->split_precheck_skips++);
        NCL_STAT(st->split_reset_skips++);
        return;
    }

    if (ncl_uc_load(SP_DOOR(b)) != DOOR_CLOSED)
        return;
    /* door read before present[] reads: a node that read door == OPEN and is
     * about to close it set present[] before its fence (1), so we see it. */
    ncl_fence();
    if (NCL_UNLIKELY(ncl_debug_reset_delay))
        ncl_lat_spin_cycles(ncl_debug_reset_delay);
    /* Start after `skip` so the scan spreads over nodes; early exit on the
     * first set flag. Order doesn't affect safety: a reset requires all 0. */
    int start = skip >= 0 ? (skip + 1) % np : 0;
    int j = ncl_uc_scan_first(SP_PRESENT(b, 0), np, start, np, skip, &st->split_scan_loads);
    if (j >= 0) {
        b->reset_hint = j;
        NCL_STAT(st->split_reset_skips++);
        return;
    }
    if (NCL_UNLIKELY(ncl_debug_reset_delay))
        ncl_lat_spin_cycles(ncl_debug_reset_delay);
    ncl_fence_acq(); /* scan before the store (load->store order) */
    ncl_uc_store(SP_DOOR(b), DOOR_OPEN);
    NCL_STAT(st->split_resets++);
}

void ncl_top_announce(struct ncl_base *b, int side)
{
    peterson_announce(TOP_FLAG(b, side), TOP_TURN(b), (uint64_t)side);
}

int ncl_top_may_enter(struct ncl_base *b, int side)
{
    return peterson_may_enter(TOP_FLAG(b, 1 - side), TOP_TURN(b), (uint64_t)side);
}

void ncl_top_lock(struct ncl_base *b, int side)
{
    peterson_lock(TOP_FLAG(b, side), TOP_FLAG(b, 1 - side), TOP_TURN(b), (uint64_t)side);
    ncl_fence_acq(); /* acquired by the entry check (loads) */
}

void ncl_top_unlock(struct ncl_base *b, int side) { ncl_uc_store(TOP_FLAG(b, side), 0); }

int ncl_top_other_flag(struct ncl_base *b, int side) { return ncl_uc_load(TOP_FLAG(b, 1 - side)) != 0; }

/* ---- (d) Hybrid: splitter + tournament + top Peterson (design §4d) ------- */

static int hybrid_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    if (ncl_splitter_enter(b, i, st)) {
        ncl_top_lock(b, NCL_SIDE_FAST);
        return NCL_PATH_HYBRID_FAST;
    }
    tournament_lock(b, i, st);
    ncl_top_lock(b, NCL_SIDE_SLOW);
    return NCL_PATH_HYBRID_SLOW;
}

/* Order follows design §4d exactly (Open: confirm against Aspnes §18.5.2 and
 * model-check). */
static void hybrid_unlock(struct ncl_base *b, int i, int path, struct ncl_base_stats *st)
{
    ncl_fence();
    if (path == NCL_PATH_HYBRID_FAST) {
        ncl_top_unlock(b, NCL_SIDE_FAST);
        ncl_fence();
        ncl_splitter_open_unless_others(b, i, st); /* safety + fairness rule */
    } else {
        ncl_top_unlock(b, NCL_SIDE_SLOW);
        ncl_fence();
        ncl_splitter_reset_if_quiet(b, i, st); /* door CLOSED && all other present == 0 */
        ncl_fence_ss();
        tournament_unlock_nofence(b, i);
    }
    ncl_fence_ss();
    ncl_present_clear(b, i);
}


/* ---- AK: Anderson-Kim fast path + tournament + top Peterson ------------- */

/* Anderson & Kim, "A new fast-path mechanism for mutual exclusion", Distrib.
 * Comput. 14 (2001), Figure 4 (bounded), statement numbers in comments.
 * ENTRY N/EXIT N = our tournament, ENTRY 2/EXIT 2 = the top Peterson lock
 * (FAST = side 0, SLOW = side 1). Statements 13-18 and 29-37 run "within the
 * critical section": here, at release, before the top lock is released.
 *
 * Ytype (free, indx) is ONE word: bit 0 = 1 if NOT free, indx << 1, so the
 * zeroed initial state is (true, 0). X holds p+1 (0 = none). indx and
 * Obstacle[] range over participants 0..P-1 (indx counts mod P).
 *
 * Fences: every store whose order against a later load matters is a Dekker
 * pair here: X (1) vs Y (2); Y (3) + Obstacle (4) vs X/Infast (5-6);
 * Name_Taken (7) vs Reset (8), against the reopener's Reset (14/33) vs
 * Obstacle/Name_Taken (15/34-35). */
#define AK_X(b) (&(b)->ak[0])
#define AK_Y(b) (&(b)->ak[1])
#define AK_RESET(b) (&(b)->ak[2])
#define AK_INFAST(b) (&(b)->ak[3])
#define AK_NT(b, k) (&(b)->ak[4 + (k)])
#define AK_OBS(b, k) (&(b)->ak[4 + (b)->P + (k)])
static uint64_t ak_word(int free, uint64_t indx) { return (indx << 1) | (free ? 0u : 1u); }
#define AK_FREE(w) (((w) & 1) == 0)
#define AK_INDX(w) ((int)((w) >> 1))

static void ak_check(struct ncl_base *b, uint64_t w)
{
    if (AK_INDX(w) >= b->P) {
        fprintf(stderr, "ncl: ak: corrupt Y/Reset word %#llx\n", (unsigned long long)w);
        abort();
    }
}

/* Statements 1-10: returns 1 with Infast set and *k = y.indx if this process
 * may take the fast path (caller then runs ENTRY 2(0)); 0 if deflected, with
 * *slow2 = 1 for SLOW 2 (it closed Y and its Obstacle[p] is set). */
static int ak_try_fast(struct ncl_base *b, int i, struct ncl_base_stats *st, int *k, int *slow2)
{
    const uint64_t me = (uint64_t)i + 1;
    ncl_uc_store(AK_X(b), me);                     /* 1: X := p */
    ncl_fence();
    uint64_t y = ncl_uc_load(AK_Y(b));             /* 2: y := Y */
    ak_check(b, y);
    if (!AK_FREE(y)) {
        NCL_STAT(st->split_fail_closed++);
        *slow2 = 0;                                /* SLOW 1 */
        return 0;
    }
    ncl_uc_store(AK_Y(b), ak_word(0, 0));          /* 3: Y := (false, 0) */
    ncl_fence_ss();
    ncl_uc_store(AK_OBS(b, i), 1);                 /* 4: Obstacle[p] := true */
    ncl_fence();
    *slow2 = 1;
    if (ncl_uc_load(AK_X(b)) != me ||              /* 5: X != p */
        ncl_uc_load(AK_INFAST(b))) {               /* 6: Infast */
        NCL_STAT(st->split_fail_lost++);
        return 0;
    }
    *k = AK_INDX(y);
    ncl_uc_store(AK_NT(b, *k), 1);                 /* 7: Name_Taken[y.indx] := true */
    ncl_fence();
    if (ncl_uc_load(AK_RESET(b)) != y) {           /* 8: Reset != y */
        ncl_uc_store(AK_NT(b, *k), 0);             /* 9 */
        NCL_STAT(st->split_fail_lost++);
        return 0;
    }
    ncl_uc_store(AK_INFAST(b), 1);                 /* 10: Infast := true */
    ncl_fence_ss();
    return 1;
}

static int ak_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    int k = 0, slow2;
    if (ak_try_fast(b, i, st, &k, &slow2)) {
        ncl_top_lock(b, NCL_SIDE_FAST);            /* 11: ENTRY 2(0) */
        b->ak_k = k;                               /* holder-only from here */
        return NCL_PATH_HYBRID_FAST;
    }
    tournament_lock(b, i, st);                     /* 21/26: ENTRY N(p) */
    ncl_top_lock(b, NCL_SIDE_SLOW);                /* 22/27: ENTRY 2(1) */
    b->ak_slow2 = slow2;
    return NCL_PATH_HYBRID_SLOW;
}

/* Reopen check shared by statements 15-17 and 34-37: Reset := (false, k) was
 * just stored; reopen with indx k+1 unless index k is still in use. */
static void ak_reopen_if_clear(struct ncl_base *b, int k, int check_nt, struct ncl_base_stats *st)
{
    ncl_fence();
    uint64_t nt = 0, ob;
    if (check_nt && ncl_meta_batching_for(AK_NT(b, k))) {
        ncl_line_t *ls[2] = {AK_NT(b, k), AK_OBS(b, k)};
        uint64_t v[2];
        ncl_uc_load_many(ls, 2, v);
        nt = v[0];
        ob = v[1];
    } else {
        if (check_nt)
            nt = ncl_uc_load(AK_NT(b, k));
        ob = nt ? 0 : ncl_uc_load(AK_OBS(b, k));
    }
    NCL_STAT(st->split_scan_loads += (uint64_t)(check_nt + 1));
    if (nt || ob) {
        NCL_STAT(st->split_reset_skips++);
        return;
    }
    uint64_t w = ak_word(1, (uint64_t)((k + 1) % b->P));
    ncl_uc_store(AK_RESET(b), w);                  /* 16/36 */
    ncl_fence_ss();
    ncl_uc_store(AK_Y(b), w);                      /* 17/37: fast path open */
    NCL_STAT(st->split_resets++);
}

/* Statements 13-20 (fast-path release), caller has fenced. */
static void ak_fast_exit(struct ncl_base *b, int i, int k, struct ncl_base_stats *st)
{
    ncl_uc_store(AK_OBS(b, i), 0);                 /* 13: Obstacle[p] := false */
    ncl_fence_ss();
    ncl_uc_store(AK_RESET(b), ak_word(0, (uint64_t)k)); /* 14 */
    if (ncl_fast_release != NCL_FASTREL_ALWAYS && ncl_top_other_flag(b, NCL_SIDE_FAST)) {
        /* Fairness variant: a slow-path process (or, for AKSRV, the server
         * with queued requests) waits at the top lock; leave the fast path
         * closed (always safe). The slow side's reset reopens it. */
        NCL_STAT(st->split_fast_keep_closed++);
    } else {
        ak_reopen_if_clear(b, k, 0, st);           /* 15-17: if !Obstacle[y.indx] */
    }
    ncl_fence_ss();
    ncl_uc_store(AK_NT(b, k), 0);                  /* 18: Name_Taken[y.indx] := false */
    ncl_fence_ss();
    ncl_top_unlock(b, NCL_SIDE_FAST);              /* 19: EXIT 2(0) */
    ncl_fence_ss();
    ncl_uc_store(AK_INFAST(b), 0);                 /* 20: Infast := false */
}

/* Statements 29-37 by a holder of the top lock's SLOW side; xval is its X
 * value (p+1, or P+1 for an AKSRV server); own_obs = this holder's Obstacle
 * slot to clear at 32 (-1: none, cleared by the grantee itself). */
static void ak_slow_reset(struct ncl_base *b, uint64_t xval, int own_obs, struct ncl_base_stats *st)
{
    ncl_uc_store(AK_Y(b), ak_word(0, 0));          /* 29: Y := (false, 0) */
    ncl_fence_ss();
    ncl_uc_store(AK_X(b), xval);                   /* 30: X := p */
    uint64_t r = ncl_uc_load(AK_RESET(b));         /* 31: y := Reset (only written in CS) */
    ak_check(b, r);
    if (own_obs >= 0)
        ncl_uc_store(AK_OBS(b, own_obs), 0);       /* 32: Obstacle[p] := false */
    ncl_fence_ss();
    ncl_uc_store(AK_RESET(b), ak_word(0, (uint64_t)AK_INDX(r))); /* 33 */
    ak_reopen_if_clear(b, AK_INDX(r), 1, st);      /* 34-37 */
}

static void ak_unlock(struct ncl_base *b, int i, int path, struct ncl_base_stats *st)
{
    ncl_fence(); /* critical-section effects (incl. data writeback) first */
    if (path == NCL_PATH_HYBRID_FAST) {
        ak_fast_exit(b, i, b->ak_k, st);
        return;
    }
    /* As published only SLOW 2 resets; the fairness variant has every
     * slow-path holder reset, since a fast winner may have left it closed.
     * The reset's safety argument (Name_Taken/Reset and Obstacle/Reset Dekker
     * pairs, Infast, statements 29-30) does not depend on the holder having
     * closed Y itself; a SLOW 1 holder's Obstacle is already false. */
    if (b->ak_slow2 || ncl_fast_release != NCL_FASTREL_ALWAYS)
        ak_slow_reset(b, (uint64_t)i + 1, i, st);
    ncl_fence_ss();
    ncl_top_unlock(b, NCL_SIDE_SLOW);              /* 24/38: EXIT 2(1) */
    ncl_fence_ss();
    tournament_unlock_nofence(b, i);               /* 25/39: EXIT N(p) */
}

/* ---- AKSRV: AK fast path, lock-server slow path ------------------------- */

int ncl_aksrv_try_fast(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    int k = 0, slow2;
    if (ak_try_fast(b, i, st, &k, &slow2)) {
        ncl_top_lock(b, NCL_SIDE_FAST);            /* 11: ENTRY 2(0) */
        b->ak_k = k;
        return 1;
    }
    b->ak_slow2 = slow2; /* node-local; read by this node's release only */
    return 0;
}

void ncl_aksrv_fast_release(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    ncl_fence();
    ak_fast_exit(b, i, b->ak_k, st);
}

void ncl_aksrv_slow_release(struct ncl_base *b, int i)
{
    if (b->ak_slow2)
        ncl_uc_store(AK_OBS(b, i), 0);             /* 32, by the grantee in its CS */
}

void ncl_aksrv_server_reset(struct ncl_base *b, struct ncl_base_stats *st)
{
    ak_slow_reset(b, (uint64_t)b->P + 1, -1, st);
}

/* ---- REACTIVE: Lamport <-> tournament per lock (design §4f) ---------------
 * mode: 0 = Lamport active, 1 = tournament active. While the tournament is
 * active, Lamport's y holds RX_INVALID, so the Lamport lock cannot be
 * acquired (lamport_lock returns -1 on seeing it). Hence
 *   (I) the Lamport lock is acquirable only while mode == 0:
 *       0 -> 1 is done by a Lamport holder, which stores mode = 1 while still
 *       holding it and releases it with y = RX_INVALID; 1 -> 0 by a tournament
 *       holder, which first takes over the INVALID Lamport lock (y = itself)
 *       and releases it normally later.
 * Safety: a node is inside either holding Lamport (so mode == 0 then, by I) or
 * holding the tournament having read mode == 1 after acquiring it. A switch
 * needs the current mode's lock and keeps the new one until the switcher's
 * release. If P (Lamport) and Q (tournament) were inside at once, the switch
 * between P's acquisition and Q's check (mode 0 -> 1), or between Q's check
 * and P's acquisition (1 -> 0), was made by P, resp. Q, which held the other's
 * lock until its release: contradiction. Two Lamport or two tournament holders
 * are excluded by those locks. Fences: each lock ends with one before the
 * mode load; switches fence after storing mode; unlocks start with one.
 * Liveness: a stale node gives up the wrong lock without waiting while
 * holding it. NOT model-checked.
 * mode 2 (ncl_react_bak, "+k"): the flat bakery, a third mode between the two
 * (ladder 0 <-> 2 <-> 1). (I) reads "Lamport is acquirable only while mode ==
 * 0"; a bakery acquisition reads mode in its admitting batch (bak_node_lock);
 * the argument above holds for any pair of modes (design.md §4f). "+l" (time
 * decides bakery <-> tournament) and "+f" (the bakery as the bottom mode) only
 * change when a holder switches, not how. */

/* Tournament acquisition that also reads `mode` in the root's entry check,
 * after the root's flag and turn loads in load order (ncl_fence_ll: free on
 * x86, an acquire fence elsewhere), instead of a separate round trip after
 * the closing fence. On the batched backend (cached-flush) the three loads
 * share one round trip. Why the value is fresh enough: a switcher stores
 * `mode` before releasing the tournament (its release starts with a fence
 * and clears the root flag first). We enter the root either on seeing that
 * release (flag clear: the later load sees the earlier mode store) or on
 * turn, written by a process of the other side that announced after
 * acquiring its lower levels, i.e. after observing the release that followed
 * any earlier mode store (x86 is multi-copy atomic; elsewhere the fences on
 * that path). A holder on our own side released our lower levels after its
 * mode store, and we acquired them before this check. Returns the mode. */
static uint64_t tournament_lock_mode(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    uint64_t mode = 0;
    int got = 0;
    for (int pos = b->leaves + i; pos > 1; pos >>= 1) {
        int k = pos >> 1, s = pos & 1;
        if (k != 1) {
            if (peterson_lock(T_FLAG(b, k, s), T_FLAG(b, k, 1 - s), T_TURN(b, k), (uint64_t)s))
                st->contended++;
            continue;
        }
        peterson_announce(T_FLAG(b, 1, s), T_TURN(b, 1), (uint64_t)s);
        if (NCL_UNLIKELY(ncl_debug_mode_delay))
            ncl_lat_spin_cycles(ncl_debug_mode_delay); /* widen the window before the check */
        struct ncl_backoff bo;
        ncl_backoff_init(&bo);
        int waited = 0;
        for (;;) {
            ncl_line_t *ls[3] = {T_FLAG(b, 1, 1 - s), T_TURN(b, 1), b->mode};
            uint64_t v[3];
            if (NCL_UNLIKELY(ncl_debug_react & 32)) {
                /* UNSAFE: mode loaded first, so it can predate the release
                 * the flag/turn loads observe; ncl_debug_mode_delay widens
                 * the gap (in the real order the loads are adjacent). */
                v[2] = ncl_uc_load(b->mode);
                if (ncl_debug_mode_delay)
                    ncl_lat_spin_cycles(ncl_debug_mode_delay);
                ncl_uc_load_many_ordered(ls, 2, v);
            } else {
                ncl_uc_load_many_ordered(ls, 3, v);
            }
            if (!(v[0] && v[1] == (uint64_t)s)) {
                mode = v[2];
                got = 1;
                break;
            }
            waited = 1;
            ncl_backoff(&bo);
        }
        if (waited)
            st->contended++;
    }
    ncl_fence_acq(); /* lock acquired (by a load) before critical-section accesses */
    if (!got) /* one participant: no levels */
        mode = ncl_uc_load(b->mode);
    return mode;
}

/* Default 12:4:64+t128:75+b16+k16+l110+f8 (docs/cxl_results.md, 2026-12-02 02:03 and,
 * for the bakery mode, 2026-12-03 02:17). */
unsigned ncl_react_up = 12, ncl_react_down = 4, ncl_react_dwell = 64;
int ncl_react_layout = 1; /* [x][y][mode]: measured faster (docs/cxl_results.md) */
int ncl_react_off = 0;

int ncl_react_backoff = 16;
unsigned ncl_react_lat_win = 128, ncl_react_lat_pct = 75;
/* Default +k32+f16 (pooled multi-host device, 2026-12-10 poolreact / kvpoolreact: no cell below
 * 0.90 of the best fixed lock, against 0.29 for +k16+f8, the single-host expander's tuning). */
int ncl_react_bak = 32;
unsigned ncl_react_bak_lat = 110;
unsigned ncl_react_reprobe = 0;
unsigned ncl_react_probe_pct = 0;
/* +e: the re-probe's judging window (acquisitions) and the gap's cap (windows). */
#define RX_PROBE_WIN 16u
#define RX_GAP_MAX 1024u
/* The re-probe gap for the lock's exponent e (word 1 of its `mode` line). */
static unsigned rx_gap(uint64_t e)
{
    uint64_t g = (uint64_t)ncl_react_reprobe << (e > 10 ? 10 : e);
    return g > RX_GAP_MAX ? RX_GAP_MAX : (unsigned)g;
}
int ncl_react_bak_floor = 16;
static uint64_t rx_lg(uint64_t ns)
{
    if (ns < 2)
        return 1; /* nonzero: 0 means "not measured" */
    int e = 63 - __builtin_clzll(ns);
    uint64_t frac = e >= 8 ? (ns >> (e - 8)) & 255 : (ns << (8 - e)) & 255; /* linear in [1, 2) */
    return (uint64_t)e * 256 + frac;
}

int ncl_react_parse(const char *s)
{
    if (!strcmp(s, "off")) {
        ncl_react_off = 1;
        return 0;
    }
    unsigned u, d, w = 64, ta = 0, tp = 0;
    int bo = 0, bk = 0, bf = 0;
    unsigned bl = 0, re = 0, rm = 0;
    const char *plus = strchr(s, '+');
    for (const char *p = plus; p; p = strchr(p + 1, '+')) {
        const char *q = strchr(p + 1, '+');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (p[1] == 'b' && !bo) {
            char *end;
            bo = 16;
            if (len > 2) {
                unsigned long kb = strtoul(p + 2, &end, 10);
                if ((size_t)(end - p) != len || kb < 1 || kb > 1024)
                    return -1;
                bo = (int)kb;
            }
        } else if (p[1] == 'k' && !bk) {
            char *end;
            bk = 16;
            if (len > 2) {
                unsigned long kn = strtoul(p + 2, &end, 10);
                if ((size_t)(end - p) != len || kn < 2 || kn > NCL_MAX_PARTICIPANTS)
                    return -1;
                bk = (int)kn;
            }
        } else if (p[1] == 'l' && !bl) {
            char *end;
            bl = 110;
            if (len > 2) {
                unsigned long kl = strtoul(p + 2, &end, 10);
                if ((size_t)(end - p) != len || kl < 101 || kl > 1000)
                    return -1;
                bl = (unsigned)kl;
            }
        } else if (p[1] == 'e' && !re) {
            /* +e[G][:M] */
            char *end = (char *)p + 2;
            re = 8;
            if (len > 2 && p[2] != ':') {
                unsigned long ke = strtoul(p + 2, &end, 10);
                if (end == p + 2 || ke < 1 || ke > 1024)
                    return -1;
                re = (unsigned)ke;
            }
            if ((size_t)(end - p) < len) {
                if (*end != ':')
                    return -1;
                const char *m0 = end + 1;
                unsigned long km = strtoul(m0, &end, 10);
                if (end == m0 || (size_t)(end - p) != len || km < 50 || km > 1000)
                    return -1;
                rm = (unsigned)km;
            }
        } else if (p[1] == 'f' && !bf) {
            char *end;
            bf = 8;
            if (len > 2) {
                unsigned long kf = strtoul(p + 2, &end, 10);
                if ((size_t)(end - p) != len || kf < 2 || kf > NCL_MAX_PARTICIPANTS)
                    return -1;
                bf = (int)kf;
            }
        } else if (p[1] == 't' && !ta) {
            char tok[32], extra = 0;
            if (len >= sizeof tok)
                return -1;
            memcpy(tok, p, len);
            tok[len] = 0;
            if (sscanf(tok, "+t%u:%u%c", &ta, &tp, &extra) != 2 || ta < 16 || ta > 4096 ||
                tp == 0 || tp > 1000)
                return -1;
        } else {
            return -1;
        }
    }
    char head[32];
    size_t hl = plus ? (size_t)(plus - s) : strlen(s);
    if (hl >= sizeof head)
        return -1;
    memcpy(head, s, hl);
    head[hl] = 0;
    /* +l and +f refine the bakery mode: they need +k, and +f's N at most +k's. */
    if ((bl || bf) && (!bk || bf > bk))
        return -1;
    if (re && !bl) /* +e re-probes for +l */
        return -1;
    int k = sscanf(head, "%u:%u:%u", &u, &d, &w);
    if (k < 2 || u > 16 || d > 64 || w < 64 || w > 1000000)
        return -1;
    ncl_react_up = u;
    ncl_react_down = d;
    ncl_react_dwell = w;
    ncl_react_backoff = bo;
    ncl_react_lat_win = ta;
    ncl_react_lat_pct = tp;
    ncl_react_bak = bk;
    ncl_react_bak_lat = bl;
    ncl_react_reprobe = re;
    ncl_react_probe_pct = rm;
    ncl_react_bak_floor = bf;
    ncl_react_off = 0;
    return 0;
}

const char *ncl_react_describe(char *buf, size_t n)
{
    if (ncl_react_off) {
        snprintf(buf, n, "off");
        return buf;
    }
    char lat[24] = "";
    if (ncl_react_lat_win)
        snprintf(lat, sizeof lat, "+t%u:%u", ncl_react_lat_win, ncl_react_lat_pct);
    char bo[16] = "";
    if (ncl_react_backoff)
        snprintf(bo, sizeof bo, "+b%d", ncl_react_backoff);
    char bk[48] = "";
    if (ncl_react_bak)
        snprintf(bk, sizeof bk, "+k%d", ncl_react_bak);
    if (ncl_react_bak_lat)
        snprintf(bk + strlen(bk), sizeof bk - strlen(bk), "+l%u", ncl_react_bak_lat);
    if (ncl_react_reprobe)
        snprintf(bk + strlen(bk), sizeof bk - strlen(bk), "+e%u", ncl_react_reprobe);
    if (ncl_react_reprobe && ncl_react_probe_pct)
        snprintf(bk + strlen(bk), sizeof bk - strlen(bk), ":%u", ncl_react_probe_pct);
    if (ncl_react_bak_floor)
        snprintf(bk + strlen(bk), sizeof bk - strlen(bk), "+f%d", ncl_react_bak_floor);
    snprintf(buf, n, "%u:%u:%u%s%s%s", ncl_react_up, ncl_react_down, ncl_react_dwell, lat, bo, bk);
    return buf;
}
/* With g1/g2 (ncl_retain), reactive's tournament mode is g1's tournament (with g2:
 * the hot-slot subtree), defined below. */
static void rx_tour_lock(struct ncl_base *b, int i, struct ncl_base_stats *st);
static void rx_tour_unlock(struct ncl_base *b, int i, struct ncl_base_stats *st);
static void rx_tour_abort(struct ncl_base *b, int i);
static int bak_node_lock(ncl_line_t *slots, int w, int i, struct ncl_base_stats *st,
                         ncl_line_t *mode_l, uint64_t *mode_out);

/* Down-switch backoff: a Lamport epoch ended in a switch up, after b->rx_n of this
 * node's acquisitions in it. */
static void rx_lamport_epoch_end(struct ncl_base *b)
{
    if (!ncl_react_backoff)
        return;
    unsigned cur = b->rx_dwell ? b->rx_dwell : ncl_react_dwell;
    if (b->rx_n < (unsigned)ncl_react_backoff * ncl_react_dwell) {
        if (cur < NCL_REACT_DWELL_MAX)
            b->rx_dwell = cur * 2 > NCL_REACT_DWELL_MAX ? NCL_REACT_DWELL_MAX : cur * 2;
    } else {
        b->rx_dwell = 0;
    }
}

static int reactive_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    int m, path;
    uint64_t c0, s0, t0 = 0;
    for (;;) {
        m = b->rx_guess;
        c0 = st->contended;
        s0 = st->react_slow_ns;
        if (m == 0) {
            /* g1: give back kept levels first. A node waiting in Lamport holds its
             * submutex, so its sweeper cannot drop them, while a Lamport holder
             * switching up (or a stale climber) may wait on them: deadlock. */
            if (ncl_retain && atomic_load_explicit(&b->kept_levels, memory_order_relaxed))
                ncl_tour_drop(b, i, 1, 0, st);
            path = lamport_lock(b, i, st);
            if (path >= 0)
                break; /* acquirable => mode == 0 (I): no mode load */
            b->rx_guess = 1;
            if (b->bak && ncl_uc_load(b->mode) == 2)
                b->rx_guess = 2; /* a guess only: each mode checks itself */
        } else if (m == 2) {
            /* Bakery mode. g1: kept levels first, as before Lamport: a node waiting
             * here holds its submutex, and a bakery holder switching up may wait on
             * them. */
            if (ncl_retain && atomic_load_explicit(&b->kept_levels, memory_order_relaxed))
                ncl_tour_drop(b, i, 1, 0, st);
            if (ncl_react_lat_win || ncl_react_bak_lat)
                t0 = rx_now();
            uint64_t mv = 0;
            int waited = bak_node_lock(b->bak, b->P, i, st, b->mode, &mv);
            ncl_fence_acq(); /* admitted by the loads above */
            path = waited ? NCL_PATH_BAKERY_WAIT : NCL_PATH_BAKERY_FAST;
            if (mv == 2 || (ncl_debug_react & 128))
                break; /* mode read in the admitting batch */
            ncl_fence();
            ncl_uc_store(&b->bak[i], 0);
            b->rx_guess = mv == 1 ? 1 : 0;
        } else {
            path = NCL_PATH_TOURNAMENT;
            if (ncl_react_lat_win || ncl_react_bak_lat)
                t0 = rx_now();
            if (ncl_retain) {
                rx_tour_lock(b, i, st);
                if (b->rx_seen == 1 || (ncl_debug_react & 2))
                    break; /* mode read in the last level's entry check */
                rx_tour_abort(b, i);
                b->rx_guess = b->rx_seen == 2 && b->bak ? 2 : 0;
            } else {
                uint64_t mv = tournament_lock_mode(b, i, st);
                if (mv == 1 || (ncl_debug_react & 2))
                    break; /* mode read in the root's entry check */
                ncl_fence();
                tournament_unlock_nofence(b, i);
                b->rx_guess = mv == 2 && b->bak ? 2 : 0;
            }
        }
        NCL_STAT(st->react_stale++);
    }
    b->rx_held = 1 << m;
    b->rx_inval = 0;
    NCL_STAT(st->react_mode_acqs[m]++);
    /* The mode above Lamport: the bakery when it is a mode of this lock. */
    const int up1 = b->bak ? 2 : 1;
    /* +f: the bakery is this lock's bottom mode (Lamport only until the first switch). */
    const int floor2 = b->bak && b->P <= ncl_react_bak_floor;
    uint64_t dt = 0;
    if (m != 0 && t0) {
        /* This lock's acquisition time in mode m: the latency trigger's reference
         * (m == up1) and ncl_react_bak_lat's. */
        dt = rx_ns_since(t0);
        b->rx_ens[m] = b->rx_ens[m] ? b->rx_ens[m] - b->rx_ens[m] / 16 + dt / 16 : dt;
        /* The node-wide EWMAs (fallback references for locks without their own) are
         * written by all of the node's threads, so their line moves between cores:
         * update them on every 16th acquisition of a lock only. */
        const int nodeupd = (b->rx_n & 15) == 0;
        if (nodeupd) {
            uint64_t nt = atomic_load_explicit(&b->rxn->ens[m], memory_order_relaxed);
            atomic_store_explicit(&b->rxn->ens[m], nt ? nt - nt / 16 + dt / 16 : dt, memory_order_relaxed);
        }
        if (ncl_react_bak_lat && b->bak) {
            uint64_t lg = rx_lg(dt), *e = &b->rx_lens[m];
            *e = *e ? *e - *e / 16 + lg / 16 : lg;
            if (nodeupd) {
                uint64_t nl = atomic_load_explicit(&b->rxn->lens[m], memory_order_relaxed);
                atomic_store_explicit(&b->rxn->lens[m], nl ? nl - nl / 16 + lg / 16 : lg, memory_order_relaxed);
            }
        }
        if (m == up1) {
            st->react_tour_ns += dt;
            st->react_tour_acqs++;
        }
        if (m == 2) {
            st->react_bak_ns += dt;
            st->react_bak_acqs++;
        } else {
            st->react_t_ns += dt;
            st->react_t_acqs++;
        }
    }
    if (m != b->rx_lastm) {
        /* Another node switched since our last acquisition: our history and
         * dwell count describe the other mode. */
        if (b->rx_lastm == 0)
            rx_lamport_epoch_end(b);
        b->rx_hist = 0;
        b->rx_tn = 0;
        b->rx_tsum = 0;
        b->rx_ln = 0;
        b->rx_lsum = 0;
        b->rx_lkeep = 0;
        b->rx_lgap = 0; /* re-read the lock's gap when next due */
        if (b->rx_lprobe) {
            /* Another node switched back before our probe's window ended: the probed
             * mode lost. We hold the lock: double its gap. */
            uint64_t e = ncl_uc_load_w(b->mode, 1);
            if (rx_gap(e) < RX_GAP_MAX)
                ncl_uc_store_w(b->mode, 1, e + 1);
            b->rx_lprobe = 0;
            NCL_STAT(st->react_l_lost++);
        }
        b->rx_n = 0;
        b->rx_lastm = m;
    }
    b->rx_hist = (b->rx_hist << 1) | (st->contended != c0);
    int lat_up = 0;
    if (ncl_react_lat_win && m == 0) {
        b->rx_tsum += st->react_slow_ns - s0;
        st->react_lam_acqs++;
        /* Checked at every acquisition, not only at the window's end: the sum only grows
         * within a window, so this takes the same decisions, earlier. Measured
         * (2026-12-02 01:28): deciding at the end costs A of this node's acquisitions per
         * Lamport epoch, ~0.1 s at 32x2 L=64 for A = 128. */
        uint64_t ref = b->rx_ens[up1] ? b->rx_ens[up1]
                                      : atomic_load_explicit(&b->rxn->ens[up1], memory_order_relaxed);
        lat_up = ref && b->rx_tsum * 100 >= (uint64_t)ncl_react_lat_pct * ref * ncl_react_lat_win;
        if (++b->rx_tn >= ncl_react_lat_win || lat_up) {
            b->rx_tn = 0;
            b->rx_tsum = 0;
        }
    }
    /* +l: bakery <-> tournament on time. -1: no reference for the other mode yet. */
    int lat_sw = -1;
    if (ncl_react_bak_lat && b->bak && m != 0 && t0) {
        const int o = 3 - m;
        uint64_t ref = b->rx_lens[o] ? b->rx_lens[o]
                                     : atomic_load_explicit(&b->rxn->lens[o], memory_order_relaxed);
        lat_sw = ref ? 0 : -1;
        b->rx_lsum += rx_lg(dt);
        /* A re-probe is judged on a short first window: a lost probe holds the whole lock
         * in the slower mode until the prober decides (robust 2026-12-05: with a full
         * window, 8-12% of a tournament-best lock's acquisitions ran in the bakery). */
        const unsigned win = b->rx_lprobe == 1 && RX_PROBE_WIN < ncl_react_dwell ? RX_PROBE_WIN
                                                                                : ncl_react_dwell;
        if (++b->rx_ln >= win) {
            /* geometric mean >= F% of ref: mean log2 >= log2(ref) + log2(F / 100). While a
             * re-probe is judged, +e's M% instead (if given): the probed mode must beat the
             * old one's time by that margin to stay (KV open loop 2026-12-05 22:25: with F
             * = 110, probes into the bakery that were up to 10% slower stayed, tripling the
             * mode switches and the p99 near saturation). */
            if (ref) {
                const unsigned f = b->rx_lprobe && ncl_react_probe_pct ? ncl_react_probe_pct
                                                                       : ncl_react_bak_lat;
                lat_sw = b->rx_lsum >= (ref + rx_lg(f * 256 / 100) - 256 * 8) * b->rx_ln;
                NCL_STAT(st->react_l_evals++);
                if (ncl_react_reprobe) {
                    if (b->rx_lprobe == 1 && !lat_sw) {
                        /* The probe's short first window kept the probed mode: it wins
                         * only if the next, full window keeps it too (16 acquisitions
                         * are noisy: domp1 2026-12-05 20:24, at 200k background most
                         * probes passed it and +l switched back a window later). */
                        b->rx_lprobe = 2;
                    } else if (b->rx_lprobe) {
                        /* The probe is decided. The lock's gap exponent (word 1 of
                         * `mode`; we hold the lock, so we are its only writer) goes up
                         * by one for every node if the probed mode lost, down by one if
                         * it won (not to 0: a lucky window would restart the ramp). */
                        uint64_t e = ncl_uc_load_w(b->mode, 1);
                        uint64_t ne = lat_sw ? (rx_gap(e) < RX_GAP_MAX ? e + 1 : e) : (e ? e - 1 : 0);
                        if (ne != e)
                            ncl_uc_store_w(b->mode, 1, ne);
                        b->rx_lgap = rx_gap(ne);
                        b->rx_lprobe = 0;
                        if (lat_sw)
                            NCL_STAT(st->react_l_lost++);
                    } else if (!lat_sw && ++b->rx_lkeep >= (b->rx_lgap ? b->rx_lgap : ncl_react_reprobe)) {
                        /* Due by our last view of the lock's gap: re-read it (another
                         * node's lost probe may have doubled it). */
                        b->rx_lgap = rx_gap(ncl_uc_load_w(b->mode, 1));
                        if (b->rx_lkeep >= b->rx_lgap) {
                            /* Re-measure the other mode: forget its time, switch to it. */
                            lat_sw = 2;
                            b->rx_lens[o] = 0;
                            b->rx_lprobe = 1;
                        }
                    }
                    if (lat_sw > 0)
                        b->rx_lkeep = 0;
                }
            }
            b->rx_ln = 0;
            b->rx_lsum = 0;
        }
    }
    if (b->rx_n < 1000000)
        b->rx_n++;
    /* Ladder: Lamport (0) <-> [bakery (2) <->] tournament (1). */
    const int dwelt = b->rx_n >= (b->rx_dwell ? b->rx_dwell : ncl_react_dwell);
    const int cold = __builtin_popcountll(b->rx_hist) <= (int)ncl_react_down;
    int to = m;
    if (ncl_react_off)
        ;
    else if (ncl_debug_react & 8)
        to = b->bak ? (m + 1 + (int)(b->rx_dbg++ & 1)) % 3 : 1 - m;
    else if (m == 0 && floor2)
        to = 2; /* +f: leave Lamport at once */
    else if (m == 0 && (lat_up || __builtin_popcountll(b->rx_hist & 0xffff) >= (int)ncl_react_up))
        to = up1;
    else if (lat_sw == 2) {
        to = 3 - m; /* +e: re-probe the other mode */
        NCL_STAT(st->react_l_reprobes++);
    } else if (lat_sw == 1) {
        to = 3 - m; /* +l: the other mode was faster */
        NCL_STAT(to == 2 ? st->react_l_to_bak++ : st->react_l_to_tour++);
    } else if (m == 2 && lat_sw < 0 && __builtin_popcountll(b->rx_hist & 0xffff) >= (int)ncl_react_up) {
        to = 1; /* without +l, or as a probe while the tournament is unmeasured */
        NCL_STAT(st->react_probe_up++);
    }
    else if (m != 0 && dwelt && cold && !(m == 2 && floor2))
        to = m == 1 && b->bak ? 2 : 0; /* tournament -> bakery (or Lamport), bakery -> Lamport */
    if (to != m) {
        struct ncl_base_stats ign = {0};
        if (m == 0 && !floor2)
            rx_lamport_epoch_end(b);
        /* Holding the current mode's lock: take the new mode's lock too, store
         * `mode`, and release both at the global release (reactive_unlock). */
        if (to == 1) {
            if (!(ncl_debug_react & 1)) {
                if (ncl_retain)
                    rx_tour_lock(b, i, &ign); /* our kept levels count as held */
                else
                    tournament_lock(b, i, &ign);
                b->rx_held |= 2;
            }
        } else if (to == 2) {
            if (!(ncl_debug_react & 1)) {
                bak_node_lock(b->bak, b->P, i, &ign, NULL, NULL);
                b->rx_held |= 4;
            }
        } else {
            /* Acquire the INVALID Lamport lock (treating RX_INVALID as free: a
             * late y store may be in flight, see lamport_lock_x). Released
             * normally. */
            lamport_lock_x(b, i, &ign, 1);
            b->rx_held |= 1;
        }
        ncl_uc_store(b->mode, (uint64_t)to);
        ncl_fence();
        /* Leaving Lamport: release it as INVALID, so it stays unacquirable (I). */
        if (m == 0)
            b->rx_inval = !(ncl_debug_react & 4);
        if (m == 0 || to == 1) /* up the ladder */
            NCL_STAT(st->react_up++);
        else
            NCL_STAT(st->react_down++);
        b->rx_guess = to;
        b->rx_lastm = to;
        b->rx_hist = 0;
        b->rx_tn = 0;
        b->rx_tsum = 0;
        b->rx_ln = 0;
        b->rx_lsum = 0;
        b->rx_lkeep = 0;
        b->rx_n = 0;
    }
    return path;
}

static void reactive_unlock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    if (b->rx_held & 4) {
        ncl_fence(); /* critical section (and a mode store) first */
        ncl_uc_store(&b->bak[i], 0);
    }
    if (b->rx_held & 2) {
        if (ncl_retain) {
            rx_tour_unlock(b, i, st); /* starts with a fence; may keep levels / claim a slot */
        } else {
            ncl_fence(); /* critical section (and a mode store) first */
            tournament_unlock_nofence(b, i);
        }
    }
    if (b->rx_held & 1) {
        if (b->rx_inval) {
            /* Switched to the tournament: leave the Lamport lock unacquirable. */
            ncl_fence();
            ncl_uc_store(LAM_Y(b), RX_INVALID);
            ncl_fence_ss();
            ncl_uc_store(LAM_B(b, i), 0);
        } else {
            lamport_unlock(b, i);
        }
    }
    b->rx_held = 0;
    b->rx_inval = 0;
}

void ncl_base_reactive_set_mode(ncl_line_t *lines, int P, int mode)
{
    (void)P;
    /* [mode][x][y] or (ncl_react_layout) [x][y][mode] */
    ncl_uc_store(&lines[ncl_react_layout ? 2 : 0], mode ? 1 : 0);          /* mode */
    ncl_uc_store(&lines[ncl_react_layout ? 1 : 2], mode ? RX_INVALID : 0); /* Lamport's y */
    ncl_fence();
}

/* ---- BAKERY: flat bakery, choosing merged into the ticket (design §4g) ------
 * slot[i] = {choosing (bit 63), ticket (bits 0-62)}, one line each, written
 * only by participant i. acquire: {choosing, 0}; fence; read all; t = 1 +
 * max ticket; {0, t} (publishes the ticket and clears choosing in one store);
 * fence; read all; then wait until no j blocks: j blocks while choosing, or
 * while its ticket is nonzero and (ticket, j) < (t, i). A j once seen not
 * blocking is never re-checked: one read with choosing == 0 and a
 * non-blocking ticket satisfies both of classic bakery's waits for j. If j
 * is later seen choosing again, its doorway started after t was visible, so
 * it draws a larger ticket.
 * Waiting (g6): poll only the predecessor (largest (ticket, j) blocker below
 * us; a choosing blocker if there is none) until its slot changes, then
 * re-read the remaining blockers in one batch. "Changes", not "becomes 0":
 * the predecessor may release and re-enter between two polls. NOT
 * model-checked.
 * Classic wait rule (design §4g g3): a blocker j once seen with choosing == 0
 * (any read after our round-3 fence) is waited on by ticket only; seeing it
 * choosing again drops it (its new doorway started after t was visible, so it
 * draws a larger ticket, and a choosing slot holds ticket 0). The strict rule
 * (the spec's first pseudocode: wait until j's new ticket is published) was
 * removed after measurement: classic was never worse beyond noise
 * (docs/cxl_results.md, "Bakery wait rule"). */

int ncl_debug_bakery = 0;
uint64_t ncl_debug_bakery_delay = 0;
int ncl_bakery_poll_all = 0;

#define BAK_CHOOSING ((uint64_t)1 << 63)
#define BAK_REREAD_POLLS 64 /* full re-read of the blockers at least this often */

/* clr: j was seen with choosing == 0 after our ticket was visible (classic rule). */
static int bak_blocks(uint64_t v, int j, uint64_t t, int i, int clr)
{
    if (v & BAK_CHOOSING)
        return !clr && !(ncl_debug_bakery & 2); /* DEBUG 2: ignore choosing (UNSAFE) */
    return v != 0 && (v < t || (v == t && j < i));
}

/* Read the n lines ls[] into v[] (one batch where the backend batches). With mode_l
 * (REACTIVE's bakery mode), also read `mode` into *mode_out, ordered after them: in
 * the same batch, last (ncl_uc_load_many_ordered: ncl_fence_ll between the loads),
 * or, if `mode` is in the other region (split layout), by a separate load after the
 * batch. ls[] and v[] need room for n + 1 entries. */
static void bak_read(ncl_line_t **ls, int n, uint64_t *v, ncl_line_t *mode_l, uint64_t *mode_out)
{
    if (!mode_l) {
        ncl_uc_load_many(ls, n, v);
        return;
    }
    if (NCL_UNLIKELY(ncl_debug_react & 256)) {
        /* UNSAFE: `mode` before the slots, so it can predate the release that
         * admits us; ncl_debug_mode_delay widens the gap. */
        *mode_out = ncl_uc_load(mode_l);
        if (ncl_debug_mode_delay)
            ncl_lat_spin_cycles(ncl_debug_mode_delay);
        if (n > 0)
            ncl_uc_load_many(ls, n, v);
        return;
    }
    if (n > 0 && ncl_meta_cached(mode_l) == ncl_meta_cached(ls[0])) {
        ls[n] = mode_l;
        ncl_uc_load_many_ordered(ls, n + 1, v);
        *mode_out = v[n];
        return;
    }
    if (n > 0)
        ncl_uc_load_many(ls, n, v);
    ncl_fence_ll();
    *mode_out = ncl_uc_load(mode_l);
}

/* One bakery node: seat i of the w slots at `slots`. Returns 1 if it waited.
 * mode_l (REACTIVE, flat bakery mode): read `mode` in the batch that admits us, after
 * the slot reads (bak_read); the value is in *mode_out. Why fresh enough: a switch
 * into or out of bakery mode is made by a bakery holder (or one that takes the bakery
 * before storing `mode`), which stores `mode` before releasing its slot. Every
 * blocker we clear is cleared by a read of its slot ordered before our `mode` read:
 * seen released (0 or a new value), or seen choosing again / with a larger ticket,
 * i.e. its next doorway started after our ticket was visible, so it waits for us
 * and its `mode` store comes after our release. NOT model-checked. */
static int bak_node_lock(ncl_line_t *slots, int w, int i, struct ncl_base_stats *st,
                         ncl_line_t *mode_l, uint64_t *mode_out)
{
    const int P = w;
    ncl_line_t *ls[NCL_MAX_PARTICIPANTS + 1];
    int idx[NCL_MAX_PARTICIPANTS];
    uint64_t v[NCL_MAX_PARTICIPANTS + 1];
    unsigned char clr[NCL_MAX_PARTICIPANTS]; /* classic rule: seen not choosing */
    int n = 0;
    for (int j = 0; j < P; j++)
        if (j != i) {
            idx[n] = j;
            ls[n++] = &slots[j];
        }

    if (!(ncl_debug_bakery & 1)) /* DEBUG 1: no choosing store (UNSAFE) */
        ncl_uc_store(&slots[i], BAK_CHOOSING);  /* round 1 */
    ncl_fence();                                      /* choosing visible before the reads */
    ncl_uc_load_many(ls, n, v);                       /* round 2 */
    uint64_t t = 0;
    for (int k = 0; k < n; k++) {
        /* DEBUG 8 (UNSAFE): clear j from this read, made before
         * our ticket was visible. */
        clr[k] = (ncl_debug_bakery & 8) && !(v[k] & BAK_CHOOSING);
        uint64_t tk = v[k] & ~BAK_CHOOSING;
        if (tk > t)
            t = tk;
    }
    t++;
    if (t >= BAK_CHOOSING)
        abort(); /* 2^63 tickets: unreachable in practice */
    if (NCL_UNLIKELY(ncl_debug_bakery_delay))
        ncl_lat_spin_cycles(ncl_debug_bakery_delay); /* widen the doorway */
    ncl_uc_store(&slots[i], t);                  /* round 3 */
    ncl_fence();                                      /* ticket visible before the reads */
    bak_read(ls, n, v, mode_l, mode_out);              /* round 4 (+ mode) */

    /* Keep the blockers, with the value last seen. */
    int m = 0, saw_choosing = 0;
    for (int k = 0; k < n; k++) {
        int c = clr[k] || !(v[k] & BAK_CHOOSING);
        if (bak_blocks(v[k], idx[k], t, i, c)) {
            saw_choosing |= (v[k] & BAK_CHOOSING) != 0;
            ls[m] = ls[k];
            idx[m] = idx[k];
            clr[m] = (unsigned char)c;
            v[m++] = v[k];
        } else if (c && (v[k] & BAK_CHOOSING)) {
            NCL_STAT(st->bak_classic_drops++);
        }
    }
    if (!m)
        return 0;
    st->contended++;
    struct ncl_backoff bo_all; /* --bakery-poll all: one backoff over the whole wait */
    ncl_backoff_init(&bo_all);
    while (m) {
        /* Predecessor: the largest non-choosing (ticket, j) blocker, else a choosing one. */
        int p = -1;
        for (int k = 0; k < m; k++) {
            if (v[k] & BAK_CHOOSING) {
                if (p < 0)
                    p = k;
                continue;
            }
            if (p < 0 || (v[p] & BAK_CHOOSING) || v[k] > v[p] || (v[k] == v[p] && idx[k] > idx[p]))
                p = k;
        }
        struct ncl_backoff bo;
        ncl_backoff_init(&bo);
        if (ncl_bakery_poll_all) /* ablation: every poll re-reads all blockers */
            ncl_backoff(&bo_all);
        for (int polls = 0; !ncl_bakery_poll_all && polls < BAK_REREAD_POLLS; polls++) {
            NCL_STAT(st->bak_pred_polls++);
            if (ncl_uc_load(ls[p]) != v[p])
                break;
            /* FCFS: a descheduled predecessor stalls everyone behind it; once
             * fully backed off, ncl_backoff yields. */
            ncl_backoff(&bo);
        }
        NCL_STAT(st->bak_rescans++);
        bak_read(ls, m, v, mode_l, mode_out);
        int m2 = 0;
        for (int k = 0; k < m; k++) {
            if (bak_blocks(v[k], idx[k], t, i, clr[k])) {
                saw_choosing |= (v[k] & BAK_CHOOSING) != 0;
                ls[m2] = ls[k];
                idx[m2] = idx[k];
                clr[m2] = clr[k] || !(v[k] & BAK_CHOOSING);
                v[m2++] = v[k];
            } else if (clr[k] && (v[k] & BAK_CHOOSING)) {
                NCL_STAT(st->bak_classic_drops++); /* the strict rule would have waited */
            }
        }
        m = m2;
    }
    if (saw_choosing)
        NCL_STAT(st->bak_choosing_seen++);
    return 1;
}

/* Node of entity e at level l: slots, width and seat. Level l's seats start
 * after the lower levels' (sum of cnt[0..l-1]); node e / k holds seats
 * (e / k) * k .. min(+k, cnt[l]) - 1. */
static ncl_line_t *bak_node(struct ncl_base *b, int l, int e, int *w, int *seat)
{
    size_t off = 0;
    for (int m = 0; m < l; m++)
        off += (size_t)b->bak_cnt[m];
    int k = b->bak_k, first = (e / k) * k;
    int left = b->bak_cnt[l] - first;
    *w = left < k ? left : k;
    *seat = e - first;
    return b->bak + off + first;
}

/* Climb leaf to root, one bakery node per level (flat: one level). */
static int bakery_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    int waited = 0, e = i;
    for (int l = 0; l < b->bak_levels; l++, e /= b->bak_k) {
        int w, seat;
        ncl_line_t *slots = bak_node(b, l, e, &w, &seat);
        waited |= bak_node_lock(slots, w, seat, st, NULL, NULL);
    }
    ncl_fence_acq(); /* lock acquired (by a load) before critical-section accesses */
    return waited ? NCL_PATH_BAKERY_WAIT : NCL_PATH_BAKERY_FAST;
}

/* Release root to leaf, store-store ordered: a seat at a higher node is shared
 * over time by its whole subtree, and releasing a lower node first would let
 * the next subtree winner write the seat we still hold (two writers). */
static void bakery_unlock(struct ncl_base *b, int i)
{
    int ent[32];
    for (int l = 0, e = i; l < b->bak_levels; l++, e /= b->bak_k)
        ent[l] = e;
    ncl_fence(); /* critical-section effects (incl. data writeback) first */
    for (int k = b->bak_levels - 1; k >= 0; k--) {
        int l = (ncl_debug_bakery & 4) ? b->bak_levels - 1 - k : k; /* DEBUG 4: leaf first (UNSAFE) */
        int w, seat;
        ncl_line_t *slots = bak_node(b, l, ent[l], &w, &seat);
        ncl_uc_store(&slots[seat], 0);
        if (k) {
            ncl_fence_ss();
            if (NCL_UNLIKELY(ncl_debug_bakery_delay))
                ncl_lat_spin_cycles(ncl_debug_bakery_delay); /* widen the gap between levels */
        }
    }
}

/* ---- (g2) hot-slot subtree under an asymmetric root ------------------------
 * Design §4g g2, with g1 in the cold tree C. NOT model-checked. R: side 0 = H's
 * winner, side 1 = C's winner; cold nodes take R only while hot_mode is set (read
 * at C's top, level_wait). hot_owner[s] has one writer at a time: a claimer holding
 * the global lock (0 -> i+1), or the owner freeing it under its submutex outside an
 * acquisition (i+1 -> 0). hot_mode is written only by lock holders: set by a
 * claimer before its slot, cleared by a holder that reads every slot free. */

#define H_FLAG(b, k, s) (&(b)->hot_tree[3 * ((k) - 1) + (s)])
#define H_TURN(b, k) (&(b)->hot_tree[3 * ((k) - 1) + 2])
#define R_FLAG(b, s) (&(b)->hot_r[(s)])
#define R_TURN(b) (&(b)->hot_r[2])
enum { R_HOT = 0, R_COLD = 1 };

static void hot_delay(void)
{
    if (ncl_debug_hot_delay)
        ncl_lat_spin_cycles(ncl_debug_hot_delay);
}

/* Peterson at R from `side`; returns 1 if it waited. *other_set: the other side's
 * flag was set at the first entry check (a node of the other side is at R). */
static int r_lock(struct ncl_base *b, int side, int *other_set, struct ncl_base_stats *st)
{
    peterson_announce(R_FLAG(b, side), R_TURN(b), (uint64_t)side);
    /* REACTIVE: R is the last level; its entry check also reads reactive's `mode`,
     * last, ordered after R's flag and turn (as tournament_lock_mode at the root). */
    const int rx = b->alg == NCL_ALG_REACTIVE;
    ncl_line_t *ls[3] = {R_FLAG(b, 1 - side), R_TURN(b), b->mode};
    uint64_t v[3];
    if (rx)
        ncl_uc_load_many_ordered(ls, 3, v);
    else
        ncl_uc_load_many(ls, 2, v);
    if (other_set)
        *other_set = v[0] != 0;
    if (!(v[0] && v[1] == (uint64_t)side)) {
        if (rx)
            b->rx_seen = v[2];
        return 0;
    }
    struct ncl_backoff bo;
    ncl_backoff_init(&bo);
    if (rx) {
        do {
            ncl_backoff(&bo);
            ncl_uc_load_many_ordered(ls, 3, v);
        } while (v[0] && v[1] == (uint64_t)side);
        b->rx_seen = v[2];
    } else {
        while (!peterson_may_enter(ls[0], ls[1], (uint64_t)side))
            ncl_backoff(&bo);
    }
    NCL_STAT(st->hot_r_waits++);
    st->contended++;
    return 1;
}

/* Climb H from slot s. H's first entry check also reads R's turn (same batch: no
 * extra round on cached-flush): the side of R's last entrant, so R_COLD means a
 * cold node has entered R since the last hot acquisition (b->hot_rcold). */
static void hot_climb(struct ncl_base *b, int s, struct ncl_base_stats *st)
{
    int pos = ncl_hot_k + s, k = pos >> 1, sd = pos & 1;
    peterson_announce(H_FLAG(b, k, sd), H_TURN(b, k), (uint64_t)sd);
    ncl_line_t *ls[3] = {H_FLAG(b, k, 1 - sd), H_TURN(b, k), R_TURN(b)};
    uint64_t v[3];
    ncl_uc_load_many(ls, 3, v);
    b->hot_rcold = v[2] == R_COLD;
    if (v[0] && v[1] == (uint64_t)sd) {
        struct ncl_backoff bo;
        ncl_backoff_init(&bo);
        st->contended++;
        while (!peterson_may_enter(ls[0], ls[1], (uint64_t)sd))
            ncl_backoff(&bo);
    }
    for (pos >>= 1; pos > 1; pos >>= 1) {
        k = pos >> 1;
        sd = pos & 1;
        if (peterson_lock(H_FLAG(b, k, sd), H_FLAG(b, k, 1 - sd), H_TURN(b, k), (uint64_t)sd))
            st->contended++;
    }
}

/* Skip the next admissible releases, doubling per call: *skip / *backoff are the
 * eviction pair (hot_adm_*) or the full-table pair (hot_full_*). */
static void hot_backoff(int *skip, int *backoff)
{
    *backoff = *backoff ? *backoff * 2 : 16;
    if (*backoff > NCL_HOT_BACKOFF_MAX)
        *backoff = NCL_HOT_BACKOFF_MAX;
    *skip = *backoff;
}
static void hot_adm_backoff(struct ncl_base *b) { hot_backoff(&b->hot_adm_skip, &b->hot_adm_backoff); }

/* H's levels of slot s, top-down, store-store ordered. */
static void hot_unlock_h(struct ncl_base *b, int s)
{
    int path[8], n = 0;
    for (int pos = ncl_hot_k + s; pos > 1; pos >>= 1)
        path[n++] = pos;
    for (int d = n - 1; d >= 0; d--) {
        ncl_uc_store(H_FLAG(b, path[d] >> 1, path[d] & 1), 0);
        if (d)
            ncl_fence_ss();
    }
}

/* Placement: the free slot whose lowest common ancestor with every occupied slot
 * is highest (hot nodes meet near H's top); -1 if none is free. */
static int hot_pick(const uint64_t *own, int k)
{
    int best = -1, bscore = -1;
    for (int s = 0; s < k; s++) {
        if (own[s])
            continue;
        int score = 64;
        for (int o = 0; o < k; o++)
            if (own[o]) {
                int lv = 32 - __builtin_clz((unsigned)(s ^ o)); /* LCA level in H */
                if (lv < score)
                    score = lv;
            }
        if (score > bscore) {
            bscore = score;
            best = s;
        }
    }
    return best;
}

/* Holding the global lock: is any slot free? (one batch of k lines) */
static int hot_any_free(struct ncl_base *b)
{
    ncl_line_t *ls[32];
    uint64_t own[32];
    for (int s = 0; s < ncl_hot_k; s++)
        ls[s] = &b->hot_owner[s];
    ncl_uc_load_many(ls, ncl_hot_k, own);
    for (int s = 0; s < ncl_hot_k; s++)
        if (!own[s])
            return 1;
    return 0;
}

/* Holding the global lock (through C): claim a free slot for node i. */
static int hot_claim(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    if (!b->hot_mode_seen) {
        /* Before the slot: every cold node that wins C's top after our release
         * reads it and enters R. */
        ncl_uc_store(b->hot_mode, 1);
        NCL_STAT(st->hot_mode_sets++);
        b->hot_mode_seen = 1;
        ncl_fence();
    }
    ncl_line_t *ls[32];
    uint64_t own[32];
    for (int s = 0; s < ncl_hot_k; s++)
        ls[s] = &b->hot_owner[s];
    ncl_uc_load_many(ls, ncl_hot_k, own);
    int s = hot_pick(own, ncl_hot_k);
    if (s < 0) {
        NCL_STAT(st->hot_full++);
        hot_backoff(&b->hot_full_skip, &b->hot_full_backoff); /* don't re-read it each time */
        return 0;
    }
    b->hot_full_backoff = 0;
    if (NCL_UNLIKELY(ncl_debug_hot & 2))
        hot_delay(); /* widen read-table -> claim for the unlocked claimer */
    ncl_uc_store(&b->hot_owner[s], (uint64_t)i + 1);
    ncl_fence();
    atomic_store_explicit(&b->my_slot, s, memory_order_relaxed);
    b->hot_hist = 0;
    b->hot_nhist = 0;
    b->hot_since_free = 16; /* until a free slot is seen, judge every sample */
    atomic_fetch_add_explicit(&ncl_hot_held, 1, memory_order_relaxed);
    NCL_STAT(st->hot_claims++);
    return 1;
}

void ncl_tour_hot_free(struct ncl_base *b, struct ncl_base_stats *st)
{
    (void)st;
    int s = atomic_load_explicit(&b->my_slot, memory_order_relaxed);
    if (s < 0)
        return;
    ncl_uc_store(&b->hot_owner[s], 0); /* our hot flags are clear: freed after a release */
    ncl_fence();
    atomic_store_explicit(&b->my_slot, -1, memory_order_relaxed);
    b->hot_clear_hint = 1;
    /* Every free (cold share, lease, detach) is evidence the slot did not pay off:
     * back off admissions (reset after 64 hot acquisitions of a later slot). */
    hot_adm_backoff(b);
    atomic_fetch_sub_explicit(&ncl_hot_held, 1, memory_order_relaxed);
}

/* Holding the global lock through R's cold side: clear hot_mode if every slot is
 * free. Slots are freed only outside acquisitions and claimed only by holders, so
 * no node is in H or on R's hot side now, and none gets there before the next
 * claim, which sets hot_mode again. */
static void hot_clear_check(struct ncl_base *b, struct ncl_base_stats *st)
{
    NCL_STAT(st->hot_clear_checks++);
    if (!(ncl_debug_hot & 16)) { /* DEBUG 16: UNSAFE, clear without reading the slots */
        ncl_line_t *ls[32];
        uint64_t own[32];
        for (int s = 0; s < ncl_hot_k; s++)
            ls[s] = &b->hot_owner[s];
        ncl_uc_load_many(ls, ncl_hot_k, own);
        for (int s = 0; s < ncl_hot_k; s++)
            if (own[s])
                return;
    }
    ncl_uc_store(b->hot_mode, 0);
    b->hot_mode_seen = 0;
    NCL_STAT(st->hot_mode_clears++);
}

/* Admission (at a cold release, holding the lock): recent reuse, and either g1's
 * learned cap shows contenders meeting low enough that H + R is shorter than the
 * rest of C, or a hot node was at R when we entered it (joining H, we would meet it
 * there instead of climbing C and R; without this, a partner of a hot node stops
 * qualifying once it no longer meets anyone in C, and a group never forms). */
static int hot_admit(struct ncl_base *b, int depth)
{
    /* g1's cap test is sticky for 64 global releases: once a hot node leaves C, its
     * partners stop meeting anyone there and their caps rise again; they must still
     * be able to join. */
    if (ncl_retain_probe > 0 && b->keep_need &&
        __builtin_ctz((unsigned)ncl_hot_k) + 1 < depth - b->keep_cap)
        b->hot_eligible = 64;
    else if (b->hot_eligible > 0)
        b->hot_eligible--;
    if (b->hot_streak < 4)
        return 0; /* 4 consecutive short gaps: sustained reuse, not a chance one */
    return ncl_hot_admit_always || b->hot_eligible > 0 ||
           (b->hot_path == NCL_HOT_PATH_COLD_R && b->hot_at_r);
}

static void tournament_lock_hot(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    const uint64_t prev = atomic_load_explicit(&b->hot_last, memory_order_relaxed), now = ncl_cycles();
    atomic_store_explicit(&b->hot_last, now, memory_order_relaxed);
    if (prev && now - prev <= ncl_hot_window_cycles) {
        if (b->hot_streak < 1000)
            b->hot_streak++;
    } else {
        b->hot_streak = 0;
    }
    int s = atomic_load_explicit(&b->my_slot, memory_order_relaxed);
    if (s >= 0) {
        if (NCL_UNLIKELY(ncl_debug_hot & 1))
            hot_delay(); /* widen choose-path -> climb against an unlocked lease free */
        b->hot_slot_acq = s; /* the release clears what this acquisition took */
        hot_climb(b, s, st);
        int cold_at_r;
        b->hot_rwaited = r_lock(b, R_HOT, &cold_at_r, st);
        b->hot_rcold |= cold_at_r; /* a cold node waiting at R also counts */
        ncl_fence_acq(); /* R acquired by its entry check (loads) */
        b->hot_path = NCL_HOT_PATH_HOT;
        NCL_STAT(st->hot_acqs++);
        return;
    }
    if (NCL_UNLIKELY(ncl_debug_hot & 2)) {
        b->hot_mode_seen = 0; /* UNSAFE: claim without holding the global lock */
        hot_claim(b, i, st);
    }
    uint64_t mode = tournament_lock_retain(b, i, st);
    b->hot_mode_seen = mode != 0;
    if (mode) {
        b->hot_rwaited = r_lock(b, R_COLD, &b->hot_at_r, st);
        ncl_fence_acq(); /* R acquired by its entry check (loads) */
        b->hot_path = NCL_HOT_PATH_COLD_R;
        NCL_STAT(st->hot_r_acqs++);
    } else {
        b->hot_path = NCL_HOT_PATH_COLD;
        b->hot_at_r = 0;
    }
}

static void tournament_unlock_hot(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    if (b->hot_path == NCL_HOT_PATH_HOT) {
        int s = b->hot_slot_acq;
        b->hot_hist = ((b->hot_hist << 1) | (b->hot_rcold ? 1u : 0u)) & 0xffffu;
        if (b->hot_nhist < 64 && ++b->hot_nhist == 64) {
            b->hot_adm_backoff = 0; /* the slot paid off for a while: admit freely again */
            b->hot_crowd = 0;
        }
        /* Cold share: at least half of the last min(n, 16) hot acquisitions saw a cold
         * node (entered R since the previous hot one, or waiting there); decided from
         * 4 on, so a slot on a lock others use costs them R only briefly. */
        if (b->hot_since_free < 16)
            b->hot_since_free++;
        int n = b->hot_nhist < 16 ? b->hot_nhist : 16;
        int evict = n >= 4 && 2 * __builtin_popcount(b->hot_hist & ((1u << n) - 1)) >= n;
        if (evict) {
            if (hot_any_free(b)) {
                /* A free slot: not a crowd; evict now. (Waiting up to 16 samples for
                 * partners to claim it cost the cold nodes ~10 R climbs per sample at
                 * L=16, and partners join anyway: sticky eligibility, join at R.) */
                b->hot_since_free = 0;
                b->hot_crowd = 0;
            } else {
                /* Full: judge only the samples since the table filled (earlier ones
                 * may show partners that have joined since). A crowd if it holds. */
                int m = b->hot_since_free;
                evict = m >= 4 && 2 * __builtin_popcount(b->hot_hist & ((1u << m) - 1)) >= m;
                b->hot_crowd = evict;
            }
        }
        ncl_fence(); /* critical-section effects first */
        if (NCL_UNLIKELY(ncl_debug_hot & 4)) { /* UNSAFE: levels below before R */
            hot_unlock_h(b, s);
            hot_delay();
            ncl_fence_ss();
            ncl_uc_store(R_FLAG(b, R_HOT), 0);
        } else {
            ncl_uc_store(R_FLAG(b, R_HOT), 0);
            ncl_fence_ss();
            hot_unlock_h(b, s);
        }
        if (evict) { /* cold share: other nodes use this lock; R taxes them. A crowd
                      * (table full) gives up the join bypass, so its churn dies out
                      * under the backoff. */
            ncl_fence();
            ncl_tour_hot_free(b, st);
            NCL_STAT(st->hot_free_fair++);
        }
        return;
    }
    const int path = b->hot_path;
    int admit = atomic_load_explicit(&b->my_slot, memory_order_relaxed) < 0 &&
                hot_admit(b, ncl_tour_depth(b));
    /* Joining a hot node met at R ignores the eviction backoff (direct evidence of
     * a group; otherwise two partners evicted in turn stay out of step); the
     * full-table backoff always applies. */
    const int join = b->hot_path == NCL_HOT_PATH_COLD_R && b->hot_at_r && !b->hot_crowd;
    if (admit && b->hot_full_skip > 0) {
        b->hot_full_skip--;
        admit = 0;
    } else if (admit && !join && b->hot_adm_skip > 0) {
        b->hot_adm_skip--;
        admit = 0;
    }
    if (admit) {
        if (hot_claim(b, i, st))
            b->hot_keep0 = 1;
    } else if (path == NCL_HOT_PATH_COLD_R) {
        if (!b->hot_at_r) /* no hot node at R: hot_mode may be stale */
            b->hot_clear_cnt++;
        if (b->hot_clear_cnt >= 1 || b->hot_clear_hint) {
            b->hot_clear_cnt = 0;
            b->hot_clear_hint = 0;
            hot_clear_check(b, st);
        }
    } else {
        b->hot_clear_hint = 0; /* bypassed R: hot_mode is already 0 */
    }
    if (path != NCL_HOT_PATH_COLD_R) {
        tournament_unlock_retain(b, i, st);
        return;
    }
    ncl_fence();
    if (NCL_UNLIKELY(ncl_debug_hot & 4)) { /* UNSAFE: C before R */
        tournament_unlock_retain(b, i, st);
        hot_delay();
        ncl_fence_ss();
        ncl_uc_store(R_FLAG(b, R_COLD), 0);
    } else {
        ncl_uc_store(R_FLAG(b, R_COLD), 0);
        ncl_fence_ss();
        tournament_unlock_retain(b, i, st);
    }
}

/* ---- REACTIVE with g1/g2 ---------------------------------------------------
 * Reactive's tournament mode is g1's tournament, with g2 its hot-slot subtree.
 * `mode` is read in the entry check of the acquisition's last level: C's top
 * (level_wait, or tournament_lock_retain's kept-level batch) or R (r_lock), after
 * that level's flag and turn, as tournament_lock_mode reads it at the plain root;
 * on a path through R, R's read is the one that counts. The argument is
 * tournament_lock_mode's, applied to whichever level admits the holder: a switcher
 * stores mode before releasing the whole lock. A stale acquisition (mode 0) gives
 * the lock back at once, keeping nothing (rx_tour_abort). Kept levels and hot
 * slots outlive a switch to Lamport: the sweeper drops levels other nodes wait on
 * or after the lease, and slots are freed by the hot lease. NOT model-checked. */
static void rx_tour_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    uint64_t early = 0;
    if (NCL_UNLIKELY(ncl_debug_react & 64)) {
        /* UNSAFE: mode read before the climb, so it can predate the release that
         * admits us (a switch in between is missed). */
        early = ncl_uc_load(b->mode);
        if (ncl_debug_mode_delay)
            ncl_lat_spin_cycles(ncl_debug_mode_delay);
    }
    b->rx_seen = ~(uint64_t)0; /* every path below overwrites it */
    if (ncl_hot_k)
        tournament_lock_hot(b, i, st);
    else
        tournament_lock_retain(b, i, st);
    if (ncl_tour_depth(b) == 0 && (!ncl_hot_k || b->hot_path == NCL_HOT_PATH_COLD))
        b->rx_seen = ncl_uc_load(b->mode); /* no level: after the closing fence */
    if (NCL_UNLIKELY(ncl_debug_react & 64))
        b->rx_seen = early;
}

static void rx_tour_unlock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    if (ncl_hot_k)
        tournament_unlock_hot(b, i, st);
    else
        tournament_unlock_retain(b, i, st);
}

/* A stale tournament acquisition (mode 0): release every level held, root first,
 * with no retention, admission or eviction. The acquisition held C's whole path
 * (kept_levels is 0 after any acquisition), or H's path. */
static void rx_tour_abort(struct ncl_base *b, int i)
{
    ncl_fence();
    if (ncl_hot_k && b->hot_path == NCL_HOT_PATH_HOT) {
        ncl_uc_store(R_FLAG(b, R_HOT), 0);
        ncl_fence_ss();
        hot_unlock_h(b, b->hot_slot_acq);
        return;
    }
    if (ncl_hot_k && b->hot_path == NCL_HOT_PATH_COLD_R) {
        ncl_uc_store(R_FLAG(b, R_COLD), 0);
        ncl_fence_ss();
    }
    tournament_unlock_nofence(b, i);
}

/* ---- dispatch ----------------------------------------------------------- */

int ncl_base_lock(struct ncl_base *b, int i, struct ncl_base_stats *st)
{
    switch (b->alg) {
    case NCL_ALG_LAMPORT: return lamport_lock(b, i, st);
    case NCL_ALG_TOURNAMENT:
        if (ncl_retain && ncl_hot_k)
            tournament_lock_hot(b, i, st);
        else if (ncl_retain)
            tournament_lock_retain(b, i, st);
        else if (ncl_tour_hot_probe && b->mode) {
            /* g2's bypass test: read hot_mode as the cold tree's top would. It is
             * never set, so the lock behaves as the plain tournament. */
            if (tournament_lock_mode(b, i, st))
                NCL_STAT(st->hot_mode_set++);
        } else
            tournament_lock(b, i, st);
        return NCL_PATH_TOURNAMENT;
    case NCL_ALG_REACTIVE: return reactive_lock(b, i, st);
    case NCL_ALG_HYBRID: return hybrid_lock(b, i, st);
    case NCL_ALG_AK: return ak_lock(b, i, st);
    case NCL_ALG_BAKERY: return bakery_lock(b, i, st);
    case NCL_ALG_PTHREAD:
        if (pthread_mutex_lock(b->mtx))
            abort();
        return NCL_PATH_PTHREAD;
    case NCL_ALG_SERVER:
    case NCL_ALG_FASTSRV:
    case NCL_ALG_AKSRV: break; /* handled in src/server.c */
    }
    return -1;
}

void ncl_base_unlock(struct ncl_base *b, int i, int path, struct ncl_base_stats *st)
{
    switch (b->alg) {
    case NCL_ALG_LAMPORT: lamport_unlock(b, i); break;
    case NCL_ALG_TOURNAMENT:
        if (ncl_retain && ncl_hot_k) {
            tournament_unlock_hot(b, i, st);
            break;
        }
        if (ncl_retain) {
            tournament_unlock_retain(b, i, st);
            break;
        }
        ncl_fence();
        tournament_unlock_nofence(b, i);
        break;
    case NCL_ALG_REACTIVE: reactive_unlock(b, i, st); break;
    case NCL_ALG_HYBRID: hybrid_unlock(b, i, path, st); break;
    case NCL_ALG_AK: ak_unlock(b, i, path, st); break;
    case NCL_ALG_BAKERY: bakery_unlock(b, i); break;
    case NCL_ALG_PTHREAD:
        if (pthread_mutex_unlock(b->mtx))
            abort();
        break;
    case NCL_ALG_SERVER:
    case NCL_ALG_FASTSRV:
    case NCL_ALG_AKSRV: break;
    }
}

const char *ncl_alg_name(ncl_alg_t a)
{
    switch (a) {
    case NCL_ALG_LAMPORT: return "lamport";
    case NCL_ALG_TOURNAMENT: return "tournament";
    case NCL_ALG_HYBRID: return "hybrid";
    case NCL_ALG_AK: return "ak";
    case NCL_ALG_AKSRV: return "aksrv";
    case NCL_ALG_PTHREAD: return "pthread";
    case NCL_ALG_SERVER: return "server";
    case NCL_ALG_FASTSRV: return "fastsrv";
    case NCL_ALG_REACTIVE: return "reactive";
    case NCL_ALG_BAKERY: return "bakery";
    }
    return "?";
}

int ncl_alg_parse(const char *s, ncl_alg_t *out)
{
    if (!strcmp(s, "lamport") || !strcmp(s, "a")) *out = NCL_ALG_LAMPORT;
    else if (!strcmp(s, "tournament") || !strcmp(s, "b")) *out = NCL_ALG_TOURNAMENT;
    else if (!strcmp(s, "hybrid") || !strcmp(s, "d")) *out = NCL_ALG_HYBRID;
    else if (!strcmp(s, "ak")) *out = NCL_ALG_AK;
    else if (!strcmp(s, "aksrv")) *out = NCL_ALG_AKSRV;
    else if (!strcmp(s, "pthread")) *out = NCL_ALG_PTHREAD;
    else if (!strcmp(s, "server") || !strcmp(s, "c")) *out = NCL_ALG_SERVER;
    else if (!strcmp(s, "fastsrv") || !strcmp(s, "e")) *out = NCL_ALG_FASTSRV;
    else if (!strcmp(s, "reactive") || !strcmp(s, "f")) *out = NCL_ALG_REACTIVE;
    else if (!strcmp(s, "bakery") || !strcmp(s, "g")) *out = NCL_ALG_BAKERY;
    else return -1;
    return 0;
}

/* ---- debugging: the lock's shared state as text (ncl_base_debug, base.h) */
#define DBG(...) (n += snprintf(buf + n, n < len ? (size_t)(len - n) : 0, __VA_ARGS__))
int ncl_base_debug(struct ncl_base *b, char *buf, int len)
{
    int n = 0;
    if (len > 0)
        buf[0] = 0;
    if (b->mode)
        DBG(" mode=%llu/%llx", (unsigned long long)ncl_uc_load(b->mode),
            (unsigned long long)ncl_uc_load_w(b->mode, 1));
    if (b->lam) {
        DBG(" x=%llx y=%llx", (unsigned long long)ncl_uc_load(LAM_X(b)),
            (unsigned long long)ncl_uc_load(LAM_Y(b)));
        for (int i = 0; i < b->P; i++) {
            uint64_t v = ncl_uc_load(LAM_B(b, i));
            if (v)
                DBG(" b[%d]=%llx", i, (unsigned long long)v);
        }
    }
    if (b->bak) {
        int seats = 0;
        for (int l = 0; l < b->bak_levels; l++)
            seats += b->bak_cnt[l];
        if (!b->bak_levels)
            seats = b->P;
        for (int i = 0; i < seats; i++) {
            uint64_t v = ncl_uc_load(&b->bak[i]);
            if (v)
                DBG(" bak[%d]=%s%llu", i, (v & BAK_CHOOSING) ? "C+" : "",
                    (unsigned long long)(v & ~BAK_CHOOSING));
        }
    }
    if (b->tree && (b->alg == NCL_ALG_TOURNAMENT || b->alg == NCL_ALG_REACTIVE ||
                    b->alg == NCL_ALG_HYBRID || b->alg == NCL_ALG_AK)) {
        for (int k = 1; k < b->leaves; k++) {
            uint64_t f0 = ncl_uc_load(T_FLAG(b, k, 0)), f1 = ncl_uc_load(T_FLAG(b, k, 1));
            if (f0 || f1)
                DBG(" t%d=%llx,%llx,turn%llu", k, (unsigned long long)f0, (unsigned long long)f1,
                    (unsigned long long)ncl_uc_load(T_TURN(b, k)));
        }
    }
    return n;
}
#undef DBG
