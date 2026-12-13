/*
 * Global ("base") mutual-exclusion algorithms over P participants indexed
 * 0..P-1 (design §4). They use only plain 8-byte loads/stores on hot metadata
 * plus explicit fences — no cross-node atomics.
 *
 *   (a) LAMPORT     Lamport's fast mutex.
 *   (b) TOURNAMENT  Binary tree of two-party Peterson locks.
 *   (d) HYBRID      Splitter (race/door + present[]) fast path, tournament slow
 *                   path, top two-party Peterson lock; splitter reset per
 *                   design §4d (Aspnes §18.5.2). NOT yet model-checked.
 *   (c) SERVER      Lock servers (src/server.c); no base-algorithm lines.
 *   (e) FASTSRV     Splitter fast path + lock-server slow path; the server
 *                   holds the top lock's SLOW side (src/server.c). NOT yet
 *                   model-checked.
 *   AK              Anderson & Kim's bounded fast-path mechanism (Distrib.
 *                   Comput. 14, 2001, Fig. 4) on the same tournament and top
 *                   Peterson lock as HYBRID: the fast path is reopened with
 *                   O(1) accesses (renaming via Y.indx, Name_Taken[],
 *                   Obstacle[]) instead of scanning present[]. NOT
 *                   model-checked. docs/hybrid.md, "Anderson-Kim fast path".
 *   AKSRV           (e) with AK's fast path instead of the splitter: the
 *                   home server runs AK's reset (statements 29-37) when its
 *                   queue drains, while still holding the top SLOW side;
 *                   grantees clear their own Obstacle (32). NOT model-checked.
 *   REACTIVE        Per-lock switch between LAMPORT and TOURNAMENT (design
 *                   §4f): both locks plus a `mode` word written only by a
 *                   holder. While the tournament is active, Lamport's y holds
 *                   INVALID, so a Lamport acquisition that succeeds needs no
 *                   `mode` check; a tournament acquisition re-reads `mode`.
 *                   A holder switches by also taking the other lock (or taking
 *                   over the INVALID Lamport lock) and writing `mode`. Switches
 *                   on the rate of cross-node contention
 *                   (ncl_base_stats.contended). NOT model-checked.
 *   BAKERY          Bakery with the choosing flag merged into the ticket
 *                   (design §4g, g3/g5): one single-writer word per seat,
 *                   slot = {choosing (bit 63), ticket}; ~4 rounds per node,
 *                   FCFS. Flat (one node over all P, default) or a k-ary
 *                   tree of such nodes (ncl_bakery_arity). Waiters poll only
 *                   their predecessor (g6). NOT model-checked.
 *   PTHREAD         Reference baseline, NOT a non-coherent algorithm: a
 *                   process-shared pthread_mutex_t (futex, i.e. coherent
 *                   cross-node atomics) in the lock's first metadata line.
 *                   Coherent backend and Phase 1 only (ncl_sys_create).
 *
 * Every variable is its own ncl_line_t. Each lock has two blocks of lines,
 * laid out by ncl_base_nlines()/ncl_base_nscan()/ncl_base_bind(): single
 * words in the meta region, the scanned arrays (Lamport b[], present[]) in
 * the scan region (ncl/mem.h).
 */
#ifndef NCL_BASE_H
#define NCL_BASE_H

#include "ncl/mem.h"

#include <pthread.h>
#include <sched.h>

typedef enum {
    NCL_ALG_LAMPORT = 0,
    NCL_ALG_TOURNAMENT = 1,
    NCL_ALG_HYBRID = 2,
    NCL_ALG_SERVER = 3,
    NCL_ALG_FASTSRV = 4,
    NCL_ALG_AK = 5,
    NCL_ALG_AKSRV = 6,
    NCL_ALG_PTHREAD = 7,
    NCL_ALG_REACTIVE = 8,
    NCL_ALG_BAKERY = 9,
} ncl_alg_t;

/* (e)-style: fast path + lock-server slow path holding the top SLOW side. */
static inline int ncl_alg_fastsrv_like(ncl_alg_t a) { return a == NCL_ALG_FASTSRV || a == NCL_ALG_AKSRV; }

/* Path taken by an acquisition (stats; for HYBRID/FASTSRV also needed at release). */
enum {
    NCL_PATH_LAMPORT_FAST = 0,
    NCL_PATH_LAMPORT_SLOW,     /* went through the b[] scan */
    NCL_PATH_TOURNAMENT,
    NCL_PATH_HYBRID_FAST,      /* also AK's fast path */
    NCL_PATH_HYBRID_SLOW,      /* also AK's SLOW 1 / SLOW 2 */
    NCL_PATH_SERVER,
    NCL_PATH_FASTSRV_FAST,     /* splitter winner, server not involved */
    NCL_PATH_FASTSRV_SLOW,     /* deflected: request/grant via the server */
    NCL_PATH_LOCAL_HANDOFF,    /* MODE_LOCAL/HANDOFF: submutex + global ownership passed in-node */
    NCL_PATH_GLOBAL_HANDOFF,   /* MODE_HANDOFF: owner field handed to this node by the releaser */
    NCL_PATH_PTHREAD,          /* PTHREAD baseline */
    NCL_PATH_BAKERY_FAST,      /* BAKERY: nobody blocked us after round 4 */
    NCL_PATH_BAKERY_WAIT,      /* BAKERY: waited on at least one other participant */
    NCL_PATH__COUNT,
};

extern const char *const ncl_path_names[NCL_PATH__COUNT];

/* Process-local view of one lock's base-algorithm state. */
/* REACTIVE, per node: this node's acquisition time per mode over all its locks
 * (tournament [1], bakery [2]; EWMA, ns, and log2 in 1/256 units): the reference
 * for locks that have not been in a mode yet. One per node: with several nodes in
 * one process (ncl_node_attach more than once) each node has its own. */
struct ncl_rx_node {
    _Atomic uint64_t ens[3];
    _Atomic uint64_t lens[3];
};

struct ncl_base {
    struct ncl_rx_node *rxn; /* REACTIVE: this node's struct ncl_rx_node (ncl_base_set_node) */
    ncl_alg_t alg;
    int P;             /* participants */
    int leaves;        /* tournament leaves: next power of two >= P */
    ncl_line_t *lam;   /* LAMPORT: [x, y] */
    ncl_line_t *lam_b; /* LAMPORT: b[0..P-1] (scan region) */
    ncl_line_t *split; /* HYBRID/FASTSRV: [race, door] */
    ncl_line_t *present; /* HYBRID/FASTSRV: present[0..npresent-1] (scan region) */
    int npresent;      /* P; FASTSRV P+1: slot P = home server's reset marker */
    ncl_line_t *tree;  /* TOURNAMENT/HYBRID: 3 lines per internal node */
    ncl_line_t *top;   /* HYBRID/FASTSRV: [flag[FAST], flag[SLOW], turn] */
    ncl_line_t *ak;    /* AK: [X, Y, Reset, Infast, Name_Taken[P], Obstacle[P]] */
    int ak_k;          /* AK, node-local, holder only: fast path's y.indx */
    int ak_slow2;      /* AK, node-local, holder only: slow path is SLOW 2 */
    pthread_mutex_t *mtx; /* PTHREAD: process-shared mutex in the lock's meta line */
    ncl_line_t *mode;  /* REACTIVE: 0 = LAMPORT, 1 = TOURNAMENT, 2 = BAKERY (ncl_react_bak;
                          written by a holder);
                          TOURNAMENT ncl_tour_hot_probe: hot_mode (never written) */
    int rx_guess;      /* REACTIVE, node-local: mode last seen */
    int rx_held;       /* REACTIVE, holder: bit 0 = Lamport held, bit 1 = tournament,
                          bit 2 = bakery */
    unsigned rx_dbg;   /* REACTIVE, holder: ncl_debug_react 8 switch counter */
    uint64_t rx_hist;  /* REACTIVE, holder: contended? per global acquisition (bit 0 = last) */
    unsigned rx_dwell; /* REACTIVE, holder, ncl_react_backoff: this node's tournament dwell
                          (0 = ncl_react_dwell) */
    unsigned rx_tn;    /* REACTIVE, holder, latency trigger: Lamport acquisitions in the window */
    uint64_t rx_tsum;  /* REACTIVE, holder, latency trigger: their slow time (ns) */
    uint64_t rx_ens[3]; /* REACTIVE, holder: acquisition time per mode (EWMA, ns; [1] =
                           tournament, [2] = bakery, [0] unused; 0 = not measured yet, use
                           the node's), timed with the latency trigger or ncl_react_bak_lat */
    uint64_t rx_lens[3]; /* REACTIVE, holder, ncl_react_bak_lat: log2 of the acquisition time
                            per mode (EWMA, 1/256 units: a geometric mean; 0 = none yet) */
    unsigned rx_ln;    /* REACTIVE, holder, ncl_react_bak_lat: acquisitions in the window */
    uint64_t rx_lsum;  /* REACTIVE, holder, ncl_react_bak_lat: sum of their log2 times (1/256) */
    unsigned rx_lkeep; /* REACTIVE, holder, ncl_react_reprobe: +l windows in a row that kept
                          the mode */
    unsigned rx_lgap;  /* REACTIVE, holder, ncl_react_reprobe: the lock's re-probe gap
                          (windows) as last read from word 1 of `mode` (0 = not read:
                          ncl_react_reprobe) */
    int rx_lprobe;     /* REACTIVE, holder, ncl_react_reprobe: in a re-probe: 1 = its short
                          first window not yet evaluated, 2 = the confirming full window */
    unsigned rx_n;     /* REACTIVE, holder: global acquisitions in the current mode */
    uint64_t rx_seen;  /* REACTIVE with g1/g2 (ncl_retain): `mode` as read in the entry check
                          that admitted this tournament acquisition (C's top, or R) */
    int rx_lastm;      /* REACTIVE, holder: mode at this node's previous global acquisition */
    int rx_inval;      /* REACTIVE, holder: switched to the tournament, so release the
                          Lamport lock as INVALID */
    ncl_line_t *bak;   /* BAKERY: tree slots, level by level (scan region); REACTIVE
                          (ncl_react_bak): the flat bakery's P slots, after Lamport's b[] */
    int bak_k;         /* BAKERY: arity (P: one flat node) */
    int bak_levels;    /* BAKERY: tree levels (1: flat) */
    int bak_cnt[32];   /* BAKERY: entities (= seats) at each level; level 0 = P */
    /* TOURNAMENT with prefix retention (ncl_retain, design §4g g1), node-local.
     * Read and written only by the holder of the lock's node-local submutex (the
     * sweeper reads them unlocked, but acts only after taking it). */
    _Atomic int kept_levels;     /* levels 1..kept_levels (leaf side) still held */
    _Atomic uint64_t kept_since; /* CLOCK_MONOTONIC ns when they were kept (lease) */
    int keep_cap;                /* learned keep height: keep at most this many levels */
    int keep_run;                /* global releases since the cap last changed */
    int keep_need;               /* releases before the next probe (0 = not set up) */
    int keep_probing;            /* the cap was raised and has not been lowered since */
    /* TOURNAMENT with a hot-slot subtree (ncl_hot_k, design §4g g2). Shared lines:
     * [hot_mode][hot_owner[k]][R: flag0 (hot), flag1 (cold), turn][H: 3 per node][tree]. */
    ncl_line_t *hot_mode;        /* 1: cold nodes climb R; written only by a lock holder */
    ncl_line_t *hot_owner;       /* hot_owner[s]: 0 = free, else owner + 1 */
    ncl_line_t *hot_r;           /* R */
    ncl_line_t *hot_tree;        /* H, heap-numbered nodes 1..k-1, leaves k..2k-1 */
    /* Node-local, under the submutex (my_slot and hot_last_ns are read unlocked by the
     * lease scan in src/lock.c, which acts only after try-locking the submutex). */
    _Atomic int my_slot;         /* -1: none */
    _Atomic uint64_t hot_last;   /* ncl_cycles() of this node's last global acquisition */
    int hot_streak;              /* consecutive acquisitions within the window (admission) */
    int hot_path;                /* NCL_HOT_PATH_* of the acquisition holding the lock */
    int hot_slot_acq;            /* HOT path: the slot that acquisition climbed from */
    int hot_mode_seen;           /* hot_mode read at C's top (cold paths) */
    int hot_rwaited;             /* R's entry check had to wait */
    int hot_at_r;                /* cold path through R: a hot node was at R (admission) */
    int hot_eligible;            /* global releases left of a passed g1-cap test */
    int hot_rcold;               /* hot path: R's turn showed a cold entrant since the last
                                    hot one (read in H's first entry check) */
    unsigned hot_hist;           /* hot acquisitions: bit set = hot_rcold (last 16) */
    int hot_nhist;               /* hot acquisitions since the slot was claimed */
    int hot_clear_cnt;           /* cold-through-R acquisitions with no hot node at R (a
                                    clear check runs at each) */
    int hot_clear_hint;          /* this node freed a slot: run the clear check at once */
    int hot_keep0;               /* this release claimed a slot: keep no levels of C */
    int hot_adm_skip;            /* admissible releases to skip after a free (not when
                                    joining a hot node met at R) */
    int hot_adm_backoff;         /* next skip length (doubles, <= NCL_HOT_BACKOFF_MAX) */
    int hot_full_skip;           /* admissible releases to skip after a full table */
    int hot_full_backoff;        /* its next length (reset by a successful claim) */
    int hot_crowd;               /* last eviction found the table full: no join bypass */
    int hot_since_free;          /* hot acquisitions since a free slot was last seen (<= 16) */
    int reset_hint;    /* node-local: present[] index last seen set by a reset
                          check (-1 = none); written only by the lock holder
                          (or, for FASTSRV, the server) */
};

/* All fields are uint64_t counters (merged generically by ncl_base_stats_add).
 * AK reuses the split_* counters: fail_closed = SLOW 1 (Y not free), fail_lost
 * = SLOW 2 (deflected after closing Y), resets = fast path reopened,
 * reset_skips = reopen blocked (Name_Taken/Obstacle set), scan_loads = loads
 * in reopen checks. */
struct ncl_base_stats {
    uint64_t lamport_retries;     /* Lamport `goto start` taken */
    uint64_t split_fail_closed;   /* splitter "right": door already CLOSED */
    uint64_t split_fail_lost;     /* splitter "down": race overwritten */
    uint64_t split_resets;        /* door reopened by a slow-path releaser */
    uint64_t split_reset_skips;   /* door CLOSED but some present[j] set */
    uint64_t split_scan_loads;    /* present[] loads in reset checks (after the fence) */
    uint64_t split_precheck_skips; /* reset checks skipped by the unfenced pre-check */
    uint64_t split_fast_keep_closed; /* fast winner left door CLOSED: others present */
    uint64_t contended;   /* Lamport slow path or retry, tournament level waited on:
                             another node competed (always counted: REACTIVE uses it) */
    uint64_t retried;     /* Lamport retries (always counted: REACTIVE's rate trigger) */
    uint64_t react_up;    /* REACTIVE: switched Lamport -> tournament */
    uint64_t react_down;  /* REACTIVE: switched tournament -> Lamport */
    uint64_t react_stale; /* REACTIVE: acquired the wrong mode's lock, retried */
    uint64_t react_slow_mode_reads; /* REACTIVE: mode re-reads after a Lamport slow-path success */
    uint64_t react_slow_ns;   /* REACTIVE latency trigger: Lamport time from first contention to return */
    uint64_t react_lam_acqs;  /* REACTIVE latency trigger: Lamport-mode global acquisitions */
    uint64_t react_tour_ns;   /* REACTIVE latency trigger: acquisition time in the mode above
                                 Lamport (the tournament; with +k the bakery) */
    uint64_t react_tour_acqs; /* REACTIVE latency trigger: ...acquisitions timed */
    uint64_t react_t_ns;      /* REACTIVE: tournament-mode acquisition time */
    uint64_t react_t_acqs;    /* REACTIVE: tournament-mode acquisitions timed */
    uint64_t react_bak_ns;    /* REACTIVE: bakery-mode acquisition time */
    uint64_t react_bak_acqs;  /* REACTIVE: bakery-mode acquisitions timed */
    uint64_t react_l_evals;   /* REACTIVE +l: windows compared against the other mode's time */
    uint64_t react_l_to_bak;  /* REACTIVE +l: switches tournament -> bakery */
    uint64_t react_l_to_tour; /* REACTIVE +l: switches bakery -> tournament */
    uint64_t react_l_reprobes; /* REACTIVE +e: switches to the other mode to re-measure it */
    uint64_t react_l_lost;     /* REACTIVE +e: re-probes whose mode lost (the lock's gap doubled) */
    uint64_t react_probe_up;  /* REACTIVE: bakery -> tournament on the contention count (no +l
                                 reference for the tournament yet, or without +l) */
    uint64_t react_mode_acqs[3]; /* REACTIVE: global acquisitions completed per mode
                                    (Lamport, tournament, bakery) */
    uint64_t bak_choosing_seen; /* BAKERY: a blocker was in its doorway (choosing) when read */
    uint64_t bak_pred_polls;    /* BAKERY: loads of the predecessor's slot while waiting */
    uint64_t bak_rescans;       /* BAKERY: batched re-reads of the remaining blockers */
    uint64_t bak_classic_drops; /* BAKERY classic wait: blockers dropped while choosing */
    uint64_t ret_hits;          /* TOURNAMENT retain: acquisitions starting above the leaf */
    uint64_t ret_levels_skipped; /* ...levels not climbed */
    uint64_t ret_acq_drops;     /* acquire check found a waiter on a kept level */
    uint64_t ret_rel_drops;     /* release check found a waiter on a level it would keep */
    uint64_t ret_cap_skips;     /* release kept nothing: ncl_retain_max locks already kept */
    uint64_t ret_sweep_drops;   /* sweeper dropped for a waiter */
    uint64_t ret_lease_drops;   /* sweeper dropped on lease expiry */
    uint64_t ret_sweep_busy;    /* sweeper's try-lock of the submutex failed */
    uint64_t ret_sweep_polls;   /* sweeper polls that found kept levels to check */
    uint64_t ret_policy_skips;  /* release kept nothing, no release check: learned cap is 0 */
    uint64_t ret_cap_lowers;    /* a waiter found on a kept (or to-be-kept) level lowered the cap */
    uint64_t ret_cap_raises;    /* probes: the cap raised by one level */
    uint64_t hot_mode_set;      /* TOURNAMENT ncl_tour_hot_probe: hot_mode read nonzero (never) */
    uint64_t hot_acqs;          /* g2: acquisitions through H (hot path) */
    uint64_t hot_r_acqs;        /* g2: cold acquisitions through R (hot_mode set) */
    uint64_t hot_r_waits;       /* g2: acquisitions (either side) that waited at R */
    uint64_t hot_claims;        /* g2: slots claimed */
    uint64_t hot_full;          /* g2: admission found no free slot */
    uint64_t hot_free_fair;     /* g2: slots freed by the cold-share trigger */
    uint64_t hot_free_lease;    /* g2: slots freed by the piggybacked lease */
    uint64_t hot_mode_sets;     /* g2: hot_mode set by a claimer */
    uint64_t hot_mode_clears;   /* g2: hot_mode cleared (every slot free) */
    uint64_t hot_clear_checks;  /* g2: slot-table reads by the clear check */
    uint64_t keep_keeps;        /* keep: global releases deferred (the node kept the lock) */
    uint64_t keep_hits;         /* keep: acquisitions served from a kept lock */
    uint64_t keep_skips;        /* keep: releases not kept, the lock's backoff */
    uint64_t keep_full;         /* keep: releases not kept, the node's kept set full */
    uint64_t keep_want_revokes; /* keep: deferred releases done by the sweeper for a request */
    uint64_t keep_lease_revokes; /* keep: ...on lease expiry */
    uint64_t keep_forced;       /* keep: the sweeper found the submutex busy; the next release departed */
    uint64_t keep_idle;         /* keep: runs that kept but served no acquisition */
    uint64_t keep_polls;        /* keep: sweeper batch reads of want lines */
    uint64_t keep_announces;    /* keep: want stores (a global acquisition starting, sweeper refresh) */
    uint64_t keep_holder_ends;  /* keep: releases that departed because the holder saw another node's want */
};

#define NCL_BASE_STATS_N (sizeof(struct ncl_base_stats) / sizeof(uint64_t))
static inline void ncl_base_stats_add(struct ncl_base_stats *d, const struct ncl_base_stats *s)
{
    uint64_t *dp = (uint64_t *)d;
    const uint64_t *sp = (const uint64_t *)s;
    for (size_t k = 0; k < NCL_BASE_STATS_N; k++)
        dp[k] += sp[k];
}

size_t ncl_base_nlines(ncl_alg_t alg, int P); /* meta-region lines per lock */
size_t ncl_base_nscan(ncl_alg_t alg, int P);  /* scan-region lines per lock */
void ncl_base_bind(struct ncl_base *b, ncl_alg_t alg, int P, ncl_line_t *lines,
                   ncl_line_t *scan);
/* After ncl_base_bind: the node-wide reactive state of the node this copy belongs
 * to (default: one shared by the whole process). */
static inline void ncl_base_set_node(struct ncl_base *b, struct ncl_rx_node *rxn) { b->rxn = rxn; }
/* Creator only, after the region is mapped and before any node attaches:
 * initial state that is not all-zero (PTHREAD: pthread_mutex_init with
 * PTHREAD_PROCESS_SHARED). Returns 0 or -1. */
int ncl_base_init_shared(ncl_alg_t alg, ncl_line_t *lines);
/* Debugging (the interposer's SIGUSR1 dump): the lock's shared state as text into
 * buf[len] (non-zero words only: reactive mode, Lamport x / y / b[], bakery slots,
 * tournament flags and turns). Reads with the backend's loads; not async-signal-safe. */
int ncl_base_debug(struct ncl_base *b, char *buf, int len);
/* REACTIVE, creator only, before any node attaches: start the lock in mode
 * (0 = Lamport, 1 = tournament: mode word 1 and Lamport's y = INVALID, the
 * state a switch leaves). */
void ncl_base_reactive_set_mode(ncl_line_t *lines, int P, int mode);

/* LAMPORT/TOURNAMENT/HYBRID/AK/REACTIVE/BAKERY/PTHREAD only. Acquire as participant i; returns the
 * NCL_PATH_* taken. Release with the value ncl_base_lock returned. */
int ncl_base_lock(struct ncl_base *b, int i, struct ncl_base_stats *st);
void ncl_base_unlock(struct ncl_base *b, int i, int path, struct ncl_base_stats *st);

/* ---- primitives shared by HYBRID and FASTSRV ----------------------------- */

enum { NCL_SIDE_FAST = 0, NCL_SIDE_SLOW = 1 };

/* present[i] = 1, then run the splitter. Returns 1 on "stop" (at most one
 * winner), 0 if deflected. present[i] stays set either way; the caller
 * clears it at release. */
int ncl_splitter_enter(struct ncl_base *b, int i, struct ncl_base_stats *st);
/* door = OPEN (the design's unconditional fast-winner reset; kept for reference). */
void ncl_splitter_open(struct ncl_base *b);
/* Fast-path winner i at release: reopen the door only if no other node is
 * present (SCAN, default). Otherwise leave it CLOSED; the last slow-path
 * releaser reopens it via ncl_splitter_reset_if_quiet. This rule is needed
 * for SAFETY, not only fairness: the reset check is check-then-act (door read,
 * present[] scan, door store), and a reopen during it lets a new winner in
 * before its stale door = OPEN admits a second one. While a slow releaser
 * runs that check its own present[] is set, so the strict scan never reopens
 * then (docs/hybrid.md, "Reset race"). */
void ncl_splitter_open_unless_others(struct ncl_base *b, int i, struct ncl_base_stats *st);
/* How the fast winner's release decides (global, set before nodes start):
 * SCAN (default) = every other present[], up to N-1 loads: the only safe
 * choice for HYBRID/FASTSRV. HINT = probe one remembered slot and reopen on a
 * miss: UNSAFE (reset race above), reachable only through the stress test's
 * --debug-unsafe-reopen, to show the race is detected. ALWAYS = unconditional
 * reopen: for AK only (AK as published; rejected for HYBRID/FASTSRV). For AK,
 * SCAN means our fairness variant (reopen only if the top lock's SLOW flag is
 * clear; every slow-path releaser runs the reset, statements 29-37). */
enum { NCL_FASTREL_SCAN = 0, NCL_FASTREL_HINT = 1, NCL_FASTREL_ALWAYS = 2 };
extern int ncl_fast_release;
/* DEBUG: spin this many TSC cycles after the reset check's door read and again
 * after its present[] scan, before the door = OPEN store (widens the window of the stale-door race; stress
 * --reset-delay). 0 = off. */
extern uint64_t ncl_debug_reset_delay;
/* Reopen the door iff it is CLOSED and every present[j] (j != skip) is 0.
 * skip = -1 checks everyone. First an unfenced pre-check of one likely-set
 * present[] slot: if it is set, give up immediately (skipping a reset is
 * always safe). Otherwise run the full fenced check, which re-reads every
 * slot. */
void ncl_splitter_reset_if_quiet(struct ncl_base *b, int skip, struct ncl_base_stats *st);
void ncl_present_clear(struct ncl_base *b, int i);

/* AKSRV pieces (src/server.c). try_fast: statements 1-11 (returns 1 holding the
 * top FAST side) or deflected (0; remembers SLOW 1/2 node-locally).
 * fast_release: 13-20 (fair rule unless -F always). slow_release: the
 * grantee's statement 32, before its REL. server_reset: 29-31, 33-37 by the
 * home server, holding the SLOW side. */
int ncl_aksrv_try_fast(struct ncl_base *b, int i, struct ncl_base_stats *st);
void ncl_aksrv_fast_release(struct ncl_base *b, int i, struct ncl_base_stats *st);
void ncl_aksrv_slow_release(struct ncl_base *b, int i);
void ncl_aksrv_server_reset(struct ncl_base *b, struct ncl_base_stats *st);
/* FASTSRV server: the reset check above with the server visible in
 * present[P] for its duration, so a fast winner's full scan never reopens
 * during it (the same protection a slow node's own present[i] gives in
 * HYBRID). */
void ncl_splitter_server_reset(struct ncl_base *b, struct ncl_base_stats *st);

/* Top two-party Peterson lock, split so a polling server can run it. */
void ncl_top_announce(struct ncl_base *b, int side); /* flag[side]=1; turn=side; fence */
int ncl_top_may_enter(struct ncl_base *b, int side); /* !(flag[other] && turn == side) */
void ncl_top_lock(struct ncl_base *b, int side);     /* announce + wait */
void ncl_top_unlock(struct ncl_base *b, int side);   /* flag[side]=0 */
int ncl_top_other_flag(struct ncl_base *b, int side); /* flag[1-side] (one load) */

const char *ncl_alg_name(ncl_alg_t a);
int ncl_alg_parse(const char *s, ncl_alg_t *out);

/* REACTIVE switch thresholds (set in every process), per lock and node, over
 * this node's global acquisitions of the lock: to the tournament when at least
 * ncl_react_up of the last 16 met another node (<= 16); back to Lamport when
 * at most ncl_react_down of the last 64 did (<= 64), after at least
 * ncl_react_dwell acquisitions in tournament mode (>= 64). Default 12:4:64+t128:75+b16+k32+l110+f16
 * (with the latency trigger and backoff below); a --react string sets every part,
 * so "12:4:64" alone turns both off.
 * Removed after measurement (docs/cxl_results.md, 2026-12-01 22:18 / 22:48): a
 * cost-weighted up rule (prefix "c": each Lamport acquisition weighted by its retries +
 * slow path; fixed 32x2 L=16-64 but over-promoted cold locks) and a retry-rate trigger
 * ("+rA:T[n]"; did not fix the oscillating cells, the down-switch backoff below did). */
extern unsigned ncl_react_up, ncl_react_down, ncl_react_dwell;
/* Down-switch backoff (suffix "+b[K]", K default 16): per lock, each node keeps its own
 * tournament dwell. When it sees a Lamport epoch end in a switch up after fewer than
 * K x ncl_react_dwell of its own acquisitions in it, it doubles the dwell (up to
 * NCL_REACT_DWELL_MAX); after a longer Lamport epoch it resets it. (On the CXL host the
 * oscillating locks spend ~100-250 of a node's acquisitions per Lamport epoch.) Reason (docs/cxl_results.md,
 * 2026-12-01 22:48): at 32 nodes, locks that look uncontended on the tournament collapse
 * on Lamport, and the lock oscillates (300-1500 switches per second); tournament-mode
 * contention does not predict Lamport's. */
extern int ncl_react_backoff; /* K; 0 = off */
/* Latency trigger (suffix "+tA:F", e.g. "12:4:64+t128:75+b16"), a third up trigger: over
 * tumbling windows of A Lamport-mode acquisitions (16..4096), a node sums its Lamport
 * slow time (from the first contention seen, a retry or the slow path, to the return;
 * uncontended acquisitions are not timed) and switches up as soon as the sum reaches
 * A x F% (F 1..1000) of the lock's tournament acquisition time (a window mean >= F%), an EWMA this node keeps
 * whenever it acquires the lock in tournament mode (falling back to the node's EWMA
 * over all locks; no trigger before any tournament acquisition was timed). Reason
 * (docs/cxl_results.md, 2026-12-01 23:43): at 32x2 L=64 Lamport takes the fast path on
 * 92% of acquisitions (median 2.4 us) but its retries cost ~110-165 us each, mean 26-51 us
 * vs the tournament's 8.5 us; at L=256 the retry rate is similar (0.16 vs 0.22) but a retry
 * costs ~10 us, mean 4.2 us. Neither the bit count nor the retry rate separates the two;
 * the time does. Timing only (no protocol change); reactive remains not model-checked. */
extern unsigned ncl_react_lat_win, ncl_react_lat_pct; /* 0: no latency trigger */
/* Bakery as a third mode (suffix "+k[N]", N 2..NCL_MAX_PARTICIPANTS, default 16): on locks
 * with at most N participants the modes form a ladder Lamport (0) <-> bakery (2) <->
 * tournament (1). Lamport's up triggers go to the bakery; in bakery mode the bit-count up
 * rule (>= ncl_react_up of the last 16 waited for another node) goes to the tournament and
 * the down rule (dwell, <= ncl_react_down of the last 64) to Lamport; the tournament's down
 * rule goes to the bakery. The latency trigger's reference is then the bakery's acquisition
 * time. Reason (docs/cxl_results.md, bakery, bkhost): the flat bakery beats both Lamport and
 * the tournament at moderate lock counts up to 16 nodes, and at 4 nodes at 16-256 locks.
 * Its slots are P more scan-region lines per lock. A bakery acquisition reads `mode` last
 * in the batch that admits it (design.md §4f). NOT model-checked. */
extern int ncl_react_bak; /* N; 0 = off (two modes); default 16 */
/* With ncl_react_bak, suffix "+l[F]" (F 101..1000, default 110): bakery <-> tournament on
 * time instead of contention. Every W = ncl_react_dwell of the node's acquisitions in
 * either mode, switch to the other when their geometric mean acquisition time is >= F% of
 * the other mode's (EWMA of log2, kept while in it; the node's over all locks if this lock
 * has none). Geometric: in 2a a waiter's time includes whole cohorts of other nodes, a
 * heavy tail that made arithmetic means flip at F = 110 (dev box, 4x2 L=16). With
 * no tournament reference yet, the bakery's bit-count up rule stays (a probe). The
 * tournament's cold rule and the bakery's down rule to Lamport stay. Reason
 * (docs/cxl_results.md, react3): the bakery handles contention well at <= 16 nodes (it
 * beats the contended tournament at 4x3/8x3 L=16), so the contention bit bounces locks
 * between the two. Timing only; NOT model-checked. */
extern unsigned ncl_react_bak_lat; /* F; 0 = off; default 110 */
/* With +l, suffix "+e[G]" (G 1..1024, default 8): re-probe. +l compares against the other
 * mode's time as measured when the lock was last in it, and a lock that left the bakery on a
 * bad burst never measured it again (CXL domp1 2026-12-03 23:47: bakery mean 70-150 us from
 * the few acquisitions before a switch, 4.6 us when re-measured; the flat bakery 1.4-1.9x
 * faster). After G +l windows in a row that kept the mode, a node switches to the other
 * mode and forgets this lock's time for it, so the next window measures it afresh. A
 * re-probe that switches back after its first 16 acquisitions, or after the full window
 * that follows (or that another node ends first), lost: the lock's gap doubles (up to 1024
 * windows); one that keeps the mode through both won: the gap halves (down to G). The gap is per lock, not per node: its exponent is word 1 of the `mode` line,
 * written only by the lock's holder, re-read by a node when its own count reaches its last
 * view of the gap, and a mode change resets every node's count (robust 2026-12-05: with
 * per-node gaps, 16 nodes each probing at G = 8 kept tournament-best locks 8-12% of the
 * time in the bakery, up to 25% slower). Timing only; NOT model-checked. */
extern unsigned ncl_react_reprobe; /* G; 0 = off */
/* "+eG:M" (M 50..1000): while a re-probe is judged, it is lost unless the probed mode's
 * geometric-mean acquisition time is below M% of the old mode's (M = 90: at least 10%
 * faster); without :M (0) the +l threshold F applies, so a probed mode up to F-100% slower
 * stays. Timing only; NOT model-checked. */
extern unsigned ncl_react_probe_pct;
/* With ncl_react_bak, suffix "+f[N]" (N 2..ncl_react_bak, default 8): on locks with <= N
 * participants the bakery is the bottom mode: a Lamport-mode acquisition switches to the
 * bakery at once, and the bakery never switches down to Lamport (ladder bakery <->
 * tournament). Reason (react3, bkhost): at 4-8 nodes the bakery beats uncontended Lamport by
 * 1.08-1.25x; at 16 nodes Lamport wins. Uses the existing switch path; NOT model-checked. */
extern int ncl_react_bak_floor; /* N; 0 = off; default 8 */
#define NCL_REACT_DWELL_MAX 16384u
extern int ncl_react_off; /* 1: never switch (modes stay as initialized) */
/* REACTIVE metadata block layout (set before ncl_sys_create): 1 (default) =
 * [x][y][mode][tree] (Lamport's x, y at the offsets of a plain Lamport block),
 * 0 = [mode][x][y][tree]. */
extern int ncl_react_layout;
/* "U:D[:W][+tA:F][+b[K]][+k[N]][+l[F]][+f[N]]" -> ncl_react_up/down/dwell (W default 64),
 * the latency trigger, the down-switch backoff and the bakery mode, or "off"; 0 or
 * -1 (bad). */
int ncl_react_parse(const char *s);
/* The current setting in ncl_react_parse's syntax ("off", "12:4:64+b16"). */
const char *ncl_react_describe(char *buf, size_t n);
/* DEBUG bits (ncl_stress --debug-react): 1 = switch to the tournament without
 * taking it, 2 = no `mode` re-read after a tournament acquisition, 4 = release
 * the Lamport lock normally (not INVALID) on a switch to the tournament: each
 * UNSAFE (must FAIL with 8); 8 = switch on every global acquisition (safe,
 * maximal switching for stress tests); 16 = no mode re-check after a Lamport
 * slow-path success (UNSAFE with 8 and ncl_debug_lamport_delay); 32 = load
 * `mode` before (not after) the root's flag and turn (UNSAFE with 8); 64 = with
 * g1/g2 (ncl_retain), load `mode` before the climb (UNSAFE with --mode-delay); 128 = a
 * bakery-mode acquisition does not check `mode` (UNSAFE with 8 and +k); 256 = it reads
 * `mode` before its slots (UNSAFE with +k and --mode-delay). With +k, 8
 * alternates between the two other modes. */
extern int ncl_debug_react;
/* DEBUG (ncl_stress --lamport-delay): cycles Lamport spins between reading
 * y == 0 and storing y (widens the late-y-store window, src/base.c).
 * ncl_debug_mode_delay (--mode-delay): cycles a REACTIVE tournament acquirer
 * spins between acquiring and reading `mode`. Bit 16 of
 * ncl_debug_react skips the slow-path mode re-check that handles it (UNSAFE). */
extern uint64_t ncl_debug_lamport_delay, ncl_debug_mode_delay;

/* DEBUG bits (ncl_stress --debug-bakery), each UNSAFE: 1 = skip the choosing
 * store (round 1), 2 = ignore choosing in the wait, 4 = tree: release leaf to
 * root (a lower node's next winner writes a seat still held above). ncl_debug_bakery_delay
 * (--bakery-delay): cycles spun between reading the tickets (round 2) and
 * publishing ours (round 3), which widens the doorway, and between the levels
 * of a tree release. */
/* (bit 8: also treat j as seen not choosing from the round-2 read, made before
 * our ticket was visible.) */
extern int ncl_debug_bakery;
extern uint64_t ncl_debug_bakery_delay;
/* BAKERY wait (ncl_bench/ncl_stress --bakery-poll): 0 = poll the predecessor
 * (default, design §4g g6), 1 = re-read every remaining blocker on each poll
 * (ablation). */
extern int ncl_bakery_poll_all;
/* BAKERY tree arity (design §4g, g5): 0 (default) or >= P = one flat node over
 * all P participants; 2 <= k < P = a tree of k-way merged-bakery nodes (each
 * as wide as its existing children), climbed leaf to root, released root to
 * leaf. Fixes the scan-region layout: set before ncl_sys_create and keep it
 * the same in every process. */
extern int ncl_bakery_arity;

/* ---- TOURNAMENT prefix retention (design §4g g1; NOT model-checked) --------
 * With ncl_retain set (from cfg.retain at ncl_node_attach), a TOURNAMENT lock's
 * global release clears the root and then only the levels down to the lowest
 * one with a waiter, keeping a contiguous leaf-side prefix 1..kept_levels; the
 * next acquisition by this node starts above it. Every access to kept_levels
 * and to this node's flags in the tree is made holding the lock's node-local
 * submutex: workers do, and the node's sweeper (src/lock.c) try-locks it before
 * it drops anything. Waiters on kept levels are found by the release check, the
 * acquire check (in the batch the first climbed level reads anyway) and the
 * sweeper. */
extern int ncl_retain;
enum { NCL_RETAIN_CHECK_ACQUIRE = 1, NCL_RETAIN_CHECK_RELEASE = 2 };
extern int ncl_retain_check; /* NCL_RETAIN_CHECK_* bits (default acquire) */
extern int ncl_retain_max;   /* at most this many locks kept per node (0 = no limit) */
/* Learned keep height (0 = always keep depth - 1 levels): per lock, node-local,
 * a cap on the levels a release keeps, starting at depth - 1. A waiter found on
 * level w by the release check, the acquire check or the sweeper lowers the cap
 * to w - 1 and doubles the probe interval (up to NCL_RETAIN_PROBE_MAX global
 * releases); after that many releases without a lowering the cap rises by one
 * level (a probe), and a probe that survives a whole interval halves it again
 * (down to ncl_retain_probe). A cap of 0 keeps nothing and skips the release
 * check. Without it, a waiter on an idle node's kept levels waits for its
 * sweeper, and contenders meeting below the root lose all retention. */
#define NCL_RETAIN_PROBE_MAX 4096
extern int ncl_retain_probe;
/* g2's bypass test (design §4g g2 (a)), plain TOURNAMENT only: one more meta line
 * per lock, hot_mode, read in the root's entry-check batch after the root's flag
 * and turn (as reactive's mode read). Never written: the cost of the read alone.
 * Set in every process before laying out locks (it changes the line count). */
extern int ncl_tour_hot_probe;
/* Locks with kept levels on this node (for ncl_retain_max). */
extern _Atomic int ncl_retained_locks;
/* DEBUG bits (ncl_stress --debug-retain), each UNSAFE: 1 = the sweeper drops
 * without taking the submutex (races a re-entering thread), 2 = the release
 * check drops only the waiter's level and keeps the ones above it (not
 * contiguous). ncl_debug_retain_delay (--retain-delay): cycles an acquirer
 * spins between reading kept_levels and climbing. */
extern int ncl_debug_retain;
extern uint64_t ncl_debug_retain_delay;
/* Hot-slot subtree (design §4g g2; needs ncl_retain). ncl_hot_k: slots (a power of
 * 2, 0 = off), set in every process before laying out locks (it changes the line
 * count). Admission: at a global release of a cold acquisition, if the node's g1
 * learned cap shows contenders meeting low enough that the hot path is shorter,
 * log2 k + 1 < depth - cap (sticky for 64 releases), or it met a hot node at R; and its
 * last 4 gaps between acquisitions were within ncl_hot_window_us (default 100;
 * ncl_hot_admit_always: skip the cap and R tests). Lease default 250 us. Eviction: cold share (at
 * least half of the last min(n, 16) hot acquisitions, n >= 4 (n >= 16 while a slot
 * is free: a group may be forming), saw a cold node: one
 * had entered R since the previous hot acquisition, or was waiting at R; other nodes
 * use the lock and the slot makes them pay R), the lease (src/lock.c, piggybacked on
 * global releases: ncl_hot_lease_us), detach. Every free backs off admissions
 * exponentially. */
extern int ncl_hot_k, ncl_hot_window_us, ncl_hot_lease_us, ncl_hot_admit_always;
extern uint64_t ncl_hot_window_cycles, ncl_hot_lease_cycles; /* set at attach */
#define NCL_HOT_BACKOFF_MAX 4096
/* Locks with a slot held by this node (src/lock.c skips the lease scan at 0). */
extern _Atomic int ncl_hot_held;
enum { NCL_HOT_PATH_COLD = 0, NCL_HOT_PATH_COLD_R = 1, NCL_HOT_PATH_HOT = 2 };
/* DEBUG bits (ncl_stress --debug-hot), each UNSAFE: 1 = the lease frees without
 * try-locking the submutex (src/lock.c), 2 = claim at the start of a cold
 * acquisition, without the global lock, 4 = release R after the levels below,
 * 8 = read hot_mode before C-top's flag and turn, 16 = clear hot_mode without
 * reading the slots. ncl_debug_hot_delay: cycles spun in each window. */
extern int ncl_debug_hot;
extern uint64_t ncl_debug_hot_delay;
/* Holding the submutex, outside an acquisition: free this node's slot, if any. */
void ncl_tour_hot_free(struct ncl_base *b, struct ncl_base_stats *st);

/* Tree depth (levels; 0 when P = 1). */
int ncl_tour_depth(const struct ncl_base *b);
/* The opposing flags of levels 1..kept for participant i, out[l - 1] (kept <=
 * depth - 1). A nonzero value means a waiter on that level. */
void ncl_tour_kept_lines(const struct ncl_base *b, int i, int kept, ncl_line_t **out);
/* Holding the submutex: drop kept levels from kept_levels down to `lowest`
 * (>= 1), top-down, store-store ordered; kept_levels becomes lowest - 1.
 * waiter: the level a waiter was seen on (lowers the learned cap), 0 = none. */
void ncl_tour_drop(struct ncl_base *b, int i, int lowest, int waiter, struct ncl_base_stats *st);

/* Exponential backoff for spin loops (pause iterations, capped). After
 * NCL_BACKOFF_YIELD_AFTER polls at the cap, every ncl_backoff_yield_every-th further poll
 * also yields the CPU (the thread we wait for may need it), and once one of those yields
 * took >= NCL_BACKOFF_SHARED_NS (another thread ran: the CPU is shared), every further
 * poll of this wait yields. Measured 2026-12-11:
 * - four ferret copies on g1 (35 threads pinned round-robin on 10 CPUs each) stalled for
 *   minutes without yields: a tournament waiter spun on the CPU of the threads that had
 *   been handed the locks it waited for; 4.5-4.9 s yielding every 1st, 8th or 32nd poll,
 *   stalled every 128th (g1, kernel 6.15, results/cxl_20261211_0734_yieldn);
 * - one lock at 32x2 on g1 (-B 16, not oversubscribed): yielding on every poll cost the
 *   tournament and reactive 21-30% (node fairness 0.1 in 2a) and the bakery 13-18% in
 *   Phase 1; every 8th 0.96-1.03 of never;
 * - six emulated bakery stress runs at once on the dev box (96 threads, 20 CPUs): every
 *   poll 50 s, every 8th > 300 s (a FCFS lock waits for one descheduled thread at every
 *   handoff), hence the switch to every poll on a shared CPU.
 * --backoff-yield N (8; 0 = never yield). */
extern unsigned ncl_backoff_cap;
extern unsigned ncl_backoff_yield_every;
/* Diagnostics (interposer report): yields, waits that found their CPU shared (a yield took
 * >= NCL_BACKOFF_SHARED_NS), and the CPUs where that happened (bitmap). */
#define NCL_YIELD_CPU_WORDS 8
extern _Atomic unsigned long long ncl_yield_count, ncl_yield_shared_waits;
extern _Atomic uint64_t ncl_yield_shared_cpus[NCL_YIELD_CPU_WORDS];
#ifndef NCL_BACKOFF_YIELD_AFTER
#define NCL_BACKOFF_YIELD_AFTER 16
#endif
#define NCL_BACKOFF_SHARED_NS 10000

struct ncl_backoff { unsigned cur, capped, shared; };
static inline void ncl_backoff_init(struct ncl_backoff *bo) { bo->cur = 1; bo->capped = 0; bo->shared = 0; }
void ncl_backoff_yield(struct ncl_backoff *bo); /* src/base.c */
static inline void ncl_backoff_capped(struct ncl_backoff *bo, unsigned cap)
{
    for (unsigned k = 0; k < bo->cur; k++)
        ncl_cpu_relax();
    if (bo->cur < cap)
        bo->cur <<= 1;
    else if (++bo->capped > NCL_BACKOFF_YIELD_AFTER && ncl_backoff_yield_every &&
             (bo->shared || (bo->capped - NCL_BACKOFF_YIELD_AFTER) % ncl_backoff_yield_every == 0))
        ncl_backoff_yield(bo);
}
static inline void ncl_backoff(struct ncl_backoff *bo) { ncl_backoff_capped(bo, ncl_backoff_cap); }

#endif
