/*
 * Runtime stress test (design §5).
 *
 * One process per emulated node (scripts/ncl_run.sh ncl_stress [options];
 * bench/harness.h); each runs T threads that repeatedly acquire a random lock. Every lock guards {counter, checksum, words[W]} in
 * the cached data region. Checks:
 *   - mutual exclusion: an uncached occupant word per lock must be 0 on entry
 *     and still ours on exit;
 *   - data visibility: the checksum must match the data on entry (catches a
 *     stale/torn view, e.g. a missing invalidate);
 *   - no lost updates: sum of counters == total acquisitions (catches a
 *     missing writeback, or a whole-snapshot stale read).
 * Random delays are injected inside and outside critical sections.
 *
 * With --backend emu, --skip-wb / --skip-inv must make this test FAIL;
 * that is the check that the emulator actually models non-coherence.
 * Node 0 gathers the per-node results, checks the final data and prints the
 * verdict; --timeout is enforced by the launcher.
 */
#define _GNU_SOURCE
#include <getopt.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../bench/harness.h"
#include "ncl/lock.h"
#include "ncl/barrier.h"
#include "ncl/cond.h"
#include "ncl/cpus.h"

struct lockdata {
    uint64_t counter;
    uint64_t checksum;
    uint64_t words[];
};

static int nnodes = 4, nthreads = 2, nlocks = 4, nwords = 16, pin = 0, precise = 0;
static long iters = 100000;
static int timeout_s = 0;
static unsigned reset_delay_ns = 0;
static unsigned grant_delay_ns = 0;
static unsigned lamport_delay_ns = 0, mode_delay_ns = 0, bakery_delay_ns = 0, retain_delay_ns = 0;
static unsigned max_delay_ns = 200;
static size_t stride;
static uint64_t delay_cycles;
/* --cond ring|pc: condition-variable modes on lock 0 (see cond_worker). */
enum { COND_OFF, COND_RING, COND_PC };
static int cond_mode = COND_OFF;
static unsigned cond_delay_ns = 0;
#define PC_SLOTS 8
/* --barrier all|alt: barrier modes (see barrier_worker). */
enum { BAR_OFF, BAR_ALL, BAR_ALT };
static int bar_mode = BAR_OFF;

/* User lines [0..nlocks): occupant of each lock. */
static ncl_line_t *occ_line(int l) { return ncl_user_line((size_t)l); }

struct node_result {
    uint64_t acq, viol, cksum_err;
    uint64_t psum, csum; /* --cond pc: sums of the values produced / consumed */
    uint64_t berr;       /* --barrier: passes before every arrival (or after a later one) */
};

static struct lockdata *ld(int l) { return ncl_data_ptr((ncl_off_t)l * stride); }

static uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

static uint64_t checksum(const struct lockdata *d)
{
    uint64_t h = mix(0x1234, d->counter);
    for (int i = 0; i < nwords; i++)
        h = mix(h, d->words[i]);
    return h;
}

static uint64_t xorshift(uint64_t *s)
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

static void rand_delay(uint64_t *rng)
{
    if (delay_cycles)
        ncl_lat_spin_cycles(xorshift(rng) % delay_cycles);
}

struct worker {
    pthread_t tid;
    int node, idx;
    uint64_t acq, viol, cksum_err;
    uint64_t psum, csum;
    uint64_t berr;
};

static uint64_t thread_seed(const struct worker *w)
{
    /* splitmix64-scrambled seed: raw seeds differing in a few bits give
     * correlated xorshift streams. */
    uint64_t rng = (((uint64_t)w->node << 32) | (uint64_t)w->idx) + 0x9e3779b97f4a7c15ull;
    rng = (rng ^ (rng >> 30)) * 0xbf58476d1ce4e5b9ull;
    rng = (rng ^ (rng >> 27)) * 0x94d049bb133111ebull;
    return (rng ^ (rng >> 31)) | 1;
}

/* Occupancy check of lock l around a stretch of its critical section. */
static void cs_enter(struct worker *w, int l, uint64_t tag)
{
    ncl_line_t *occ = occ_line(l);
    if (ncl_uc_load(occ) != 0)
        w->viol++;
    ncl_uc_store(occ, tag);
    ncl_fence();
    struct lockdata *d = ld(l);
    if (d->checksum != checksum(d))
        w->cksum_err++;
}

static void cs_leave(struct worker *w, int l, uint64_t tag)
{
    ncl_line_t *occ = occ_line(l);
    ncl_fence();
    if (ncl_uc_load(occ) != tag)
        w->viol++;
    ncl_uc_store(occ, 0);
    ncl_fence();
}

/* Wait on cond, leaving and re-entering the critical section of lock 0. */
static void cs_wait(struct worker *w, struct ncl_thread *t, int cond, uint64_t tag)
{
    cs_leave(w, 0, tag);
    ncl_cond_wait(t, cond, 0, NULL, NULL);
    cs_enter(w, 0, tag);
}

/* --cond ring: a token passes through all P = N*T threads in order (lock 0's counter mod
 * P names the holder); a thread waits on cond 0 until it is its turn, takes it and
 * broadcasts. A lost wakeup stops the ring (caught by --timeout).
 * --cond pc: a bounded queue (PC_SLOTS) under lock 0, cond 0 = not empty, cond 1 = not
 * full; the threads of even nodes produce iters values each, those of odd nodes consume
 * iters each (every wakeup crosses nodes); node 0 checks that the sums match. */
static void cond_worker(struct worker *w, struct ncl_thread *t, uint64_t *rng, uint64_t tag)
{
    const uint64_t P = (uint64_t)nnodes * (uint64_t)nthreads;
    const uint64_t g = tag - 1;
    struct lockdata *d = ld(0);
    for (long it = 0; it < iters; it++) {
        ncl_acquire(t, 0);
        cs_enter(w, 0, tag);
        int wake;
        if (cond_mode == COND_RING) {
            while (d->counter % P != g)
                cs_wait(w, t, 0, tag);
            wake = 0;
        } else if (w->node % 2 == 0) {
            while (d->words[1] - d->words[0] == PC_SLOTS)
                cs_wait(w, t, 1, tag);
            uint64_t v = mix(tag, (uint64_t)it);
            d->words[2 + d->words[1] % PC_SLOTS] = v;
            d->words[1]++;
            w->psum += v;
            wake = 0;
        } else {
            while (d->words[1] == d->words[0])
                cs_wait(w, t, 0, tag);
            w->csum += d->words[2 + d->words[0] % PC_SLOTS];
            d->words[0]++;
            wake = 1;
        }
        rand_delay(rng);
        d->counter++;
        d->checksum = checksum(d);
        cs_leave(w, 0, tag);
        ncl_cond_signal(t, wake);
        ncl_release(0, NULL, 0);
        w->acq++;
        rand_delay(rng);
    }
}

/* --barrier: lock l's counter + 1 (an arrival's record), in a critical section. */
static void bar_bump(struct worker *w, struct ncl_thread *t, int l, uint64_t tag, uint64_t *rng)
{
    ncl_acquire(t, l);
    cs_enter(w, l, tag);
    struct lockdata *d = ld(l);
    rand_delay(rng);
    d->counter++;
    d->checksum = checksum(d);
    cs_leave(w, l, tag);
    ncl_release(l, NULL, 0);
    w->acq++;
}

/* --barrier: after a pass, lock l's counter must be in [lo, hi]; the serial thread
 * counts itself in words[0]. */
static void bar_check(struct worker *w, struct ncl_thread *t, int l, uint64_t tag, uint64_t lo,
                      uint64_t hi, int serial)
{
    ncl_acquire(t, l);
    cs_enter(w, l, tag);
    struct lockdata *d = ld(l);
    if (d->counter < lo || d->counter > hi)
        w->berr++;
    if (serial) {
        d->words[0]++;
        d->checksum = checksum(d);
    }
    cs_leave(w, l, tag);
    ncl_release(l, NULL, 0);
}

/* --barrier all: every round, each of the P = N*T threads adds 1 to lock 0's counter,
 * waits at barrier 0 (count P), then checks that the counter is in [(r+1)P, (r+2)P]
 * (everyone arrived in round r, nobody past round r+1's arrival).
 * --barrier alt: first, the threads of the nodes with (node + r) even do the same on
 * lock 1 and barrier 1 (count P/2), where the counter must be exactly (r+1)P/2; a node
 * takes part in every other episode of barrier 1, so it must learn the current episode
 * from the device. The serial threads count themselves (one per episode). */
static void barrier_worker(struct worker *w, struct ncl_thread *t, uint64_t *rng, uint64_t tag)
{
    const uint64_t P = (uint64_t)nnodes * (uint64_t)nthreads;
    for (long it = 0; it < iters; it++) {
        const uint64_t r = (uint64_t)it;
        if (bar_mode == BAR_ALT && (w->node + it) % 2 == 0) {
            bar_bump(w, t, 1, tag, rng);
            int s = ncl_barrier_wait(t, 1, (unsigned)(P / 2));
            bar_check(w, t, 1, tag, (r + 1) * P / 2, (r + 1) * P / 2, s);
        }
        bar_bump(w, t, 0, tag, rng);
        rand_delay(rng);
        int s = ncl_barrier_wait(t, 0, (unsigned)P);
        bar_check(w, t, 0, tag, (r + 1) * P, (r + 2) * P, s);
        rand_delay(rng);
    }
}

static void *worker_main(void *arg)
{
    struct worker *w = arg;
    struct ncl_thread t;
    ncl_thread_init(&t, w->idx);
    uint64_t rng = thread_seed(w);
    uint64_t tag = (uint64_t)w->node * (uint64_t)nthreads + (uint64_t)w->idx + 1;

    if (pin) {
        ncl_pin_self(ncl_cpu_slot(w->node * nthreads + w->idx));
    }

    harness_wait_start();

    if (cond_mode) {
        cond_worker(w, &t, &rng, tag);
        return NULL;
    }
    if (bar_mode) {
        barrier_worker(w, &t, &rng, tag);
        return NULL;
    }
    for (long it = 0; it < iters; it++) {
        int l = (int)(xorshift(&rng) % (uint64_t)nlocks);
        ncl_acquire(&t, l);

        ncl_line_t *occ = occ_line(l);
        if (ncl_uc_load(occ) != 0)
            w->viol++;
        ncl_uc_store(occ, tag);
        ncl_fence();

        struct lockdata *d = ld(l);
        if (d->checksum != checksum(d))
            w->cksum_err++;
        int k = (int)(xorshift(&rng) % (uint64_t)nwords);
        d->words[k] += xorshift(&rng) | 1;
        rand_delay(&rng);
        d->counter++;
        d->checksum = checksum(d);

        ncl_fence();
        if (ncl_uc_load(occ) != tag)
            w->viol++;
        ncl_uc_store(occ, 0);

        if (precise) {
            struct ncl_range r[2] = {
                {d, 2 * sizeof(uint64_t)},
                {&d->words[k], sizeof(uint64_t)},
            };
            ncl_release(l, r, 2);
        } else {
            ncl_release(l, NULL, 0);
        }
        w->acq++;
        rand_delay(&rng);
    }
    return NULL;
}

static int node_main(int node)
{
    if (ncl_node_attach(node) < 0)
        return 2;
    struct worker *ws = calloc((size_t)nthreads, sizeof *ws);
    for (int i = 0; i < nthreads; i++) {
        ws[i].node = node;
        ws[i].idx = i;
        pthread_create(&ws[i].tid, NULL, worker_main, &ws[i]);
    }
    harness_start();
    uint64_t acq = 0, viol = 0, ck = 0, psum = 0, csum = 0, berr = 0;
    for (int i = 0; i < nthreads; i++) {
        pthread_join(ws[i].tid, NULL);
        berr += ws[i].berr;
        acq += ws[i].acq;
        viol += ws[i].viol;
        ck += ws[i].cksum_err;
        psum += ws[i].psum;
        csum += ws[i].csum;
    }
    ncl_node_detach(); /* all nodes done; servers stopped */
    struct ncl_node_stats st;
    ncl_node_stats(&st);
    viol += st.srv.errors;       /* server-detected protocol violations */
    viol += st.ho.stale_announce; /* resurrected announce words (2b) */
    printf("node %2d: acq=%lu viol=%lu cksum_err=%lu", node, (unsigned long)acq,
           (unsigned long)viol, (unsigned long)ck);
    for (int p = 0; p < NCL_PATH__COUNT; p++)
        if (st.path[p])
            printf(" %s=%lu", ncl_path_names[p], (unsigned long)st.path[p]);
    if (st.base.lamport_retries)
        printf(" lamport_retries=%lu", (unsigned long)st.base.lamport_retries);
    if (st.ho.gate_entries)
        printf(" gate=%lu missed_announce=%lu sent=%lu frees=%lu", (unsigned long)st.ho.gate_entries,
               (unsigned long)st.ho.missed_announce, (unsigned long)st.ho.handoffs_sent,
               (unsigned long)st.ho.frees);
    struct ncl_base_stats sb = st.base;
    ncl_base_stats_add(&sb, &st.srv.base);
    if (sb.split_fail_closed || sb.split_fail_lost)
        printf(" split_closed=%lu split_lost=%lu", (unsigned long)sb.split_fail_closed,
               (unsigned long)sb.split_fail_lost);
    if (sb.split_resets || sb.split_reset_skips)
        printf(" door_resets=%lu reset_skips=%lu", (unsigned long)sb.split_resets,
               (unsigned long)sb.split_reset_skips);
    if (sb.react_up || sb.react_down || sb.react_stale)
        printf(" react_up=%lu react_down=%lu react_stale=%lu", (unsigned long)sb.react_up,
               (unsigned long)sb.react_down, (unsigned long)sb.react_stale);
    if (sb.bak_pred_polls || sb.bak_rescans)
        printf(" bak_pred_polls=%lu bak_rescans=%lu bak_choosing_seen=%lu bak_classic_drops=%lu",
               (unsigned long)sb.bak_pred_polls, (unsigned long)sb.bak_rescans,
               (unsigned long)sb.bak_choosing_seen, (unsigned long)sb.bak_classic_drops);
    if (sb.ret_hits || sb.ret_rel_drops || sb.ret_sweep_drops || sb.ret_lease_drops)
        printf(" ret_hits=%lu ret_skipped=%lu ret_acq_drops=%lu ret_rel_drops=%lu"
               " ret_sweep_drops=%lu ret_lease_drops=%lu ret_sweep_busy=%lu",
               (unsigned long)sb.ret_hits, (unsigned long)sb.ret_levels_skipped,
               (unsigned long)sb.ret_acq_drops, (unsigned long)sb.ret_rel_drops,
               (unsigned long)sb.ret_sweep_drops, (unsigned long)sb.ret_lease_drops,
               (unsigned long)sb.ret_sweep_busy);
    if (sb.keep_keeps || sb.keep_announces)
        printf(" keep_keeps=%lu keep_hits=%lu keep_want_revokes=%lu keep_lease_revokes=%lu"
               " keep_forced=%lu keep_idle=%lu keep_skips=%lu keep_full=%lu keep_holder_ends=%lu",
               (unsigned long)sb.keep_keeps, (unsigned long)sb.keep_hits,
               (unsigned long)sb.keep_want_revokes, (unsigned long)sb.keep_lease_revokes,
               (unsigned long)sb.keep_forced, (unsigned long)sb.keep_idle,
               (unsigned long)sb.keep_skips, (unsigned long)sb.keep_full,
               (unsigned long)sb.keep_holder_ends);
    if (sb.hot_acqs || sb.hot_claims || sb.hot_r_acqs)
        printf(" hot_acqs=%lu hot_r_acqs=%lu hot_claims=%lu hot_full=%lu hot_free_fair=%lu"
               " hot_free_lease=%lu hot_mode_sets=%lu hot_mode_clears=%lu",
               (unsigned long)sb.hot_acqs, (unsigned long)sb.hot_r_acqs,
               (unsigned long)sb.hot_claims, (unsigned long)sb.hot_full,
               (unsigned long)sb.hot_free_fair, (unsigned long)sb.hot_free_lease,
               (unsigned long)sb.hot_mode_sets, (unsigned long)sb.hot_mode_clears);
    if (sb.ret_cap_lowers || sb.ret_cap_raises || sb.ret_policy_skips)
        printf(" ret_cap_lowers=%lu ret_cap_raises=%lu ret_policy_skips=%lu",
               (unsigned long)sb.ret_cap_lowers, (unsigned long)sb.ret_cap_raises,
               (unsigned long)sb.ret_policy_skips);
    if (st.ho.stale_announce)
        printf(" STALE_ANNOUNCE=%lu", (unsigned long)st.ho.stale_announce);
    if (st.global_releases != st.acquires)
        printf(" global_releases=%lu cap_releases=%lu", (unsigned long)st.global_releases,
               (unsigned long)st.cap_releases);
    if (st.srv.msgs)
        printf(" srv_msgs=%lu srv_errors=%lu top_acq=%lu", (unsigned long)st.srv.msgs,
               (unsigned long)st.srv.errors, (unsigned long)st.srv.top_acquires);
    if (cond_mode) {
        struct ncl_cond_stats cs;
        ncl_cond_stats(&cs);
        printf(" cond_waits=%lu cond_signals=%lu cond_polls=%lu cond_poll_news=%lu cond_sleeps=%lu",
               (unsigned long)cs.waits, (unsigned long)cs.signals, (unsigned long)cs.polls,
               (unsigned long)cs.poll_news, (unsigned long)cs.sleeps);
    }
    if (bar_mode) {
        struct ncl_barrier_stats bs;
        ncl_barrier_stats(&bs);
        printf(" bar_waits=%lu bar_serials=%lu bar_catchups=%lu bar_polls=%lu bar_sleeps=%lu"
               " bar_errors=%lu",
               (unsigned long)bs.waits, (unsigned long)bs.serials, (unsigned long)bs.catchups,
               (unsigned long)bs.polls, (unsigned long)bs.sleeps, (unsigned long)berr);
    }
    printf("\n");
    fflush(stdout);
    struct node_result res = {acq, viol, ck, psum, csum, berr};
    harness_put_result(&res); /* after printing: node 0 prints the total last */
    free(ws);
    return 0;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [options]\n"
            "  -n N          nodes (default 4)\n"
            "  -t T          threads per node (default 2)\n"
            "  -l L          locks (default 4)\n"
            "  -i I          iterations per thread (default 100000)\n"
            "  -w W          data words per lock (default 16)\n"
            "  -d NS         max random delay in/out of CS, ns (default 200)\n"
            "  -a ALG        lamport|tournament|hybrid|server|fastsrv|ak|aksrv|reactive|bakery|pthread (default lamport)\n"
            "  -b BACKEND    coherent|cached-flush|uc|emu (default emu)\n"
            "  -L NS         injected device latency, ns (default 0)\n"
            "  -m            ablation: no local submutex\n"
            "  -M MODE       phase1|local|handoff (default phase1)\n"
            "  -K CAP        local/handoff: max consecutive local handoffs (default 64)\n"
            "  -G PLACE      handoff: announce before (default) | inside\n"
            "  -X PICK       handoff: pick_waiter adaptive (default) | scan\n"
            "                (server: adaptive = follow the grant's hint bit, scan = always read succ[])\n"
            "  --wait W      handoff, gate algorithms: own (own line, default) | owner (poll owner)\n"
            "  --ho LIST     handoff, gate algorithms: all (default; drops grant with --wait owner, skip with -G inside) | none | grant,clear,skip\n"
            "  -R LINES      server handoff: chain window, power of two (default 4N rounded up)\n"
            "  -O on|off     handoff: overlap release data writeback with its loads (default on)\n"
            "  -U LAYOUT     metadata layout: uniform (default) | split (scanned arrays in a\n"
            "                cached region; uc, emu)\n"
            "  -F MODE       ak: fair (default, our fairness variant) | always (as published)\n"
            "  -H            precise dirty-range hints on release\n"
            "  -p            pin threads to CPUs\n"
            "  --skip-wb     DEBUG: skip data writeback (emu must fail)\n"
            "  --skip-inv    DEBUG: skip data invalidate (emu must fail)\n"
            "  --skip-meta-wb / --skip-meta-inv\n"
            "                DEBUG: split layout: skip scan-region writeback / invalidate\n"
            "  --emu-word-wb emu split: write back only the stored word of a cached metadata\n"
            "                line (old model; default: the node's whole line, as hardware)\n"
            "  --debug-no-grant-wait  DEBUG: with --debug-grant-line, handoff --wait own without\n"
            "                --ho grant: clear the announce without waiting for a grant still on\n"
            "                its way (must FAIL on emu split with full-line writeback; design §5)\n"
            "  --debug-grant-line  DEBUG: handoff --wait own: the grant in word 1 of the waiter's\n"
            "                announce line (the old two-writer layout) instead of its own line\n"
            "  --emu-wb-tear NS  DEBUG: emu split: spin between the words of a cached metadata\n"
            "                line writeback (a torn line write; with --debug-grant-line, 2b must\n"
            "                FAIL by a lost grant: hang, caught by --timeout)\n"
            "  --react U:D[:W] -a reactive: to the tournament when >= U of the last 16 global\n"
            "                acquisitions met another node, back when <= D of the last 64, after >= W\n"
            "                acquisitions on the tournament (default\n"
            "                12:4:64+t128:75+b16+k32+l110+f16)\n"
            "                +tA:F (suffix): also up when, over A Lamport acquisitions, the mean\n"
            "                slow time (first retry or slow path to success) >= F%% of the lock's\n"
            "                tournament acquisition time (EWMA, measured in tournament mode)\n"
            "                +b[K] (suffix): double a node's tournament dwell when a Lamport epoch\n"
            "                ends in a switch up within K*W of its acquisitions (K 16, cap 16384)\n"
            "                +k[N] (suffix): the flat bakery as a third mode on locks with <= N\n"
            "                participants (N 16): Lamport <-> bakery <-> tournament\n"
            "                +l[F] (with +k): bakery <-> tournament when the mean acquisition time\n"
            "                over W acquisitions is >= F%% of the other mode's (F 110)\n"
            "                +f[N] (with +k): the bakery is the bottom mode (no Lamport) on locks\n"
            "                with <= N participants (N 8)\n"
            "  --debug-react BITS  reactive: 8 = switch on every acquisition (safe); with 8, UNSAFE\n"
            "                (must FAIL): 1 no new lock, 2 no mode re-check, 4 no INVALID release,\n"
            "                16 no slow-path re-check (with --lamport-delay), 128 no bakery-mode\n"
            "                check (+k); without 8: 256 bakery reads mode first (+k, --mode-delay)\n"
            "  --lamport-delay NS  DEBUG: Lamport spins between reading y == 0 and storing y\n"
            "  --mode-delay NS  DEBUG: reactive tournament acquirer spins before reading mode\n"
            "  --react-layout mode-first|xy-first  reactive lock block layout\n"
            "  --debug-bakery BITS  bakery, UNSAFE: 1 = no choosing store, 2 = ignore choosing,\n"
            "                4 = leaf-first tree release, 8 = classic wait clears j before our ticket\n"
            "  --bakery-arity K  bakery: tree of K-way nodes (0 = flat)\n"
            "  --bakery-poll pred|all  bakery wait: predecessor poll (default) or all blockers\n"
            "  --bakery-delay NS  DEBUG: bakery spins between reading tickets and publishing its own\n"
            "  --retain      tournament: prefix retention (design.md §4g g1) with a per-node sweeper\n"
            "  --retain-check acquire|release|none  where kept levels are checked for\n"
            "                waiters (default acquire)\n"
            "  --retain-poll US|off  sweeper poll period (10; 0 = yield; off = no sweeper: UNSAFE,\n"
            "                cross-lock deadlock, must hang with several locks)\n"
            "  --retain-lease US  sweeper drops kept levels this long after they were kept (1000)\n"
            "  --retain-max N  at most N locks with kept levels per node (0 = no limit)\n"
            "  --retain-probe P  learned keep height: first probe interval in releases\n"
            "                (16; 0 = always keep depth-1 levels)\n"
            "  --debug-retain BITS  retain, UNSAFE: 1 = sweeper drops without the submutex,\n"
            "                2 = release drops only the waiter's level (not contiguous)\n"
            "  --retain-delay NS  DEBUG: acquirer spins between reading its kept levels and climbing\n"
            "  --keep        -M local: keep the global lock at a release without a local waiter\n"
            "                (design.md §3.6); a per-node sweeper releases it on another node's\n"
            "                request (want line) or after the lease\n"
            "  --keep-poll US|off  sweeper poll period (1; 0 = yield; off = no sweeper: UNSAFE,\n"
            "                other nodes wait for a kept lock forever)\n"
            "  --keep-lease US  release a kept lock not acquired for this long (200)\n"
            "  --keep-holder on|off  the holder ends a run on another node's request (off)\n"
            "  --keep-pin sibling|none|cpus:LIST  sweeper next to a worker CPU (sibling; only with -p)\n"
            "  --keep-wait sleep|pause  sweeper between polls: nanosleep or pause spin (sleep)\n"
            "  --backoff-yield N  global waits: after 16 polls at the backoff cap, every N-th\n"
            "                     poll yields the CPU (8; 0 = never)\n"
            "  --keep-min-hits K  a run ended by a request with < K hits doubles the lock's\n"
            "                     keep backoff (8; 0 = never back off)\n"
            "  --debug-keep BITS  keep, UNSAFE: 1 = sweeper releases without the submutex,\n"
            "                2 = without the data writeback\n"
            "  --hot-probe   -a tournament: also read hot_mode (never set) in the root's entry check\n"
            "  --hot K       -a tournament --retain: hot-slot subtree, K slots (design.md §4g g2)\n"
            "  --hot-window US / --hot-lease US / --hot-admit cap|always  as ncl_bench\n"
            "  --debug-hot BITS  hot, UNSAFE: 1 = lease free without the submutex, 2 = claim\n"
            "                without the global lock, 4 = release R after the levels below,\n"
            "                8 = read hot_mode before C-top's flag and turn, 16 = clear\n"
            "                hot_mode without reading the slots\n"
            "  --hot-delay NS  DEBUG: spin in the --debug-hot windows\n"
            "  --cond ring|pc  condition variables on lock 0 (ncl/cond.h): ring = a token\n"
            "                passes through all threads in order (wait for your turn, broadcast);\n"
            "                pc = bounded queue, even nodes produce, odd nodes consume (N even)\n"
            "  --cond-poll US  polling waiter: sleep between polls after the spin phase (5)\n"
            "  --debug-cond BITS  cond, UNSAFE (must FAIL: hang, caught by --timeout): 1 =\n"
            "                snapshot after the release, 2 = signals stay on the node\n"
            "  --cond-delay NS  DEBUG: spin between a waiter's snapshot and its release\n"
            "                (with --debug-cond 1: between the release and the snapshot)\n"
            "  --barrier all|alt  barriers (ncl/barrier.h): all = every thread, every round;\n"
            "                alt = also barrier 1 with half the nodes, alternating (N even)\n"
            "  --debug-barrier BITS  barrier, UNSAFE (must FAIL): 1 = count arrivals of any\n"
            "                episode, 2 = no episode read at arrival (alt), 4 = node-local arrivals\n"
            "  --mix-algs    per-lock algorithms: even locks lamport, odd locks tournament\n"
            "  --grant-delay NS  DEBUG: 2b releaser spins between its owner and grant stores\n"
            "  --reset-delay NS  DEBUG: (d) spin after the reset check's door read and after its scan\n"
            "  --debug-unsafe-reopen  DEBUG: (d)/(e) fast winner probes one present[] slot\n"
            "                and reopens on a miss (the old -F hint; reset race, must FAIL\n"
            "                with --reset-delay)\n"
            "  --mem-node N  bind the shared regions (metadata, scan, data) to NUMA node N\n"
            "                and verify every page (uc: driver must be loaded with nid=N)\n"
            "  --cpus LIST   CPUs for pinned threads, e.g. 0-59,120-179 (default: this\n"
            "                process's affinity, e.g. from numactl --cpunodebind)\n"
            "  --wb MODE     writeback instruction: clflushopt (default) | clwb\n"
            "  --timeout S   the launcher kills the nodes and FAILs after S seconds (0 = none)\n"
            HARNESS_USAGE,
            argv0, argv0);
}

int main(int argc, char **argv)
{
    struct ncl_sys_cfg cfg = {
        .backend = NCL_BACKEND_EMU,
        .alg = NCL_ALG_LAMPORT,
        .mode = NCL_MODE_PHASE1,
        .handoff_opts = NCL_HO_DEFAULT,
        .check_announce = 1, /* the stress test checks the 2b announce invariant */
    };
    static struct option lopts[] = {
        {"mem-node", required_argument, 0, 1001},
        {"cpus", required_argument, 0, 1002},
        {"wb", required_argument, 0, 1003},
        {"wait", required_argument, 0, 1004},
        {"ho", required_argument, 0, 1005},
        {"skip-wb", no_argument, 0, 1},
        {"skip-inv", no_argument, 0, 2},
        {"skip-meta-wb", no_argument, 0, 3},
        {"skip-meta-inv", no_argument, 0, 4},
        {"timeout", required_argument, 0, 5},
        {"reset-delay", required_argument, 0, 6},
        {"debug-unsafe-reopen", no_argument, 0, 7},
        {"emu-word-wb", no_argument, 0, 8},
        {"debug-no-grant-wait", no_argument, 0, 9},
        {"grant-delay", required_argument, 0, 10},
        {"debug-grant-line", no_argument, 0, 37},
        {"emu-wb-tear", required_argument, 0, 38},
        {"mix-algs", no_argument, 0, 11},
        {"hot-probe", no_argument, 0, 30},
        {"hot", required_argument, 0, 31},
        {"hot-window", required_argument, 0, 32},
        {"hot-lease", required_argument, 0, 33},
        {"hot-admit", required_argument, 0, 34},
        {"debug-hot", required_argument, 0, 35},
        {"hot-delay", required_argument, 0, 36},
        {"react", required_argument, 0, 12},
        {"debug-react", required_argument, 0, 13},
        {"lamport-delay", required_argument, 0, 14},
        {"mode-delay", required_argument, 0, 15},
        {"react-layout", required_argument, 0, 16},
        {"debug-bakery", required_argument, 0, 17},
        {"bakery-delay", required_argument, 0, 18},
        {"bakery-poll", required_argument, 0, 19},
        {"bakery-arity", required_argument, 0, 20},
        {"retain", no_argument, 0, 22},
        {"retain-check", required_argument, 0, 23},
        {"retain-poll", required_argument, 0, 24},
        {"retain-lease", required_argument, 0, 25},
        {"retain-max", required_argument, 0, 26},
        {"debug-retain", required_argument, 0, 27},
        {"retain-delay", required_argument, 0, 28},
        {"retain-probe", required_argument, 0, 29},
        {"keep", no_argument, 0, 50},
        {"keep-poll", required_argument, 0, 51},
        {"keep-lease", required_argument, 0, 52},
        {"debug-keep", required_argument, 0, 53},
        {"keep-holder", required_argument, 0, 54},
        {"keep-pin", required_argument, 0, 55},
        {"keep-wait", required_argument, 0, 56},
        {"keep-min-hits", required_argument, 0, 57},
        {"backoff-yield", required_argument, 0, 1006},
        {"cond", required_argument, 0, 60},
        {"cond-poll", required_argument, 0, 61},
        {"debug-cond", required_argument, 0, 62},
        {"cond-delay", required_argument, 0, 63},
        {"barrier", required_argument, 0, 64},
        {"debug-barrier", required_argument, 0, 65},
        {"help", no_argument, 0, 'h'},
        HARNESS_LONGOPTS,
        {0, 0, 0, 0},
    };
    int c;
    int wait_set = 0;
    while ((c = getopt_long(argc, argv, "n:t:l:i:w:d:a:b:L:M:K:F:G:X:R:O:U:mHph", lopts, NULL)) != -1) {
        switch (c) {
        case 'n': nnodes = atoi(optarg); break;
        case 't': nthreads = atoi(optarg); break;
        case 'l': nlocks = atoi(optarg); break;
        case 'i': iters = atol(optarg); break;
        case 'w': nwords = atoi(optarg); break;
        case 'd': max_delay_ns = (unsigned)atoi(optarg); break;
        case 'a':
            if (ncl_alg_parse(optarg, &cfg.alg) < 0) { usage(argv[0]); return 2; }
            break;
        case 'b':
            if (ncl_backend_parse(optarg, &cfg.backend) < 0) { usage(argv[0]); return 2; }
            break;
        case 'L': cfg.dev_lat_ns = (uint32_t)atoi(optarg); break;
        case 'm': cfg.no_submutex = 1; break;
        case 'M':
            if (ncl_mode_parse(optarg, &cfg.mode) < 0) { usage(argv[0]); return 2; }
            break;
        case 'K': cfg.local_cap = atoi(optarg); break;
        case 'R': cfg.chain_lines = atoi(optarg); break;
        case 'O': ncl_wb_overlap = strcmp(optarg, "off") != 0; break;
        case 'G':
            if (!strcmp(optarg, "before"))
                cfg.announce_place = NCL_ANNOUNCE_BEFORE;
            else if (!strcmp(optarg, "inside"))
                cfg.announce_place = NCL_ANNOUNCE_INSIDE;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case 'X':
            if (!strcmp(optarg, "adaptive"))
                cfg.pick_policy = NCL_PICK_ADAPTIVE;
            else if (!strcmp(optarg, "scan"))
                cfg.pick_policy = NCL_PICK_SCAN;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case 'F':
            if (!strcmp(optarg, "fair"))
                ncl_fast_release = NCL_FASTREL_SCAN;
            else if (!strcmp(optarg, "always"))
                ncl_fast_release = NCL_FASTREL_ALWAYS;
            else {
                usage(argv[0]);
                return 2;
            }
            break;
        case 'H': precise = 1; break;
        case 'p': pin = 1; cfg.server_pin = 1; break;
        case 'U':
            if (!strcmp(optarg, "split"))
                cfg.meta_split = 1;
            else if (strcmp(optarg, "uniform")) {
                usage(argv[0]);
                return 2;
            }
            break;
        case 3: cfg.debug_skip_meta_wb = 1; break;
        case 4: cfg.debug_skip_meta_inv = 1; break;
        case 5: timeout_s = atoi(optarg); break;
        case 6: reset_delay_ns = (unsigned)atoi(optarg); break;
        case 7: ncl_fast_release = NCL_FASTREL_HINT; break;
        case 8: cfg.emu_word_wb = 1; break;
        case 9: cfg.debug_no_grant_wait = 1; break;
        case 10: grant_delay_ns = (unsigned)atoi(optarg); break;
        case 37: cfg.debug_grant_line = 1; break;
        case 38: cfg.emu_wb_tear_ns = (unsigned)atoi(optarg); break;
        case 11: cfg.alg_per_lock = 1; break;
        case 13: ncl_debug_react = atoi(optarg); break;
        case 14: lamport_delay_ns = (unsigned)atoi(optarg); break;
        case 15: mode_delay_ns = (unsigned)atoi(optarg); break;
        case 17: ncl_debug_bakery = atoi(optarg); break;
        case 18: bakery_delay_ns = (unsigned)atoi(optarg); break;
        case 20: ncl_bakery_arity = atoi(optarg); break;
        case 22: cfg.retain = 1; break;
        case 23: if (ncl_retain_opt("check", optarg) < 0) return 2; break;
        case 24: if (ncl_retain_opt("poll", optarg) < 0) return 2; break;
        case 25: if (ncl_retain_opt("lease", optarg) < 0) return 2; break;
        case 26: if (ncl_retain_opt("max", optarg) < 0) return 2; break;
        case 27: ncl_debug_retain = atoi(optarg); break;
        case 28: retain_delay_ns = (unsigned)atoi(optarg); break;
        case 29: if (ncl_retain_opt("probe", optarg) < 0) return 2; break;
        case 30: ncl_tour_hot_probe = 1; break;
        case 31: if (ncl_hot_opt(&cfg, "slots", optarg) < 0) return 2; break;
        case 32: if (ncl_hot_opt(&cfg, "window", optarg) < 0) return 2; break;
        case 33: if (ncl_hot_opt(&cfg, "lease", optarg) < 0) return 2; break;
        case 34: if (ncl_hot_opt(&cfg, "admit", optarg) < 0) return 2; break;
        case 35: if (ncl_hot_opt(&cfg, "debug", optarg) < 0) return 2; break;
        case 36: if (ncl_hot_opt(&cfg, "delay", optarg) < 0) return 2; break;
        case 50: cfg.keep = 1; break;
        case 51: if (ncl_keep_opt("poll", optarg) < 0) return 2; break;
        case 52: if (ncl_keep_opt("lease", optarg) < 0) return 2; break;
        case 53: if (ncl_keep_opt("debug", optarg) < 0) return 2; break;
        case 54: if (ncl_keep_opt("holder", optarg) < 0) return 2; break;
        case 55: if (ncl_keep_opt("pin", optarg) < 0) return 2; break;
        case 56: if (ncl_keep_opt("wait", optarg) < 0) return 2; break;
        case 57: if (ncl_keep_opt("min-hits", optarg) < 0) return 2; break;
        case 1006: ncl_backoff_yield_every = (unsigned)atoi(optarg); break;
        case 60:
            if (!strcmp(optarg, "ring")) cond_mode = COND_RING;
            else if (!strcmp(optarg, "pc")) cond_mode = COND_PC;
            else { fprintf(stderr, "--cond: ring|pc\n"); return 2; }
            break;
        case 61: if (ncl_cond_opt("poll", optarg) < 0) return 2; break;
        case 62: if (ncl_cond_opt("debug", optarg) < 0) return 2; break;
        case 63: cond_delay_ns = (unsigned)atoi(optarg); break;
        case 64:
            if (!strcmp(optarg, "all")) bar_mode = BAR_ALL;
            else if (!strcmp(optarg, "alt")) bar_mode = BAR_ALT;
            else { fprintf(stderr, "--barrier: all|alt\n"); return 2; }
            break;
        case 65: ncl_debug_barrier = atoi(optarg); break;

        case 19:
            if (!strcmp(optarg, "all")) ncl_bakery_poll_all = 1;
            else if (!strcmp(optarg, "pred")) ncl_bakery_poll_all = 0;
            else { usage(argv[0]); return 2; }
            break;
        case 16:
            if (!strcmp(optarg, "xy-first")) ncl_react_layout = 1;
            else if (!strcmp(optarg, "mode-first")) ncl_react_layout = 0;
            else { usage(argv[0]); return 2; }
            break;
        case 12:
            if (ncl_react_parse(optarg) < 0) {
                usage(argv[0]);
                return 2;
            }
            break;
        case 1001: cfg.mem_node = atoi(optarg) + 1; break;
        case 1002: if (ncl_cpus_set(optarg) < 0) return 2; break;
        case 1003:
            if (!strcmp(optarg, "clwb")) { if (ncl_wb_mode_set(NCL_WB_CLWB) < 0) return 2; }
            else if (strcmp(optarg, "clflushopt")) { usage(argv[0]); return 2; }
            break;
        case 1004:
            if (!strcmp(optarg, "own")) cfg.handoff_wait = NCL_WAIT_OWN;
            else if (!strcmp(optarg, "owner")) cfg.handoff_wait = NCL_WAIT_OWNER;
            else { fprintf(stderr, "--wait: owner|own\n"); return 2; }
            wait_set = 1;
            break;
        case 1005:
            if (ncl_ho_opts_parse(optarg, &cfg.handoff_opts) < 0) {
                fprintf(stderr, "--ho: none|all|grant,clear,skip\n");
                return 2;
            }
            break;
        case 1: cfg.debug_skip_data_wb = 1; break;
        case 2: cfg.debug_skip_data_inv = 1; break;
        default: {
            int h = harness_opt(c, optarg);
            if (h > 0)
                break;
            if (h == 0)
                usage(argv[0]);
            return c == 'h' ? 0 : 2;
        }
        }
    }
    if (harness_check(argc, argv, "ncl_stress") < 0)
        return 2;
    if (wait_set && (cfg.mode != NCL_MODE_HANDOFF || cfg.alg == NCL_ALG_SERVER)) {
        fprintf(stderr, "--wait applies to -M handoff with a gate algorithm (lamport, tournament, "
                        "hybrid, ak); the server chain already waits on its own slot\n");
        return 2;
    }
    if (nwords < 1 || nlocks < 1 || nthreads < 1) {
        usage(argv[0]);
        return 2;
    }
    if (cond_mode) {
        if (precise) {
            fprintf(stderr, "--cond: not with -H (a wait writes back the lock's whole range)\n");
            return 2;
        }
        if (cond_mode == COND_PC && nnodes % 2) {
            fprintf(stderr, "--cond pc: N must be even (as many producers as consumers)\n");
            return 2;
        }
        if (nwords < 2 + PC_SLOTS)
            nwords = 2 + PC_SLOTS;
        cfg.nconds = 2;
    }
    if (bar_mode) {
        if (cond_mode || precise) {
            fprintf(stderr, "--barrier: not with --cond or -H\n");
            return 2;
        }
        if (bar_mode == BAR_ALT && nnodes % 2) {
            fprintf(stderr, "--barrier alt: N must be even\n");
            return 2;
        }
        if (nlocks < 2)
            nlocks = 2;
        cfg.nbarriers = 2;
    }

    stride = (sizeof(struct lockdata) + (size_t)nwords * sizeof(uint64_t) + NCL_CACHELINE - 1) &
             ~(size_t)(NCL_CACHELINE - 1);
    cfg.nnodes = nnodes;
    cfg.threads_per_node = nthreads;
    if (!pin && ncl_keep_pin == 1)
        ncl_keep_pin = 0;
    cfg.nlocks = nlocks;
    cfg.data_size = stride * (size_t)nlocks;
    cfg.user_meta_lines = (size_t)nlocks;

    if (cfg.backend == NCL_BACKEND_UC && access(getenv("NCL_UC_DEV") ? getenv("NCL_UC_DEV")
                                                                      : "/dev/ncl_uc", F_OK)) {
        fprintf(stderr, "stress: uc backend requested but driver not loaded; skipping\n");
        return 77; /* ctest SKIP_RETURN_CODE */
    }
    if (harness.role == HR_QUERY)
        return harness_query(nnodes, cfg.backend, timeout_s);
    if (harness_open(&cfg, sizeof(struct node_result)) < 0)
        return 2;
    if (harness.role == HR_INIT) {
        printf("mem: %s\n", ncl_mem_describe());
        if (pin) {
            int srv = cfg.alg == NCL_ALG_SERVER || ncl_alg_fastsrv_like(cfg.alg);
            ncl_cpus_check(nnodes * nthreads + (srv ? nnodes : 0), nnodes, nthreads, 0, 0);
            printf("cpus: %s\n", ncl_cpus_describe());
        }
        for (int l = 0; l < nlocks; l++) {
            if (ncl_lock_set_data(l, (ncl_off_t)l * stride, stride) < 0)
                return 2;
            if (cfg.alg_per_lock &&
                ncl_lock_set_alg(l, l % 2 ? NCL_ALG_TOURNAMENT : NCL_ALG_LAMPORT) < 0)
                return 2;
            struct lockdata *d = ld(l);
            d->checksum = checksum(d);
        }
        ncl_sys_publish();
        printf("stress: alg=%s backend=%s mode=%s%s nodes=%d threads/node=%d participants=%d "
               "locks=%d iters/thread=%ld words=%d delay<=%uns lat=%uns%s%s%s%s%s%s%s\n",
               ncl_alg_name(cfg.alg), ncl_backend_name(cfg.backend), ncl_mode_name(cfg.mode),
               cfg.no_submutex ? "+no_submutex" : "", nnodes, nthreads, ncl_participants(),
               nlocks, iters, nwords, max_delay_ns, cfg.dev_lat_ns, precise ? " precise-hints" : "",
               cfg.debug_skip_data_wb ? " SKIP-WB" : "", cfg.debug_skip_data_inv ? " SKIP-INV" : "",
               cfg.debug_skip_meta_wb ? " SKIP-META-WB" : "",
               cfg.debug_skip_meta_inv ? " SKIP-META-INV" : "",
               cfg.emu_word_wb ? " EMU-WORD-WB" : "", cfg.debug_no_grant_wait ? " NO-GRANT-WAIT" : "");
        ncl_sys_destroy();
        return 0;
    }
    delay_cycles = ncl_ns_to_cycles(max_delay_ns);
    ncl_debug_reset_delay = ncl_ns_to_cycles(reset_delay_ns);
    ncl_debug_grant_delay = ncl_ns_to_cycles(grant_delay_ns);
    ncl_debug_lamport_delay = ncl_ns_to_cycles(lamport_delay_ns);
    ncl_debug_mode_delay = ncl_ns_to_cycles(mode_delay_ns);
    ncl_debug_bakery_delay = ncl_ns_to_cycles(bakery_delay_ns);
    ncl_debug_retain_delay = ncl_ns_to_cycles(retain_delay_ns);
    ncl_debug_cond_delay = ncl_ns_to_cycles(cond_delay_ns);

    int rc = node_main(harness.node);
    if (rc || harness.node != 0) {
        ncl_sys_destroy();
        return rc;
    }

    /* Node 0: gather the per-node results (all nodes are past ncl_node_detach,
     * so no more acquisitions) and check the final data. */
    uint64_t acq = 0, viol = 0, ck = 0, sum = 0, final_ck_bad = 0, psum = 0, csum = 0, berr = 0;
    for (int n = 0; n < nnodes; n++) {
        struct node_result r;
        harness_get_result(n, &r);
        berr += r.berr;
        acq += r.acq;
        viol += r.viol;
        ck += r.cksum_err;
        psum += r.psum;
        csum += r.csum;
    }
    for (int l = 0; l < nlocks; l++) {
        struct lockdata *d = ld(l);
        ncl_data_invalidate(d, stride);
        sum += d->counter;
        if (d->checksum != checksum(d))
            final_ck_bad++;
    }
    uint64_t expect = (uint64_t)nnodes * (uint64_t)nthreads * (uint64_t)iters;
    int bar_ok = 1;
    if (bar_mode) {
        if (bar_mode == BAR_ALT)
            expect += expect / 2;
        uint64_t s0 = ld(0)->words[0], s1 = bar_mode == BAR_ALT ? ld(1)->words[0] : 0;
        bar_ok = berr == 0 && s0 == (uint64_t)iters &&
                 s1 == (bar_mode == BAR_ALT ? (uint64_t)iters : 0);
        printf("barrier: episodes=%ld order_errors=%lu serials=%lu alt_serials=%lu%s\n", iters,
               (unsigned long)berr, (unsigned long)s0, (unsigned long)s1, bar_ok ? "" : " BAD");
    }
    int ok = viol == 0 && ck == 0 && final_ck_bad == 0 && sum == expect && acq == expect &&
             psum == csum && bar_ok;
    if (cond_mode == COND_PC)
        printf("pc: produced_sum=%016lx consumed_sum=%016lx%s\n", (unsigned long)psum,
               (unsigned long)csum, psum == csum ? "" : " MISMATCH");
    printf("total: expected=%lu acquired=%lu counter_sum=%lu mutex_violations=%lu "
           "checksum_errors=%lu final_bad_checksums=%lu -> %s\n",
           (unsigned long)expect, (unsigned long)acq, (unsigned long)sum, (unsigned long)viol,
           (unsigned long)ck, (unsigned long)final_ck_bad, ok ? "PASS" : "FAIL");
    ncl_sys_destroy();
    return ok ? 0 : 1;
}
