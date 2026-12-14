/*
 * pthread mutex interposition (design §6.1): run unmodified pthread programs
 * (SPLASH-2x / PARSEC) on our locks, LiTL-style, with LD_PRELOAD.
 *
 *   NCL_OPTS="-a reactive -b cached-flush -M local -n 4 -t 8 --mem-node 2" \
 *   LD_PRELOAD=build/libncl_interpose.so ./app ...
 *
 * The whole program is one process holding all N emulated nodes (ncl_node_attach
 * once per node): its threads are mapped to nodes in creation order (main thread
 * first), block by default (threads 0..T-1 on node 0, T..2T-1 on node 1, ...,
 * wrapping after N*T) or round-robin (--map rr), and pinned to CPU slot k of the
 * --cpus list, wrapping (--nopin: not pinned; --pin workers: only the first N*T
 * threads, the rest run anywhere on the list; report `floating`). Programs with more
 * threads than CPUs share CPUs; that is safe because waits yield once backed off
 * (ncl_backoff): four ferret copies, 35 threads on 10 CPUs each, stalled for minutes
 * without it (a tournament waiter kept the CPU of the threads it waited for); with it,
 * g1 (6.15) 4.3-4.8 s pinning all, 8.0-8.2 s with --pin workers (2026-12-11). Every normal (and adaptive) pthread mutex
 * becomes one of our locks, by address in a lock-free table. It is mapped at
 * pthread_mutex_init (--map-at init, default: lock numbers follow the init order,
 * usually the main thread's, so copies of a program on several hosts agree), or at
 * its first lock (--map-at lock: the order of first locks, which depends on thread
 * timing; needs a pool of the mutexes locked, not of those initialised), or at
 * pthread_mutex_init wrapped around the pool (--map-at wrap: lock = init number mod -l;
 * deterministic with a small pool, but mutexes -l inits apart share a lock: only for
 * programs that never hold two mutexes at once, e.g. fluidanimate; a thread locking a
 * lock it already holds aborts; report wrap_shared). Mutexes
 * without an init call (PTHREAD_MUTEX_INITIALIZER) are mapped at their first lock
 * either way. pthread_mutex_lock /
 * trylock / timedlock / unlock. Recursive, error-checking, robust, priority and
 * process-shared mutexes, and mutexes first used before the library was ready,
 * stay real pthread mutexes (counted).
 *
 * What is measured: lock cost only. The lock's own state follows the
 * non-coherent rules (backend -b: uc, cached-flush); the program's data, which
 * an interposer cannot scope, is ordinary coherent memory and is not written
 * back or invalidated. Condition variables waited on with one of our locks become
 * ours (ncl/cond.h, --cond ncl, the default): per-node signal counts in the shared
 * region, mapped by address at the first wait (pool --conds, default 1024); a signal
 * wakes every waiter. --cond litl: LiTL's scheme, the real condition variable (futex,
 * coherent memory: correct only within one host): each of our locks has a real "aux"
 * mutex used only around cond wait/signal; a waiter takes it before releasing our
 * lock, a signaler takes it before signaling, so no wakeup is lost. The address
 * maps (mutexes, condition variables, barriers) are process memory, as all nodes
 * share the process. Barriers are ours too (ncl/barrier.h, --barrier ncl, the
 * default; pool --barriers, default 256, assigned at pthread_barrier_init; --barrier
 * real keeps them real); process-shared ones and those initialised before the library
 * was ready stay real.
 * pthread_mutex_trylock fails only if the calling node's submutex is taken; it
 * then waits for other nodes like a lock (the base algorithms have no try path;
 * counted). pthread_mutex_timedlock ignores the timeout (counted). Rwlocks and
 * spinlocks stay real.
 *
 * Options (NCL_OPTS, whitespace-separated): -a ALG, -b BACKEND, -M phase1|local,
 * -K CAP, -n NODES, -t THREADS_PER_NODE (mapping), -l POOL (max mutexes, default
 * 16384), -B BACKOFF, -L DEV_LAT_NS, -U uniform|split, --react S, --retain,
 * --retain-check|poll|lease|max|probe ARG, --keep [--keep-poll|lease US, --keep-holder on|off,
 * --keep-pin sibling|none|cpus:LIST, --keep-min-hits K], --cond ncl|litl, --conds C, --cond-poll US,
 * --host H/NH and --create (one copy of the program per host, sharing the locks in --dev:
 * see host_id below; scripts/ncl_app_hosts.sh),
 * --barrier ncl|real, --barriers B, --map-at init|lock|wrap, --dev PATH (the shared region in
 * PATH, e.g. a devdax device, instead of an anonymous memfd), --map-dump FILE (measurement:
 * write "address lock" per locked mutex at exit; compare runs under setarch -R), --hot K, --hot-window|lease|admit ARG
 * (as in ncl_bench), --mem-node N, --cpus LIST, --wb clwb|clflushopt, --map block|rr,
 * --nopin, --pin all|workers, --backoff-yield N, --reuse-stats (measurement: who held each lock last; report fields reuse_*),
 * --wait-stats (measurement: time spent waiting for locks, cond vars, barriers; report fields w_*),
 * --stats FILE (append the report there instead of stderr), --real
 * (baseline: every mutex stays a real pthread mutex, threads are mapped and
 * pinned as above; no shared region), --check (debug: abort on a mutual-exclusion
 * violation, checked with a process-wide occupancy count per lock; adds a coherent
 * atomic per acquisition, so not for timing; --check-plain: the holder word only, with
 * plain loads and stores, so it adds no fence or locked instruction). SIGUSR1 prints where every thread is
 * (acquiring which lock, in a condition wait, or in program code; with --check also
 * the holder of the awaited lock; for a thread in program code, its PC, registers and
 * backtrace, through SIGUSR2, the PC as module+offset for addr2line).
 * NCL_IP_EXE=NAME: stay inactive (real mutexes) in every executable not named
 * NAME, e.g. the shells and `timeout` of a run script that LD_PRELOAD also
 * reaches. Not with
 * emu (one process cannot model per-node views) or the lock servers.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>
#include <signal.h>
#include <ucontext.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ncl/barrier.h"
#include "ncl/cond.h"
#include "ncl/cpus.h"
#include "ncl/lock.h"

#define EXPORT __attribute__((visibility("default")))
#define TLS __thread __attribute__((tls_model("initial-exec")))

static int (*real_mutex_lock)(pthread_mutex_t *);
static int (*real_mutex_trylock)(pthread_mutex_t *);
static int (*real_mutex_timedlock)(pthread_mutex_t *, const struct timespec *);
static int (*real_mutex_unlock)(pthread_mutex_t *);
static int (*real_mutex_init)(pthread_mutex_t *, const pthread_mutexattr_t *);
static int (*real_mutex_destroy)(pthread_mutex_t *);
static int (*real_cond_wait)(pthread_cond_t *, pthread_mutex_t *);
static int (*real_cond_timedwait)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
static int (*real_cond_signal)(pthread_cond_t *);
static int (*real_cond_broadcast)(pthread_cond_t *);
static int (*real_create)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
static int (*real_barrier_init)(pthread_barrier_t *, const pthread_barrierattr_t *, unsigned);
static int (*real_barrier_wait)(pthread_barrier_t *);
static int (*real_barrier_destroy)(pthread_barrier_t *);

static void *sym(const char *name, const char *ver)
{
    void *p = ver ? dlvsym(RTLD_NEXT, name, ver) : NULL;
    if (!p)
        p = dlsym(RTLD_NEXT, name);
    if (!p) {
        fprintf(stderr, "ncl_interpose: cannot resolve %s\n", name);
        abort();
    }
    return p;
}

static void resolve(void)
{
    if (real_create)
        return;
    real_mutex_lock = sym("pthread_mutex_lock", NULL);
    real_mutex_trylock = sym("pthread_mutex_trylock", NULL);
    real_mutex_timedlock = sym("pthread_mutex_timedlock", NULL);
    real_mutex_unlock = sym("pthread_mutex_unlock", NULL);
    real_mutex_init = sym("pthread_mutex_init", NULL);
    real_mutex_destroy = sym("pthread_mutex_destroy", NULL);
    /* The condition variables have two versions; programs link the new one. */
    real_cond_wait = sym("pthread_cond_wait", "GLIBC_2.3.2");
    real_cond_timedwait = sym("pthread_cond_timedwait", "GLIBC_2.3.2");
    real_cond_signal = sym("pthread_cond_signal", "GLIBC_2.3.2");
    real_cond_broadcast = sym("pthread_cond_broadcast", "GLIBC_2.3.2");
    real_barrier_init = sym("pthread_barrier_init", NULL);
    real_barrier_wait = sym("pthread_barrier_wait", NULL);
    real_barrier_destroy = sym("pthread_barrier_destroy", NULL);
    real_create = sym("pthread_create", NULL);
}

static void fatal(const char *msg)
{
    fprintf(stderr, "ncl_interpose: %s\n", msg);
    abort();
}

/* ---- configuration -------------------------------------------------------- */

static struct ncl_sys_cfg cfg;
static int pool = 16384, map_T = 1, map_rr = 0, pin = 1, real_mode = 0, check = 0;
static int pin_all = 1; /* 0: --pin workers (only the first N*T threads pinned) */
static int wait_stats = 0; /* --wait-stats */
enum { MAP_AT_LOCK, MAP_AT_INIT, MAP_AT_WRAP };
static int map_at = MAP_AT_INIT; /* --map-at lock|init|wrap */
static const char *const map_at_names[] = {"lock", "init", "wrap"};
static const char *map_dump; /* --map-dump FILE: "address lock" of every locked mutex at exit */
static const char *dev_path;  /* --dev PATH: the shared region in this file (devdax), else a memfd */
static int reuse; /* --reuse-stats */
/* --host H/NH: this process is copy H of NH copies of the program, one per host, sharing
 * the region in --dev (created beforehand by one process with --create). It attaches only
 * nodes node_lo..node_hi-1 (blocks as scripts/ncl_run.sh: H*N/NH ...); mutexes map to the
 * same locks in every copy (--map-at init); each copy has pthread barriers of its own
 * (bar_pool per copy); the copies meet at a start barrier (index NH * bar_pool) and at exit
 * (ncl_node_detach). */
static int host_id = -1, nhosts = 1, create_only = 0, node_lo = 0, node_hi = 0;
static uint64_t opts_tag; /* FNV-1a of NCL_OPTS minus per-copy options, and NCL_RUN_ID */
static int cond_litl = 0, cond_pool = 1024; /* --cond ncl|litl, --conds C */
static int bar_real = 0, bar_pool = 256;    /* --barrier ncl|real, --barriers B */
static const char *stats_path;
static _Atomic int ready;
static double t_start, t_ready; /* constructor entry, end of setup (CLOCK_MONOTONIC s) */

static double mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

#define MAX_SLOTS 64 /* threads per node (cfg.threads_per_node) */

static int parse_opts(const char *s)
{
    char *buf = strdup(s), *save = NULL, *tok[128];
    int n = 0;
    for (char *t = strtok_r(buf, " \t\n", &save); t && n < 128; t = strtok_r(NULL, " \t\n", &save))
        tok[n++] = t;
    cfg.alg = NCL_ALG_REACTIVE;
    cfg.backend = NCL_BACKEND_CACHED_FLUSH;
    cfg.mode = NCL_MODE_LOCAL;
    cfg.nnodes = 2;
    for (int i = 0; i < n; i++) {
        const char *o = tok[i], *a = i + 1 < n ? tok[i + 1] : NULL;
#define ARG()                                                                 \
    do {                                                                      \
        if (!a) {                                                             \
            fprintf(stderr, "ncl_interpose: %s needs an argument\n", o);      \
            return -1;                                                        \
        }                                                                     \
        i++;                                                                  \
    } while (0)
        if (!strcmp(o, "-a")) { ARG(); if (ncl_alg_parse(a, &cfg.alg) < 0) return -1; }
        else if (!strcmp(o, "-b")) { ARG(); if (ncl_backend_parse(a, &cfg.backend) < 0) return -1; }
        else if (!strcmp(o, "-M")) { ARG(); if (ncl_mode_parse(a, &cfg.mode) < 0) return -1; }
        else if (!strcmp(o, "-K")) { ARG(); cfg.local_cap = atoi(a); }
        else if (!strcmp(o, "-n")) { ARG(); cfg.nnodes = atoi(a); }
        else if (!strcmp(o, "-t")) { ARG(); map_T = atoi(a); }
        else if (!strcmp(o, "-l")) { ARG(); pool = atoi(a); }
        else if (!strcmp(o, "-B")) { ARG(); ncl_backoff_cap = (unsigned)atoi(a); }
        else if (!strcmp(o, "--backoff-yield")) { ARG(); ncl_backoff_yield_every = (unsigned)atoi(a); }
        else if (!strcmp(o, "--wait-stats")) wait_stats = 1;
        else if (!strcmp(o, "-L")) { ARG(); cfg.dev_lat_ns = (uint32_t)atoi(a); }
        else if (!strcmp(o, "-U")) {
            ARG();
            if (!strcmp(a, "split")) cfg.meta_split = 1;
            else if (strcmp(a, "uniform")) return -1;
        }
        else if (!strcmp(o, "--react")) { ARG(); if (ncl_react_parse(a) < 0) return -1; }
        else if (!strcmp(o, "--retain")) cfg.retain = 1;
        else if (!strcmp(o, "--hot")) { ARG(); if (ncl_hot_opt(&cfg, "slots", a) < 0) return -1; }
        else if (!strcmp(o, "--keep")) cfg.keep = 1;
        else if (!strncmp(o, "--keep-", 7)) { ARG(); if (ncl_keep_opt(o + 7, a) < 0) return -1; }
        else if (!strncmp(o, "--retain-", 9)) { ARG(); if (ncl_retain_opt(o + 9, a) < 0) return -1; }
        else if (!strncmp(o, "--hot-", 6)) { ARG(); if (ncl_hot_opt(&cfg, o + 6, a) < 0) return -1; }
        else if (!strcmp(o, "--mem-node")) { ARG(); cfg.mem_node = atoi(a) + 1; }
        else if (!strcmp(o, "--cpus")) { ARG(); if (ncl_cpus_set(a) < 0) return -1; }
        else if (!strcmp(o, "--wb")) {
            ARG();
            if (!strcmp(a, "clwb")) { if (ncl_wb_mode_set(NCL_WB_CLWB) < 0) return -1; }
            else if (strcmp(a, "clflushopt")) return -1;
        }
        else if (!strcmp(o, "--map")) {
            ARG();
            if (!strcmp(a, "rr")) map_rr = 1;
            else if (strcmp(a, "block")) return -1;
        }
        else if (!strcmp(o, "--map-at")) {
            ARG();
            if (!strcmp(a, "init")) map_at = MAP_AT_INIT;
            else if (!strcmp(a, "lock")) map_at = MAP_AT_LOCK;
            else if (!strcmp(a, "wrap")) map_at = MAP_AT_WRAP;
            else return -1;
        }
        else if (!strcmp(o, "--dev")) { ARG(); dev_path = strdup(a); }
        else if (!strcmp(o, "--host")) {
            ARG();
            if (sscanf(a, "%d/%d", &host_id, &nhosts) != 2 || nhosts < 1 || host_id < 0 || host_id >= nhosts) {
                fprintf(stderr, "ncl_interpose: --host H/NH, 0 <= H < NH\n");
                return -1;
            }
        }
        else if (!strcmp(o, "--create")) create_only = 1;
        else if (!strcmp(o, "--map-dump")) { ARG(); map_dump = strdup(a); }
        else if (!strcmp(o, "--nopin")) pin = 0;
        else if (!strcmp(o, "--pin")) {
            ARG();
            if (!strcmp(a, "all")) pin_all = 1;
            else if (!strcmp(a, "workers")) pin_all = 0;
            else fatal("--pin all|workers");
        }
        else if (!strcmp(o, "--real")) real_mode = 1;
        else if (!strcmp(o, "--check")) check = 1;
        else if (!strcmp(o, "--reuse-stats")) reuse = 1;
        else if (!strcmp(o, "--check-plain")) check = 2;
        else if (!strcmp(o, "--stats")) { ARG(); stats_path = strdup(a); }
        else if (!strcmp(o, "--cond")) {
            ARG();
            if (!strcmp(a, "litl")) cond_litl = 1;
            else if (!strcmp(a, "ncl")) cond_litl = 0;
            else return -1;
        }
        else if (!strcmp(o, "--conds")) { ARG(); cond_pool = atoi(a); }
        else if (!strcmp(o, "--barrier")) {
            ARG();
            if (!strcmp(a, "real")) bar_real = 1;
            else if (!strcmp(a, "ncl")) bar_real = 0;
            else return -1;
        }
        else if (!strcmp(o, "--barriers")) { ARG(); bar_pool = atoi(a); }
        else if (!strcmp(o, "--cond-poll")) { ARG(); if (ncl_cond_opt("poll", a) < 0) return -1; }
        else {
            fprintf(stderr, "ncl_interpose: unknown option %s\n", o);
            return -1;
        }
#undef ARG
    }
    if (cfg.nnodes < 1 || cfg.nnodes > NCL_MAX_NODES || map_T < 1 || pool < 1 || cond_pool < 1 ||
        bar_pool < 1) {
        fprintf(stderr, "ncl_interpose: -n 1..%d, -t >= 1, -l >= 1, --conds >= 1, --barriers >= 1\n",
                NCL_MAX_NODES);
        return -1;
    }
    if (cfg.mode != NCL_MODE_PHASE1 && cfg.mode != NCL_MODE_LOCAL) {
        fprintf(stderr, "ncl_interpose: -M phase1 or local\n");
        return -1;
    }
    if (cfg.alg == NCL_ALG_SERVER || ncl_alg_fastsrv_like(cfg.alg) || cfg.alg == NCL_ALG_PTHREAD) {
        fprintf(stderr, "ncl_interpose: not with %s\n", ncl_alg_name(cfg.alg));
        return -1;
    }
    if (cfg.backend == NCL_BACKEND_EMU) {
        fprintf(stderr, "ncl_interpose: not with emu (several nodes in one process)\n");
        return -1;
    }
    node_lo = 0;
    node_hi = cfg.nnodes;
    if (host_id >= 0) {
        if (cfg.nnodes < nhosts) {
            fprintf(stderr, "ncl_interpose: --host: -n %d is fewer nodes than %d hosts\n", cfg.nnodes, nhosts);
            return -1;
        }
        node_lo = host_id * cfg.nnodes / nhosts;
        node_hi = (host_id + 1) * cfg.nnodes / nhosts;
        if (!real_mode && !dev_path) {
            fprintf(stderr, "ncl_interpose: --host needs --dev (the shared device)\n");
            return -1;
        }
        const char *rid = getenv("NCL_RUN_ID");
        if (!real_mode && (!rid || !*rid)) {
            fprintf(stderr, "ncl_interpose: --host needs NCL_RUN_ID (the same, fresh, in every copy)\n");
            return -1;
        }
        /* Every copy must run with the same options: hash them, without the ones that
         * differ per copy, and the run ID (a region from another run is refused). */
        uint64_t h = 0xcbf29ce484222325ull;
        for (int i = 0; i < n; i++) {
            if (!strcmp(tok[i], "--host") || !strcmp(tok[i], "--stats") || !strcmp(tok[i], "--map-dump") ||
                !strcmp(tok[i], "--cpus")) {
                i++;
                continue;
            }
            if (!strcmp(tok[i], "--create"))
                continue;
            for (const char *q = tok[i]; *q; q++)
                h = (h ^ (unsigned char)*q) * 0x100000001b3ull;
            h = (h ^ ' ') * 0x100000001b3ull;
        }
        for (const char *q = rid ? rid : ""; *q; q++)
            h = (h ^ (unsigned char)*q) * 0x100000001b3ull;
        opts_tag = h;
    } else if (create_only) {
        fprintf(stderr, "ncl_interpose: --create only with --host\n");
        return -1;
    }
    free(buf); /* tok[] points into it */
    return 0;
}

/* ---- mutex address -> lock ------------------------------------------------- */

#define MAP_BITS 24 /* fluidanimate initialises 6.9M mutexes at 32 threads (simlarge) */
#define MAP_SIZE (1u << MAP_BITS)
/* idx: 0 = being inserted, 1 = real pthread mutex, i + 2 = our lock i */
struct ment {
    _Atomic uintptr_t key;
    _Atomic int idx;
    _Atomic int used; /* locked at least once (report: mutexes_locked) */
};
static struct ment map[MAP_SIZE] __attribute__((aligned(2 << 20)));
static _Atomic int nmapped, nreal, nreal_early, nlocked;
static _Atomic uint64_t n_mutex_inits;

static unsigned hash(uintptr_t k) { return (unsigned)(((k >> 3) * 0x9e3779b97f4a7c15ull) >> (64 - MAP_BITS)); }

/* glibc's mutex kind: type in the low 2 bits (1 recursive, 2 error-checking);
 * robust 16, priority inherit 32, protect 64, process-shared 128. */
static int kind_is_real(int kind) { return (kind & 3) == 1 || (kind & 3) == 2 || (kind & (16 | 32 | 64 | 128)); }

/* --host: a mutex first seen at its lock (a static PTHREAD_MUTEX_INITIALIZER one, or one
 * locked before init) gets lock pool - STATIC_SLOTS + slot, slot = hash(module name, offset
 * in the module) mod STATIC_SLOTS, probing past slots other mutexes took: the same lock in
 * every copy whatever the load address (first-lock order differs between copies, and
 * different lock numbers in different copies can deadlock across copies). A mutex outside
 * any module (heap, never initialised) is numbered in first-lock order (nondet_locks). */
#define STATIC_SLOTS 4096
static _Atomic uintptr_t static_owner[STATIC_SLOTS];
static _Atomic int n_static, n_static_coll, n_nondet, n_seq;
static int decide_static(const pthread_mutex_t *m)
{
    Dl_info di;
    if (!dladdr(m, &di) || !di.dli_fname || !di.dli_fbase)
        return -1;
    const char *b = strrchr(di.dli_fname, '/');
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *q = b ? b + 1 : di.dli_fname; *q; q++)
        h = (h ^ (unsigned char)*q) * 0x100000001b3ull;
    h ^= (uint64_t)((uintptr_t)m - (uintptr_t)di.dli_fbase);
    h *= 0x9e3779b97f4a7c15ull;
    for (unsigned i = 0; i < STATIC_SLOTS; i++) {
        const unsigned slot = (unsigned)((h >> 32) + i) % STATIC_SLOTS;
        uintptr_t z = 0;
        if (atomic_compare_exchange_strong(&static_owner[slot], &z, (uintptr_t)m) || z == (uintptr_t)m) {
            atomic_fetch_add(&n_static, 1);
            if (i)
                atomic_fetch_add(&n_static_coll, 1);
            return pool - STATIC_SLOTS + (int)slot;
        }
    }
    fatal("more than 4096 static mutexes");
    return -1;
}

static int decide(const pthread_mutex_t *m, int force_real, int at_init)
{
    if (!atomic_load_explicit(&ready, memory_order_acquire)) {
        atomic_fetch_add(&nreal_early, 1);
        return 1;
    }
    if (force_real || real_mode || kind_is_real(m->__data.__kind)) {
        atomic_fetch_add(&nreal, 1);
        return 1;
    }
    const int seq = host_id >= 0 ? pool - STATIC_SLOTS : pool; /* --host: the rest for statics */
    atomic_fetch_add(&nmapped, 1);
    if (host_id >= 0 && !at_init) {
        int x = decide_static(m);
        if (x >= 0)
            return x + 2;
        atomic_fetch_add(&n_nondet, 1);
    }
    int i = atomic_fetch_add(&n_seq, 1); /* init order (or first-lock order) */
    if (map_at == MAP_AT_WRAP)
        return i % seq + 2;
    if (i >= seq) {
        fprintf(stderr, "ncl_interpose: more than %d mutexes: raise -l%s\n", pool,
                map_at == MAP_AT_INIT ? " (or --map-at lock|wrap)" : "");
        abort();
    }
    return i + 2;
}

/* The entry of m, inserted (decide) on first sight. Returns the slot. at_init: from
 * pthread_mutex_init (else its first lock). */
static struct ment *map_find(const pthread_mutex_t *m, int force_real, int at_init)
{
    const uintptr_t k = (uintptr_t)m;
    for (unsigned i = 0, h = hash(k);; i++) {
        struct ment *e = &map[(h + i) & (MAP_SIZE - 1)];
        uintptr_t cur = atomic_load_explicit(&e->key, memory_order_acquire);
        if (!cur) {
            uintptr_t z = 0;
            if (atomic_compare_exchange_strong(&e->key, &z, k)) {
                atomic_store_explicit(&e->idx, decide(m, force_real, at_init), memory_order_release);
                return e;
            }
            cur = z;
        }
        if (cur == k)
            return e;
        if (i >= MAP_SIZE)
            fatal("mutex table full");
    }
}

/* The entry of m if it has one (no insert), else NULL. */
static struct ment *map_lookup(const pthread_mutex_t *m)
{
    const uintptr_t k = (uintptr_t)m;
    for (unsigned i = 0, h = hash(k); i < MAP_SIZE; i++) {
        struct ment *e = &map[(h + i) & (MAP_SIZE - 1)];
        uintptr_t cur = atomic_load_explicit(&e->key, memory_order_acquire);
        if (!cur)
            return NULL;
        if (cur == k)
            return e;
    }
    return NULL;
}

/* Our lock index of m, or -1 for a real pthread mutex. */
static inline int lock_of(const pthread_mutex_t *m)
{
    struct ment *e = map_find(m, 0, 0);
    int x;
    while (!(x = atomic_load_explicit(&e->idx, memory_order_acquire)))
        ncl_cpu_relax();
    if (NCL_UNLIKELY(!atomic_load_explicit(&e->used, memory_order_relaxed)) && x > 1 &&
        !atomic_exchange_explicit(&e->used, 1, memory_order_relaxed))
        atomic_fetch_add_explicit(&nlocked, 1, memory_order_relaxed);
    return x - 2;
}

/* ---- threads --------------------------------------------------------------- */

#define MAX_HELD 32
/* --wait-stats (measurement only), in ncl_cycles(): acquisitions; waits for the node's
 * submutex; global waits (the node acquiring the lock from other nodes) in total, those
 * during which the node's keep sweeper requested the lock from a node keeping it, and
 * those without a keep wait slot; global waits over 100 us / 1 ms and the longest; time
 * blocked in cond waits (ours) and barriers (ours). */
struct wstat {
    uint64_t acq, sub, glob_n, glob, kept_n, kept, noslot_n, n100, n1ms, max, cond, bar;
    uint64_t rel, hold, sig; /* in ncl_release; lock held (acquired to release); in signal/broadcast */
};
static struct wstat wtot;
/* --wait-stats, per thread k (< MAX_WTHREADS): lifetime and time blocked (submutex, global
 * lock, cond waits, barriers), in ncl_cycles(), filled when the thread exits or at the
 * report: the thread blocked least is the one the others wait for. */
#define MAX_WTHREADS 1024
static uint64_t wlife[MAX_WTHREADS], wblock[MAX_WTHREADS];
static pthread_mutex_t wtot_mu = PTHREAD_MUTEX_INITIALIZER; /* taken with real_mutex_lock only */

static void wstat_add(struct wstat *a, const struct wstat *b)
{
    a->acq += b->acq; a->sub += b->sub; a->glob_n += b->glob_n; a->glob += b->glob;
    a->kept_n += b->kept_n; a->kept += b->kept; a->noslot_n += b->noslot_n;
    a->n100 += b->n100; a->n1ms += b->n1ms; a->cond += b->cond; a->bar += b->bar;
    a->rel += b->rel; a->hold += b->hold; a->sig += b->sig;
    if (b->max > a->max)
        a->max = b->max;
}

struct tstate {
    int inited, k, node;
    pthread_t self; /* for the dump's per-thread backtrace */
    volatile int wait_lock; /* lock being acquired (-1 none): for the SIGUSR1 dump */
    volatile int cond_lock; /* lock of a condition wait in progress (-1 none) */
    struct ncl_thread t;
    int held_lock[MAX_HELD]; /* lock held with qn[i], or -1 */
    struct ncl_qnode qn[MAX_HELD];
    struct wstat w; /* --wait-stats: this thread's, added to wtot when it exits */
    uint64_t held_at[MAX_HELD]; /* --wait-stats: ncl_cycles() when held_lock[i] was acquired */
    uint64_t born; /* --wait-stats: ncl_cycles() at registration */
};
static TLS struct tstate ts;

/* --wait-stats: after an acquisition through the library. */
static inline void wait_account(struct tstate *s, int x)
{
    if (!wait_stats)
        return;
    for (int i = 0; i < MAX_HELD; i++)
        if (s->held_lock[i] == x) {
            s->held_at[i] = ncl_cycles();
            break;
        }
    struct wstat *w = &s->w;
    const struct ncl_thread *t = &s->t;
    w->acq++;
    w->sub += t->w_sub;
    if (!t->w_glob)
        return; /* local handoff or keep hit */
    w->glob_n++;
    w->glob += t->w_glob;
    if (t->w_kept > 0) {
        w->kept_n++;
        w->kept += t->w_glob;
    } else if (t->w_kept < 0) {
        w->noslot_n++;
    }
    static uint64_t c100, c1ms;
    if (!c100) {
        c100 = ncl_ns_to_cycles(100000);
        c1ms = ncl_ns_to_cycles(1000000);
    }
    w->n100 += t->w_glob >= c100;
    w->n1ms += t->w_glob >= c1ms;
    if (t->w_glob > w->max)
        w->max = t->w_glob;
}
#define MAX_THREADS 4096
/* By creation index k, for the SIGUSR1 dump; cleared when the thread exits (its TLS is
 * freed then, and pthread_kill on it would be undefined). */
static struct tstate *_Atomic ttab[MAX_THREADS];

/* --check: a mutual-exclusion check across all nodes (they share this process):
 * occupancy per lock, and its holder (thread k + 1, 0 = none) for the dump. */
static _Atomic int *occ, *holder;

/* --reuse-stats (measurement only, not a protocol: plain coherent process memory,
 * which all nodes share in this process): per lock, the node that released it last and
 * when. At every acquisition: was the previous holder this node, and how long ago did it
 * release? Tells how many acquisitions a node could serve from a lock it kept. */
static _Atomic int *last_node;
static _Atomic uint64_t *last_rel;
#define REUSE_BUCKETS 6 /* gap since the same node's release: <1, <10, <100 us, <1, <10 ms, more */
static _Atomic uint64_t n_reuse_first, n_reuse_other, n_reuse_same[REUSE_BUCKETS];
static _Atomic uint64_t n_reuse_runs; /* acquisitions that start a run of one node's */
static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static void reuse_enter(int x)
{
    const int n = atomic_load_explicit(&last_node[x], memory_order_relaxed);
    if (n < 0) {
        atomic_fetch_add_explicit(&n_reuse_first, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&n_reuse_runs, 1, memory_order_relaxed);
    } else if (n != ts.node) {
        atomic_fetch_add_explicit(&n_reuse_other, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&n_reuse_runs, 1, memory_order_relaxed);
    } else {
        uint64_t g = now_ns() - atomic_load_explicit(&last_rel[x], memory_order_relaxed);
        int b = 0;
        for (uint64_t lim = 1000; b < REUSE_BUCKETS - 1 && g >= lim; lim *= 10)
            b++;
        atomic_fetch_add_explicit(&n_reuse_same[b], 1, memory_order_relaxed);
    }
}
static void reuse_leave(int x)
{
    atomic_store_explicit(&last_rel[x], now_ns(), memory_order_relaxed);
    atomic_store_explicit(&last_node[x], ts.node, memory_order_relaxed);
}

static void check_enter(int x, int k)
{
    if (reuse)
        reuse_enter(x);
    if (!check)
        return;
    if (check == 2) {
        /* plain: no locked instruction, no fence (plain movs; the program's own ordering
         * is left as it is). Detects an overlap seen at entry or at exit. */
        int h = atomic_load_explicit(&holder[x], memory_order_relaxed);
        if (h != 0) {
            fprintf(stderr, "ncl_interpose: MUTUAL EXCLUSION VIOLATED (plain check): lock %d "
                            "entered by thread %d while held by thread %d\n", x, k, h - 1);
            abort();
        }
        atomic_store_explicit(&holder[x], k + 1, memory_order_relaxed);
        return;
    }
    int o = atomic_fetch_add_explicit(&occ[x], 1, memory_order_acq_rel);
    if (o != 0) {
        fprintf(stderr, "ncl_interpose: MUTUAL EXCLUSION VIOLATED: lock %d entered by thread %d "
                        "while held (occupancy %d, holder thread %d)\n",
                x, k, o + 1, atomic_load(&holder[x]) - 1);
        abort();
    }
    atomic_store_explicit(&holder[x], k + 1, memory_order_relaxed);
}

static void check_leave(int x, int k)
{
    if (reuse)
        reuse_leave(x);
    if (!check)
        return;
    if (check == 2) {
        int h = atomic_load_explicit(&holder[x], memory_order_relaxed);
        if (h != k + 1) {
            fprintf(stderr, "ncl_interpose: MUTUAL EXCLUSION VIOLATED (plain check): lock %d "
                            "released by thread %d but holder is thread %d\n", x, k, h - 1);
            abort();
        }
        atomic_store_explicit(&holder[x], 0, memory_order_relaxed);
        return;
    }
    atomic_store_explicit(&holder[x], 0, memory_order_relaxed);
    atomic_fetch_sub_explicit(&occ[x], 1, memory_order_acq_rel);
}
static _Atomic int next_k, node_threads[NCL_MAX_NODES];
static _Atomic uint64_t n_try_busy, n_try_ok, n_timedlock, n_cond_waits, n_foreign_unlock;
static _Atomic int n_floating; /* --pin workers: threads beyond the N*T workers (run anywhere on --cpus) */

/* CPUs for threads beyond the N*T workers (--pin all): the slots after the workers in
 * list order, as before, but without the keep sweepers' CPUs: in list order the sweepers
 * took exactly the CPUs these threads land on (vips 3, streamcluster 33 extra threads at
 * 32 workers; g1 2026-12-12: the waits there found their CPU shared). */
static int *extra_cpus, n_extra_cpus;
static pthread_once_t extra_once = PTHREAD_ONCE_INIT;

static void extra_cpus_init(void)
{
    const int N = node_hi - node_lo, W = N * map_T, ncpu = ncl_cpus_count();
    extra_cpus = malloc(sizeof(int) * (size_t)(ncpu > 0 ? ncpu : 1));
    if (!extra_cpus || ncpu <= 0)
        return;
    for (int j = 0; j < ncpu; j++) {
        int c = ncl_cpu_slot(W + j), skip = 0;
        for (int n = node_lo; n < node_hi && !real_mode && !skip; n++)
            skip = ncl_keep_sweeper_cpu_plan(n) == c;
        if (!skip)
            extra_cpus[n_extra_cpus++] = c;
    }
}

static int extra_cpu(int k)
{
    pthread_once(&extra_once, extra_cpus_init);
    const int W = (node_hi - node_lo) * map_T;
    return n_extra_cpus ? extra_cpus[(k - W) % n_extra_cpus] : ncl_cpu_slot(k);
}

static void thread_register(int k)
{
    const int N = node_hi - node_lo; /* this process's nodes (all, without --host) */
    const int node = node_lo + (map_rr ? k % N : (k / map_T) % N);
    const int li = atomic_fetch_add(&node_threads[node], 1);
    if (li >= MAX_SLOTS)
        fatal("more than 64 threads on one node");
    if (!real_mode && ncl_thread_init_node(&ts.t, node, li) < 0)
        fatal("ncl_thread_init_node failed");
    for (int i = 0; i < MAX_HELD; i++)
        ts.held_lock[i] = -1;
    if (pin) {
        if (k < N * map_T) {
            ncl_pin_self(ncl_cpu_slot(k));
        } else if (pin_all) {
            ncl_pin_self(extra_cpu(k));
        } else {
            ncl_pin_self_list();
            atomic_fetch_add_explicit(&n_floating, 1, memory_order_relaxed);
        }
    }
    ts.k = k;
    ts.node = node;
    ts.t.wait_stats = wait_stats;
    if (wait_stats)
        ts.born = ncl_cycles();
    ts.wait_lock = -1;
    ts.cond_lock = -1;
    ts.self = pthread_self();
    if (k < MAX_THREADS)
        atomic_store(&ttab[k], &ts);
    ts.inited = 1;
}

static inline struct tstate *me(void)
{
    if (!ts.inited)
        thread_register(atomic_fetch_add(&next_k, 1)); /* not created through pthread_create */
    return &ts;
}

static struct ncl_qnode *q_take(struct tstate *s, int x)
{
    if (map_at == MAP_AT_WRAP)
        for (int i = 0; i < MAX_HELD; i++)
            if (s->held_lock[i] == x) {
                fprintf(stderr, "ncl_interpose: thread %d locks lock %d, which it already holds "
                                "for another mutex sharing it (--map-at wrap): it would deadlock; "
                                "raise -l or use --map-at init\n", s->k, x);
                abort();
            }
    for (int i = 0; i < MAX_HELD; i++)
        if (s->held_lock[i] < 0) {
            s->held_lock[i] = x;
            return &s->qn[i];
        }
    fatal("a thread holds more than 32 mutexes");
    return NULL;
}

static void q_put(struct tstate *s, int x)
{
    for (int i = 0; i < MAX_HELD; i++)
        if (s->held_lock[i] == x) {
            s->held_lock[i] = -1;
            return;
        }
    atomic_fetch_add(&n_foreign_unlock, 1); /* unlocked by a thread that did not lock it */
}

struct tramp {
    void *(*fn)(void *);
    void *arg;
    int k;
};

static void thread_unregister(void *p)
{
    const int k = (int)(intptr_t)p;
    if (wait_stats) {
        if (k < MAX_WTHREADS) {
            wlife[k] = ncl_cycles() - ts.born;
            wblock[k] = ts.w.sub + ts.w.glob + ts.w.cond + ts.w.bar;
        }
        real_mutex_lock(&wtot_mu);
        wstat_add(&wtot, &ts.w);
        memset(&ts.w, 0, sizeof ts.w);
        real_mutex_unlock(&wtot_mu);
    }
    if (k < MAX_THREADS)
        atomic_store(&ttab[k], NULL);
}

static void *tramp_main(void *p)
{
    struct tramp tp = *(struct tramp *)p;
    free(p);
    thread_register(tp.k);
    void *r;
    pthread_cleanup_push(thread_unregister, (void *)(intptr_t)tp.k); /* also pthread_exit */
    r = tp.fn(tp.arg);
    pthread_cleanup_pop(1);
    return r;
}

EXPORT int pthread_create(pthread_t *th, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
    resolve();
    if (!atomic_load_explicit(&ready, memory_order_acquire))
        return real_create(th, a, fn, arg);
    struct tramp *tp = malloc(sizeof *tp);
    if (!tp)
        return EAGAIN;
    tp->fn = fn;
    tp->arg = arg;
    tp->k = atomic_fetch_add(&next_k, 1);
    int rc = real_create(th, a, tramp_main, tp);
    if (rc)
        free(tp);
    return rc;
}

/* ---- mutexes ---------------------------------------------------------------- */

EXPORT int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr)
{
    resolve();
    int rc = real_mutex_init(m, attr);
    if (rc)
        return rc;
    atomic_fetch_add_explicit(&n_mutex_inits, 1, memory_order_relaxed);
    /* --map-at init: mapped here, in init order. --map-at lock: at the first lock
     * (programs initialise many more mutexes than they lock: fluidanimate, 128 per
     * border cell, over a million). Before the library is ready: at the first lock. An
     * address reused for a mutex of another kind: the entry follows the new kind. */
    struct ment *e = map_lookup(m);
    if (!e) {
        if (map_at != MAP_AT_LOCK && !real_mode && atomic_load_explicit(&ready, memory_order_acquire))
            map_find(m, 0, 1);
        return 0;
    }
    int x;
    while (!(x = atomic_load_explicit(&e->idx, memory_order_acquire)))
        ncl_cpu_relax();
    if (atomic_load(&ready) && !real_mode && (x == 1) != !!kind_is_real(m->__data.__kind))
        atomic_store(&e->idx, decide(m, kind_is_real(m->__data.__kind), 1));
    return 0;
}

EXPORT int pthread_mutex_destroy(pthread_mutex_t *m)
{
    resolve();
    struct ment *e = map_lookup(m);
    if (!e || atomic_load_explicit(&e->idx, memory_order_acquire) == 1)
        return real_mutex_destroy(m);
    return 0; /* the address keeps its lock (reused if a mutex is created there again) */
}

EXPORT int pthread_mutex_lock(pthread_mutex_t *m)
{
    resolve();
    const int x = lock_of(m);
    if (x < 0)
        return real_mutex_lock(m);
    struct tstate *s = me();
    s->wait_lock = x;
    ncl_acquire_q(&s->t, x, q_take(s, x));
    s->wait_lock = -1;
    wait_account(s, x);
    check_enter(x, s->k);
    return 0;
}

EXPORT int pthread_mutex_trylock(pthread_mutex_t *m)
{
    resolve();
    const int x = lock_of(m);
    if (x < 0)
        return real_mutex_trylock(m);
    struct tstate *s = me();
    s->wait_lock = x;
    const int got = ncl_try_acquire_q(&s->t, x, q_take(s, x));
    s->wait_lock = -1;
    if (got) {
        wait_account(s, x);
        check_enter(x, s->k);
        atomic_fetch_add_explicit(&n_try_ok, 1, memory_order_relaxed);
        return 0;
    }
    q_put(s, x);
    atomic_fetch_add_explicit(&n_try_busy, 1, memory_order_relaxed);
    return EBUSY;
}

EXPORT int pthread_mutex_timedlock(pthread_mutex_t *m, const struct timespec *abstime)
{
    resolve();
    const int x = lock_of(m);
    if (x < 0)
        return real_mutex_timedlock(m, abstime);
    atomic_fetch_add_explicit(&n_timedlock, 1, memory_order_relaxed);
    struct tstate *s = me();
    s->wait_lock = x;
    ncl_acquire_q(&s->t, x, q_take(s, x));
    s->wait_lock = -1;
    wait_account(s, x);
    check_enter(x, s->k);
    return 0;
}

EXPORT int pthread_mutex_unlock(pthread_mutex_t *m)
{
    resolve();
    const int x = lock_of(m);
    if (x < 0)
        return real_mutex_unlock(m);
    struct tstate *s = me();
    check_leave(x, s->k);
    if (wait_stats) {
        const uint64_t c = ncl_cycles();
        for (int i = 0; i < MAX_HELD; i++)
            if (s->held_lock[i] == x) {
                s->w.hold += c - s->held_at[i];
                break;
            }
        ncl_release(x, NULL, 0);
        s->w.rel += ncl_cycles() - c;
    } else {
        ncl_release(x, NULL, 0);
    }
    q_put(s, x);
    return 0;
}

/* ---- condition variables ------------------------------------------------------ */

static pthread_mutex_t *aux; /* [pool], real mutexes */

#define CMAP_BITS 16
#define CMAP_SIZE (1u << CMAP_BITS)
struct cent {
    _Atomic uintptr_t key;
    _Atomic int idx;  /* litl: our lock + 1 last waited with, 0 = none */
    _Atomic int ci;   /* ncl: our condition variable + 1 (0 = not yet), -1 = being assigned */
    _Atomic int real; /* also waited on with a real mutex (signals go to both) */
};
static struct cent cmap[CMAP_SIZE];
static _Atomic int ncond;
static _Atomic uint64_t n_cond_timeouts;

static struct cent *cond_entry(const pthread_cond_t *c, int create)
{
    const uintptr_t k = (uintptr_t)c;
    for (unsigned i = 0, h = (unsigned)(((k >> 3) * 0x9e3779b97f4a7c15ull) >> (64 - CMAP_BITS));; i++) {
        struct cent *e = &cmap[(h + i) & (CMAP_SIZE - 1)];
        uintptr_t cur = atomic_load_explicit(&e->key, memory_order_acquire);
        if (cur == k)
            return e;
        if (!cur) {
            if (!create)
                return NULL;
            uintptr_t z = 0;
            if (atomic_compare_exchange_strong(&e->key, &z, k) || z == k)
                return e;
        }
        if (i >= CMAP_SIZE)
            fatal("condition variable table full");
    }
}

/* Our condition variable of entry e, assigned at its first wait. */
static int cond_index(struct cent *e)
{
    int v = atomic_load_explicit(&e->ci, memory_order_acquire);
    if (v > 0)
        return v - 1;
    int z = 0;
    if (atomic_compare_exchange_strong(&e->ci, &z, -1)) {
        const int i = atomic_fetch_add(&ncond, 1);
        if (i >= cond_pool) {
            fprintf(stderr, "ncl_interpose: more than %d condition variables: raise --conds\n", cond_pool);
            fatal("condition variable pool exhausted");
        }
        atomic_store_explicit(&e->ci, i + 1, memory_order_release);
        return i;
    }
    while ((v = atomic_load_explicit(&e->ci, memory_order_acquire)) <= 0)
        ncl_cpu_relax();
    return v - 1;
}

static int cond_wait_common(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime)
{
    resolve();
    const int x = lock_of(m);
    if (x < 0) {
        struct cent *e = atomic_load(&ready) && !real_mode ? cond_entry(c, 1) : NULL;
        if (e && !atomic_load_explicit(&e->real, memory_order_relaxed))
            atomic_store(&e->real, 1);
        return abstime ? real_cond_timedwait(c, m, abstime) : real_cond_wait(c, m);
    }
    atomic_fetch_add_explicit(&n_cond_waits, 1, memory_order_relaxed);
    struct tstate *s = me();
    if (!cond_litl) {
        /* Snapshot holding our lock, then release, wait, reacquire (ncl/cond.h). */
        const int ci = cond_index(cond_entry(c, 1));
        const uint64_t snap = ncl_cond_prepare(&s->t, ci);
        check_leave(x, s->k);
        ncl_release(x, NULL, 0);
        q_put(s, x);
        s->cond_lock = x;
        const uint64_t cb = wait_stats ? ncl_cycles() : 0;
        int rc = ncl_cond_block(&s->t, ci, snap, abstime);
        if (wait_stats)
            s->w.cond += ncl_cycles() - cb;
        s->cond_lock = -1;
        if (rc)
            atomic_fetch_add_explicit(&n_cond_timeouts, 1, memory_order_relaxed);
        s->wait_lock = x;
        ncl_acquire_q(&s->t, x, q_take(s, x));
        s->wait_lock = -1;
        wait_account(s, x);
        check_enter(x, s->k);
        return rc;
    }
    /* Before releasing our lock: a signaler that holds it after us finds the
     * association and takes aux, which we hold until we are waiting. */
    atomic_store_explicit(&cond_entry(c, 1)->idx, x + 1, memory_order_release);
    real_mutex_lock(&aux[x]);
    check_leave(x, s->k);
    ncl_release(x, NULL, 0);
    q_put(s, x);
    s->cond_lock = x;
    int rc = abstime ? real_cond_timedwait(c, &aux[x], abstime) : real_cond_wait(c, &aux[x]);
    s->cond_lock = -1;
    real_mutex_unlock(&aux[x]);
    s->wait_lock = x;
    ncl_acquire_q(&s->t, x, q_take(s, x));
    s->wait_lock = -1;
    wait_account(s, x);
    check_enter(x, s->k);
    return rc;
}

EXPORT int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) { return cond_wait_common(c, m, NULL); }

EXPORT int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t)
{
    return cond_wait_common(c, m, t);
}

static int cond_wake(pthread_cond_t *c, int all)
{
    resolve();
    struct cent *e = cond_entry(c, 0);
    if (!cond_litl) {
        /* Waiters with our locks: their condition variable (assigned before their
         * snapshot, so before they release the lock). Waiters with real mutexes: the
         * real one. */
        if (!e)
            return all ? real_cond_broadcast(c) : real_cond_signal(c);
        const int v = atomic_load_explicit(&e->ci, memory_order_acquire);
        int rc = 0;
        if (v > 0 || v < 0) {
            const uint64_t cs = wait_stats ? ncl_cycles() : 0;
            ncl_cond_signal(&me()->t, v > 0 ? v - 1 : cond_index(e));
            if (wait_stats)
                me()->w.sig += ncl_cycles() - cs;
        }
        if (atomic_load_explicit(&e->real, memory_order_relaxed) || v == 0)
            rc = all ? real_cond_broadcast(c) : real_cond_signal(c);
        return rc;
    }
    const int x = e ? atomic_load_explicit(&e->idx, memory_order_acquire) - 1 : -1;
    if (x < 0)
        return all ? real_cond_broadcast(c) : real_cond_signal(c);
    real_mutex_lock(&aux[x]);
    int rc = all ? real_cond_broadcast(c) : real_cond_signal(c);
    real_mutex_unlock(&aux[x]);
    return rc;
}

EXPORT int pthread_cond_signal(pthread_cond_t *c) { return cond_wake(c, 0); }
EXPORT int pthread_cond_broadcast(pthread_cond_t *c) { return cond_wake(c, 1); }

/* ---- barriers ---------------------------------------------------------------------- */

#define BMAP_BITS 12
#define BMAP_SIZE (1u << BMAP_BITS)
struct bent {
    _Atomic uintptr_t key;
    _Atomic int bi;           /* our barrier + 1; 0 = real */
    _Atomic unsigned count;
};
static struct bent bmap[BMAP_SIZE];
static _Atomic int nbar;
static _Atomic uint64_t n_bar_waits, n_bar_real_waits;

static struct bent *bar_entry(const pthread_barrier_t *b, int create)
{
    const uintptr_t k = (uintptr_t)b;
    for (unsigned i = 0, h = (unsigned)(((k >> 3) * 0x9e3779b97f4a7c15ull) >> (64 - BMAP_BITS));; i++) {
        struct bent *e = &bmap[(h + i) & (BMAP_SIZE - 1)];
        uintptr_t cur = atomic_load_explicit(&e->key, memory_order_acquire);
        if (cur == k)
            return e;
        if (!cur) {
            if (!create)
                return NULL;
            uintptr_t z = 0;
            if (atomic_compare_exchange_strong(&e->key, &z, k) || z == k)
                return e;
        }
        if (i >= BMAP_SIZE)
            fatal("barrier table full");
    }
}

/* Ours from init on (count known only there); the real one is initialised too, so a
 * barrier stays usable whichever path a wait takes. Re-initialising an address keeps
 * its index (POSIX: only after destroy, with no waiters), the episodes continue. */
EXPORT int pthread_barrier_init(pthread_barrier_t *b, const pthread_barrierattr_t *a, unsigned count)
{
    resolve();
    int rc = real_barrier_init(b, a, count);
    if (rc || !atomic_load(&ready) || real_mode || bar_real)
        return rc;
    int ps = PTHREAD_PROCESS_PRIVATE;
    if (a && pthread_barrierattr_getpshared(a, &ps) == 0 && ps == PTHREAD_PROCESS_SHARED)
        return rc;
    struct bent *e = bar_entry(b, 1);
    atomic_store_explicit(&e->count, count, memory_order_relaxed);
    if (!atomic_load_explicit(&e->bi, memory_order_acquire)) {
        const int i = atomic_fetch_add(&nbar, 1);
        if (i >= bar_pool) {
            fprintf(stderr, "ncl_interpose: more than %d barriers: raise --barriers\n", bar_pool);
            fatal("barrier pool exhausted");
        }
        atomic_store_explicit(&e->bi, i + 1, memory_order_release);
    }
    return rc;
}

EXPORT int pthread_barrier_wait(pthread_barrier_t *b)
{
    resolve();
    struct bent *e = atomic_load(&ready) ? bar_entry(b, 0) : NULL;
    const int bi = e ? atomic_load_explicit(&e->bi, memory_order_acquire) : 0;
    if (bi <= 0) {
        atomic_fetch_add_explicit(&n_bar_real_waits, 1, memory_order_relaxed);
        return real_barrier_wait(b);
    }
    atomic_fetch_add_explicit(&n_bar_waits, 1, memory_order_relaxed);
    struct tstate *s = me();
    /* --host: each copy has barriers of its own (bar_pool per copy): a shared one would
     * give one serial thread for all copies, and programs use it (bodytrack's AckCmd). */
    const uint64_t cb = wait_stats ? ncl_cycles() : 0;
    const int serial = ncl_barrier_wait(&s->t, bi - 1 + (host_id > 0 ? host_id * bar_pool : 0),
                                        atomic_load_explicit(&e->count, memory_order_relaxed));
    if (wait_stats)
        s->w.bar += ncl_cycles() - cb;
    return serial ? PTHREAD_BARRIER_SERIAL_THREAD : 0;
}

EXPORT int pthread_barrier_destroy(pthread_barrier_t *b)
{
    resolve();
    return real_barrier_destroy(b);
}

/* ---- SIGUSR1: where every thread is (for hung runs; scripts/ncl_app.sh sends it at its
 * timeout). Not async-signal-safe (snprintf); used only on a process about to be killed. */

static _Atomic int bt_done;

static void dump_threads(int sig)
{
    (void)sig;
    char b[512];
    const int n = atomic_load(&next_k);
    int len = snprintf(b, sizeof b, "ncl_interpose: dump: %d threads%s\n", n,
                       check ? "" : " (holders need --check)");
    if (write(2, b, (size_t)len) < 0)
        return;
    for (int k = 0; k < n && k < MAX_THREADS; k++) {
        const struct tstate *t = atomic_load(&ttab[k]);
        if (!t)
            continue;
        len = snprintf(b, sizeof b, "  thread %d node %d: ", k, t->node);
        const int w = t->wait_lock, c = t->cond_lock;
        if (w >= 0) {
            const struct ncl_qnode *q = t->t.dbg_q;
            len += snprintf(b + len, sizeof b - len, "ACQUIRING lock %d (holder thread %d) ", w,
                            check ? atomic_load(&holder[w]) - 1 : -2);
            len += snprintf(b + len, sizeof b - len, "[%s q=%p locked=%d next=%p] ",
                            t->t.dbg_phase == 1 ? "queued" : t->t.dbg_phase == 2 ? "global" : "-",
                            (const void *)q, q ? atomic_load(&q->locked) : -1,
                            q ? (void *)atomic_load(&q->next) : NULL);
        }
        else if (c >= 0)
            len += snprintf(b + len, sizeof b - len, "in cond wait (lock %d) ", c);
        else
            len += snprintf(b + len, sizeof b - len, "running (program code) ");
        len += snprintf(b + len, sizeof b - len, "holds:");
        for (int i = 0; i < MAX_HELD && len < (int)sizeof b - 16; i++)
            if (t->held_lock[i] >= 0 && t->held_lock[i] != w)
                len += snprintf(b + len, sizeof b - len, " %d", t->held_lock[i]);
        len += snprintf(b + len, sizeof b - len, "\n");
        if (write(2, b, (size_t)len) < 0)
            return;
        /* A thread in program code: where (it may spin on a program flag). One at a time,
         * so the backtraces do not interleave. */
        if (w < 0 && c < 0) {
            atomic_store(&bt_done, 0);
            if (pthread_kill(t->self, SIGUSR2) == 0)
                for (int i = 0; i < 1000000 && !atomic_load(&bt_done); i++)
                    ncl_cpu_relax();
        }
    }
    /* The state of every lock a thread waits for (or waits on in a cond wait): node-local
     * per node of this process, then shared (held, free or lost: see ncl_lock_debug). */
    int seen[64], ns = 0;
    for (int k = 0; k < n && k < MAX_THREADS; k++) {
        const struct tstate *t = atomic_load(&ttab[k]);
        if (!t)
            continue;
        for (int pass = 0; pass < 2; pass++) {
            const int l = pass ? t->cond_lock : t->wait_lock;
            int dup = l < 0;
            for (int j = 0; j < ns && !dup; j++)
                dup = seen[j] == l;
            if (dup || ns == 64)
                continue;
            seen[ns++] = l;
            char lb[2048];
            int ll = snprintf(lb, sizeof lb, "  lock %d:", l);
            ll += ncl_lock_debug(l, lb + ll, (int)sizeof lb - ll - 1);
            if (ll > (int)sizeof lb - 2)
                ll = (int)sizeof lb - 2;
            lb[ll++] = '\n';
            if (write(2, lb, (size_t)ll) < 0)
                return;
        }
    }
}

/* SIGUSR2 (sent by the dump): this thread's interrupted PC (module + offset, for
 * addr2line) and backtrace. */
static void dump_self(int sig, siginfo_t *si, void *uc)
{
    (void)sig, (void)si;
    char b[512];
    int len;
#if defined(__x86_64__)
    const greg_t *g = ((ucontext_t *)uc)->uc_mcontext.gregs;
    void *pc = (void *)g[REG_RIP];
    Dl_info di;
    if (dladdr(pc, &di) && di.dli_fname)
        len = snprintf(b, sizeof b, "    pc %s+0x%lx", di.dli_fname,
                       (unsigned long)((char *)pc - (char *)di.dli_fbase));
    else
        len = snprintf(b, sizeof b, "    pc %p", pc);
    static const struct { int r; const char *n; } R[] = {
        {REG_RAX, "rax"}, {REG_RBX, "rbx"}, {REG_RCX, "rcx"}, {REG_RDX, "rdx"},
        {REG_RSI, "rsi"}, {REG_RDI, "rdi"}, {REG_RBP, "rbp"}, {REG_R8, "r8"},
        {REG_R9, "r9"},   {REG_R10, "r10"}, {REG_R11, "r11"}, {REG_R12, "r12"},
        {REG_R13, "r13"}, {REG_R14, "r14"}, {REG_R15, "r15"}};
    for (unsigned i = 0; i < sizeof R / sizeof R[0] && len < (int)sizeof b - 32; i++)
        len += snprintf(b + len, sizeof b - len, " %s=%llx", R[i].n, (unsigned long long)g[R[i].r]);
    len += snprintf(b + len, sizeof b - len, "\n");
#else
    (void)uc;
    len = snprintf(b, sizeof b, "    backtrace:\n");
#endif
    if (write(2, b, (size_t)len) < 0) {
        atomic_store(&bt_done, 1);
        return;
    }
    void *f[24];
    backtrace_symbols_fd(f, backtrace(f, 24), 2);
    atomic_store(&bt_done, 1);
}

/* ---- setup and report ----------------------------------------------------------- */

__attribute__((constructor)) static void ncl_ip_init(void)
{
    t_start = mono_s();
    resolve();
    const char *o = getenv("NCL_OPTS"), *only = getenv("NCL_IP_EXE");
    if (only) {
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        exe[n > 0 ? n : 0] = 0;
        const char *b = strrchr(exe, '/');
        if (strcmp(b ? b + 1 : exe, only))
            return; /* another program of the run script */
    }
    if (!o) {
        fprintf(stderr, "ncl_interpose: NCL_OPTS not set; pthread mutexes stay real\n");
        return;
    }
    if (parse_opts(o) < 0)
        fatal("bad NCL_OPTS");
    if (real_mode) {
        fprintf(stderr, "ncl_interpose: real pthread mutexes (baseline) nodes=%d map=%s/%d pin=%s\n",
                cfg.nnodes, map_rr ? "rr" : "block", map_T, pin ? ncl_cpus_describe() : "no");
        thread_register(atomic_fetch_add(&next_k, 1));
        t_ready = mono_s();
        atomic_store_explicit(&ready, 1, memory_order_release);
        return;
    }
    cfg.threads_per_node = MAX_SLOTS;
    /* keep sweepers: worker slots are k = node * map_T + i (block map) */
    ncl_keep_pin_tpn = map_T;
    if ((!pin || map_rr) && ncl_keep_pin == 1)
        ncl_keep_pin = 0;
    cfg.nlocks = pool;
    cfg.nconds = cond_litl ? 0 : cond_pool;
    cfg.nbarriers = bar_real ? 0 : bar_pool;
    if (host_id >= 0 && pool <= 2 * STATIC_SLOTS)
        fatal("--host needs -l > 8192 (4096 locks are kept for static mutexes)");
    if (host_id >= 0) {
        cfg.nbarriers = nhosts * bar_pool + 1; /* the copies' barriers, then the start barrier */
        cfg.app_tag = opts_tag;
        ncl_keep_pin_lo = node_lo;
        ncl_keep_pin_hi = node_hi;
    }
    cfg.data_size = NCL_CACHELINE; /* no protected data: lock cost only */
    if (create_only) {
        /* One process (the launcher's, e.g. running /bin/true) creates the region; every
         * copy then attaches. The mutex wrappers stay real here (ready is never set). */
        if (ncl_sys_create(&cfg, dev_path) < 0)
            fatal("cannot create the shared region");
        ncl_sys_publish();
        fprintf(stderr, "ncl_interpose: created the region for %d copies in %s\n", nhosts, dev_path);
        return;
    }
    if (host_id >= 0 ? ncl_sys_attach(&cfg, dev_path) < 0 : ncl_sys_create(&cfg, dev_path) < 0)
        fatal(host_id >= 0 ? "cannot attach to the shared region (created with --create, same options and NCL_RUN_ID?)"
                           : "cannot create the shared region");
    if (host_id < 0)
        ncl_sys_publish();
    for (int n = node_lo; n < node_hi; n++)
        if (ncl_node_attach(n) < 0)
            fatal("cannot attach a node");
    aux = calloc((size_t)pool, sizeof *aux); /* zeroed = PTHREAD_MUTEX_INITIALIZER */
    if (!aux)
        fatal("out of memory");
    if (check) {
        occ = calloc((size_t)pool, sizeof *occ);
        holder = calloc((size_t)pool, sizeof *holder);
        if (!occ || !holder)
            fatal("out of memory");
    }
    if (reuse) {
        last_node = malloc((size_t)pool * sizeof *last_node);
        last_rel = calloc((size_t)pool, sizeof *last_rel);
        if (!last_node || !last_rel)
            fatal("out of memory");
        for (int i = 0; i < pool; i++)
            atomic_init(&last_node[i], -1);
    }
    signal(SIGUSR1, dump_threads);
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = dump_self;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigaction(SIGUSR2, &sa, NULL);
        void *f[2];
        backtrace(f, 2); /* loads the unwinder now, not in the signal handler */
    }
    char rb[64] = "-";
    if (cfg.alg == NCL_ALG_REACTIVE)
        ncl_react_describe(rb, sizeof rb);
    fprintf(stderr,
            "ncl_interpose: alg=%s react=%s backend=%s mode=%s nodes=%d map=%s/%d map_at=%s pool=%d "
            "(%.1f MB of lock state) cond=%s barrier=%s pin=%s%s; lock cost only (program data coherent)\n"
            "ncl_interpose: mem: %s\n",
            ncl_alg_name(cfg.alg), rb, ncl_backend_name(cfg.backend), ncl_mode_name(cfg.mode),
            cfg.nnodes, map_rr ? "rr" : "block", map_T, map_at_names[map_at], pool,
            (double)ncl_lines_per_lock() * NCL_CACHELINE * pool / 1e6, cond_litl ? "litl" : "ncl",
            bar_real ? "real" : "ncl", pin ? ncl_cpus_describe() : "no",
            check == 2 ? " check=plain" : check ? " check=on" : "",
            ncl_mem_describe());
    if (map_at != MAP_AT_LOCK) {
        /* Mapping every pthread_mutex_init inserts up to millions of entries into the
         * table (fluidanimate: 6.9M); fault its pages in here, in setup, instead of in the
         * program's own init (~80 ns per init on a cold table). A write that changes
         * nothing: entries made before this point stay as they are. */
#ifdef MADV_HUGEPAGE
        madvise(map, sizeof map, MADV_HUGEPAGE); /* random inserts: fewer TLB misses */
#endif
        const size_t per_page = 4096 / sizeof map[0];
        for (size_t i = 0; i < MAP_SIZE; i += per_page)
            atomic_fetch_add_explicit(&map[i].used, 0, memory_order_relaxed);
    }
    thread_register(atomic_fetch_add(&next_k, 1)); /* the main thread: k = 0 */
    if (host_id >= 0) {
        /* Start together: the copies' main threads meet at the last barrier. */
        ncl_barrier_wait(&ts.t, cfg.nbarriers - 1, (unsigned)nhosts);
        fprintf(stderr, "ncl_interpose: copy %d of %d (nodes %d-%d) started\n", host_id, nhosts,
                node_lo, node_hi - 1);
    }
    t_ready = mono_s();
    atomic_store_explicit(&ready, 1, memory_order_release);
}

__attribute__((destructor)) static void ncl_ip_fini(void)
{
    if (!atomic_load(&ready))
        return;
    const double t_end = mono_s();
    /* --host: stay until every copy is done: another copy may wait for a lock this one's
     * sweeper keeps (detach releases kept locks, then waits for every node). */
    if (host_id >= 0 && !real_mode)
        ncl_node_detach();
    struct ncl_node_stats st;
    memset(&st, 0, sizeof st);
    if (!real_mode)
        ncl_node_stats(&st);
    uint64_t all = 0;
    for (int p = 0; p < NCL_PATH__COUNT; p++)
        all += st.path[p];
    int wrap_shared = 0; /* --map-at wrap: locked mutexes whose lock another locked one shares */
    if (map_at == MAP_AT_WRAP) {
        unsigned char *uses = calloc((size_t)pool, 1);
        for (unsigned pass = 0; uses && pass < 2; pass++)
            for (unsigned i = 0; i < MAP_SIZE; i++) {
                const int x = atomic_load(&map[i].idx);
                if (x <= 1 || !atomic_load(&map[i].used))
                    continue;
                if (!pass)
                    uses[x - 2] += uses[x - 2] < 2;
                else
                    wrap_shared += uses[x - 2] > 1;
            }
        free(uses);
    }
    if (map_dump) {
        FILE *d = fopen(map_dump, "w");
        if (d) {
            for (unsigned i = 0; i < MAP_SIZE; i++) {
                const int x = atomic_load(&map[i].idx);
                if (x > 1 && atomic_load(&map[i].used))
                    fprintf(d, "%#lx %d\n", (unsigned long)atomic_load(&map[i].key), x - 2);
            }
            fclose(d);
        }
    }
    FILE *f = stats_path ? fopen(stats_path, "a") : NULL;
    if (!f)
        f = stderr;
    fprintf(f, "ncl_interpose: report real=%d alg=%s backend=%s mode=%s nodes=%d threads=%d "
               "map_at=%s mutex_inits=%llu mutexes=%d mutexes_locked=%d wrap_shared=%d "
               "real_mutexes=%d early_real=%d acquires=%llu global=%llu local_handoff_frac=%.4f "
               "try_ok=%llu try_busy=%llu timedlock=%llu cond_waits=%llu foreign_unlocks=%llu",
            real_mode, ncl_alg_name(cfg.alg), ncl_backend_name(cfg.backend), ncl_mode_name(cfg.mode),
            cfg.nnodes, atomic_load(&next_k), map_at_names[map_at],
            (unsigned long long)atomic_load(&n_mutex_inits), atomic_load(&nmapped),
            atomic_load(&nlocked), wrap_shared, atomic_load(&nreal),
            atomic_load(&nreal_early), (unsigned long long)st.acquires,
            (unsigned long long)st.global_releases,
            all ? (double)st.path[NCL_PATH_LOCAL_HANDOFF] / (double)all : 0.0,
            (unsigned long long)n_try_ok, (unsigned long long)n_try_busy,
            (unsigned long long)n_timedlock, (unsigned long long)n_cond_waits,
            (unsigned long long)n_foreign_unlock);
    if (!real_mode) {
        struct ncl_cond_stats cs;
        ncl_cond_stats(&cs);
        fprintf(f, " cond=%s conds=%d cond_timeouts=%llu cond_signals=%llu cond_polls=%llu"
                   " cond_poll_news=%llu cond_sleeps=%llu",
                cond_litl ? "litl" : "ncl", atomic_load(&ncond),
                (unsigned long long)n_cond_timeouts, (unsigned long long)cs.signals,
                (unsigned long long)cs.polls, (unsigned long long)cs.poll_news,
                (unsigned long long)cs.sleeps);
        struct ncl_barrier_stats bs;
        ncl_barrier_stats(&bs);
        fprintf(f, " barrier=%s barriers=%d bar_waits=%llu bar_real_waits=%llu bar_polls=%llu"
                   " bar_sleeps=%llu bar_catchups=%llu",
                bar_real ? "real" : "ncl", atomic_load(&nbar), (unsigned long long)n_bar_waits,
                (unsigned long long)n_bar_real_waits, (unsigned long long)bs.polls,
                (unsigned long long)bs.sleeps, (unsigned long long)bs.catchups);
    }
    if (cfg.alg == NCL_ALG_REACTIVE) {
        const uint64_t *m = st.base.react_mode_acqs, ra = m[0] + m[1] + m[2];
        if (ra)
            fprintf(f, " react_lamport=%.3f react_tour=%.3f react_bakery=%.3f switches=%llu",
                    (double)m[0] / ra, (double)m[1] / ra, (double)m[2] / ra,
                    (unsigned long long)(st.base.react_up + st.base.react_down));
    }
    if (cfg.keep) {
        const struct ncl_base_stats *b = &st.base;
        double d = st.acquires ? (double)st.acquires : 1.0;
        fprintf(f, " keep_hit_frac=%.4f keep_keeps=%llu keep_want_revokes=%llu keep_lease_revokes=%llu"
                   " keep_forced=%llu keep_idle=%llu keep_skips=%llu keep_full=%llu keep_holder_ends=%llu",
                b->keep_hits / d, (unsigned long long)b->keep_keeps,
                (unsigned long long)b->keep_want_revokes, (unsigned long long)b->keep_lease_revokes,
                (unsigned long long)b->keep_forced, (unsigned long long)b->keep_idle,
                (unsigned long long)b->keep_skips, (unsigned long long)b->keep_full,
                (unsigned long long)b->keep_holder_ends);
    }
    if (reuse) {
        /* Fractions of all acquisitions: previous holder another node / none; the same
         * node, by the gap since its release; and acquisitions per run of one node. */
        uint64_t same = 0, tot;
        for (int b = 0; b < REUSE_BUCKETS; b++)
            same += n_reuse_same[b];
        tot = same + n_reuse_first + n_reuse_other;
        double d = tot ? (double)tot : 1.0;
        fprintf(f, " reuse_other=%.4f reuse_first=%.4f reuse_same=%.4f reuse_same_gaps=", n_reuse_other / d,
                n_reuse_first / d, same / d);
        for (int b = 0; b < REUSE_BUCKETS; b++)
            fprintf(f, "%s%.4f", b ? ";" : "", n_reuse_same[b] / d);
        fprintf(f, " reuse_run=%.1f", n_reuse_runs ? (double)tot / (double)n_reuse_runs : 0.0);
    }
    fprintf(f, " setup_s=%.3f run_s=%.3f host=%d/%d", t_ready - t_start, t_end - t_ready,
            host_id < 0 ? 0 : host_id, nhosts);
    if (host_id >= 0)
        fprintf(f, " static_locks=%d static_collisions=%d nondet_locks=%d", atomic_load(&n_static),
                atomic_load(&n_static_coll), atomic_load(&n_nondet));
    fprintf(f, " floating=%d", atomic_load(&n_floating));
    fprintf(f, " yields=%llu yield_shared_waits=%llu yield_shared_cpus=", atomic_load(&ncl_yield_count),
            atomic_load(&ncl_yield_shared_waits));
    {
        int first = 1;
        for (int c = 0; c < 64 * NCL_YIELD_CPU_WORDS; c++)
            if (atomic_load(&ncl_yield_shared_cpus[c / 64]) >> (c % 64) & 1) {
                fprintf(f, "%s%d", first ? "" : ";", c);
                first = 0;
            }
        if (first)
            fprintf(f, "-");
    }
    if (wait_stats && !real_mode) {
        /* Exited threads added theirs to wtot; add the ones still registered (main). */
        struct wstat w;
        real_mutex_lock(&wtot_mu);
        w = wtot;
        real_mutex_unlock(&wtot_mu);
        for (int k = 0; k < MAX_THREADS; k++) {
            struct tstate *x = atomic_load(&ttab[k]);
            if (x)
                wstat_add(&w, &x->w);
        }
#define WS(c) (ncl_cycles_to_ns(c) / 1e9)
        fprintf(f, " w_acq=%llu w_sub_s=%.4f w_glob_n=%llu w_glob_s=%.4f w_kept_n=%llu w_kept_s=%.4f"
                   " w_noslot_n=%llu w_glob_100us=%llu w_glob_1ms=%llu w_glob_max_us=%.1f w_cond_s=%.4f w_bar_s=%.4f"
                   " w_rel_s=%.4f w_hold_s=%.4f w_sig_s=%.4f",
                (unsigned long long)w.acq, WS(w.sub), (unsigned long long)w.glob_n, WS(w.glob),
                (unsigned long long)w.kept_n, WS(w.kept), (unsigned long long)w.noslot_n,
                (unsigned long long)w.n100, (unsigned long long)w.n1ms, ncl_cycles_to_ns(w.max) / 1e3,
                WS(w.cond), WS(w.bar), WS(w.rel), WS(w.hold), WS(w.sig));
        /* Per thread k: busy ms (lifetime minus blocked) / lifetime ms. */
        {
            const uint64_t now = ncl_cycles();
            for (int k = 0; k < MAX_THREADS && k < MAX_WTHREADS; k++) {
                struct tstate *x = atomic_load(&ttab[k]);
                if (x) {
                    wlife[k] = now - x->born;
                    wblock[k] = x->w.sub + x->w.glob + x->w.cond + x->w.bar;
                }
            }
            int nk = atomic_load(&next_k);
            if (nk > MAX_WTHREADS)
                nk = MAX_WTHREADS;
            fprintf(f, " w_busy_ms=");
            for (int k = 0; k < nk; k++)
                fprintf(f, "%s%.1f/%.1f", k ? ";" : "",
                        wlife[k] > wblock[k] ? ncl_cycles_to_ns(wlife[k] - wblock[k]) / 1e6 : 0.0,
                        ncl_cycles_to_ns(wlife[k]) / 1e6);
        }
        /* The main thread alone (k = 0; often the producer of the others' work): its
         * acquisitions, waits, releases and hold time. */
        struct tstate *m0 = atomic_load(&ttab[0]);
        if (m0) {
            const struct wstat *z = &m0->w;
            fprintf(f, " w0_acq=%llu w0_sub_s=%.4f w0_glob_s=%.4f w0_kept_s=%.4f w0_cond_s=%.4f w0_bar_s=%.4f"
                       " w0_rel_s=%.4f w0_hold_s=%.4f w0_sig_s=%.4f",
                    (unsigned long long)z->acq, WS(z->sub), WS(z->glob), WS(z->kept), WS(z->cond),
                    WS(z->bar), WS(z->rel), WS(z->hold), WS(z->sig));
        }
#undef WS
    }
    if (cfg.keep) {
        fprintf(f, " keep_sweeper_cpus=");
        for (int n = node_lo; n < node_hi; n++)
            fprintf(f, "%s%d", n > node_lo ? ";" : "", ncl_keep_sweeper_cpu[n]);
    }
    fprintf(f, " threads_per_node=");
    for (int n = 0; n < cfg.nnodes; n++)
        fprintf(f, "%s%d", n ? ";" : "", atomic_load(&node_threads[n]));
    fprintf(f, "\n");
    if (f != stderr)
        fclose(f);
}
