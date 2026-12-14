#include "ncl/lock.h"
#include "ncl/cpus.h"
#include "server.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>

#define NCL_MAGIC 0x4e434c4f434b5331ull /* "NCLOCKS1" */

/* Static configuration, at meta offset 0. Read-mostly: written by the creator
 * before any node starts, never modified afterwards. */
struct ncl_hdr {
    uint64_t magic;
    struct ncl_sys_cfg cfg;
    int32_t participants;
    uint64_t lines_per_lock;  /* meta-region lines per lock */
    uint64_t scan_per_lock;   /* scan-region lines per lock (b[], present[], announce[]) */
    uint64_t base_lines;      /* ...of which the base algorithm's (meta) */
    uint64_t base_scan;       /* ...of which the base algorithm's (scan) */
    ncl_off_t locks_off;  /* meta offset of first lock block */
    ncl_off_t slocks_off; /* scan offset of first lock's scan block */
    ncl_off_t user_off;   /* meta offset of user lines */
    ncl_off_t descs_off;  /* meta offset of struct ncl_lock_desc[nlocks] */
    ncl_off_t done_off;   /* meta offset of per-node "done" lines (detach barrier) */
    ncl_off_t conds_off;  /* scan offset of the condition variables' blocks (cond.c) */
    uint64_t cond_stride; /* scan-region lines per condition variable */
    ncl_off_t bars_off;   /* scan offset of the barriers' blocks (barrier.c) */
    uint64_t bar_stride;  /* scan-region lines per barrier */
    struct ncl_srv_layout srv; /* SERVER/FASTSRV queues and grant slots */
};

struct ncl_lock_desc {
    ncl_off_t data_off;
    uint64_t data_len;
    int32_t alg;  /* base algorithm (cfg.alg unless set with ncl_lock_set_alg) */
    int32_t pad;
};

/* Node-local per-lock state (ordinary coherent memory, design §2 table).
 * Fields other than `sub` are written only by the current holder, so the
 * state needed at release lives with the lock, not in the thread. */

struct ncl_local_lock {
    struct ncl_submutex sub;
    _Atomic int ready;   /* 0 untouched, 1 being set up, 2 set up (local_get) */
    struct ncl_base base;
    int path;            /* global path taken when the lock arrived at this node */
    int holder;          /* participant index used for the global acquisition */
    int global_held;     /* LOCAL/HANDOFF: node owns the global lock (passed locally) */
    int handoffs;        /* consecutive local handoffs in the current run */
    ncl_line_t *owner;    /* HANDOFF: uncached owner word (0 = FREE, node+1) */
    ncl_line_t *announce; /* HANDOFF: announce[P], one line per node (scan region) */
    ncl_line_t *grant;    /* HANDOFF, WAIT_OWN: grant[P], one line per node (meta region;
                             NULL with debug_grant_line: word 1 of announce[j]) */
    int pw_next;          /* HANDOFF, pick_policy: next announce[] slot to probe */
    int acq_contended;    /* HANDOFF: this global acquisition waited or got a handoff */
    uint64_t ann_seq;     /* HANDOFF, WAIT_OWN: last announce sequence number (word 0) */
    uint64_t ann_val;     /* HANDOFF_OPTS CLEAR: our announce value, still set while held */
    int ann_set;          /* HANDOFF_OPTS CLEAR: announce to clear at the global release */
    int need_grant;       /* HANDOFF_OPTS CLEAR: handoff seen via owner, grant not yet seen */
    uint64_t srv_grant;   /* SERVER in HANDOFF: grant word (seq + hint) for the release */
    struct ncl_data_ctx dc; /* protected data (data layer, design §2.1) */
    /* keep (design §3.6). Holder-only unless marked: */
    ncl_line_t *want;     /* the lock's want line: any node writes word 0 */
    ncl_line_t *keeper;   /* the lock's keeper line: word 0 = node + 1 of the node whose run
                             keeps the lock, 0 = none (written only by the global holder) */
    _Atomic int kept;     /* the node holds the global lock and no local thread holds it
                             (set by a keeping release, cleared by the next local acquirer;
                             read by the sweeper) */
    _Atomic int revoke;   /* set by the sweeper (submutex busy, a request seen): the next
                             release departs */
    _Atomic uint64_t kept_since; /* ns of the keeping release (the sweeper's lease) */
    _Atomic int want_base_set;   /* 0 at each run's first keep; the sweeper then records */
    uint64_t want_base;          /* ...the want value it reads first (sweeper only) */
    int kslot;            /* index in the node's kept set while this run keeps, else -1 */
    int keep_hits;        /* acquisitions served from the kept lock in this run */
    int keep_skip, keep_bo; /* backoff: releases left not to keep, its exponent */
    struct ncl_node_stats st;
} NCL_ALIGNED(NCL_CACHELINE);

int ncl_wb_overlap = 1;              /* see ncl_release */
static struct ncl_hdr *hdr;          /* in shared meta */
static struct ncl_sys_cfg cfg;       /* node-local copy */

/* One node's node-local state. A process normally holds one node; with several
 * nodes in one process (ncl_node_attach called once per node: the pthread
 * interposition library) each has its own, and every thread belongs to one. */
struct ncl_node_ctx {
    int node;
    struct ncl_local_lock *local;  /* [nlocks] */
    struct ncl_rx_node rxn;        /* REACTIVE node-wide state */
    /* g1 sweeper */
    pthread_t sweeper_tid;
    int sweeper_on;
    _Atomic int sweeper_stop;
    struct ncl_base_stats sweep_st; /* written by the sweeper only; read after join */
    struct ncl_qnode sweep_q;       /* the sweeper's (or detach's) submutex queue node */
    /* keep (design §3.6) */
#define KEEP_SET 256
#define KEEP_WAIT 64
    _Atomic int kset[KEEP_SET];   /* locks + 1 whose current run keeps (0 = free) */
    _Atomic int kwait[KEEP_WAIT]; /* locks + 1 a local thread is acquiring globally */
    _Atomic int kwait_req[KEEP_WAIT]; /* the sweeper requested that wait's lock from a keeper */
    _Atomic uint64_t want_seq;    /* this node's want values */
    /* g2 lease scan */
    _Atomic uint64_t hot_scan_at;
    _Atomic int hot_scanning;
    _Atomic uint64_t hot_lease_frees; /* merged into ncl_node_stats */
    size_t local_bytes;               /* the mapping of local[] */
};
static struct ncl_node_ctx *ctxs[NCL_MAX_NODES]; /* nodes attached in this process */
static struct ncl_local_lock *local_setup(struct ncl_node_ctx *C, int l);

/* Node C's state of lock l, set up at its first use. */
static inline struct ncl_local_lock *local_get(struct ncl_node_ctx *C, int l)
{
    struct ncl_local_lock *L = &C->local[l];
    if (NCL_LIKELY(atomic_load_explicit(&L->ready, memory_order_acquire) == 2))
        return L;
    return local_setup(C, l);
}
/* Lock l's state if node C has used it, else NULL (sweepers, detach, stats). */
static inline struct ncl_local_lock *local_used(struct ncl_node_ctx *C, int l)
{
    struct ncl_local_lock *L = &C->local[l];
    return atomic_load_explicit(&L->ready, memory_order_acquire) == 2 ? L : NULL;
}
static int nattached;
static struct ncl_node_ctx *proc_ctx; /* the first one */
/* The node of the calling thread's last acquisition (ncl_release has no thread
 * argument); initial-exec: no __tls_get_addr call in a preloaded library. */
static __thread struct ncl_node_ctx *cur_ctx __attribute__((tls_model("initial-exec")));
static inline struct ncl_node_ctx *rel_ctx(void) { return cur_ctx ? cur_ctx : proc_ctx; }
static int node_attach_ctx(int node_id);
static int is_server(void) { return cfg.alg == NCL_ALG_SERVER || ncl_alg_fastsrv_like(cfg.alg); }
/* Modes with local cohort passing (Phase 2a and 2b). */
static int cohort(void) { return cfg.mode == NCL_MODE_LOCAL || cfg.mode == NCL_MODE_HANDOFF; }

/* MODE_HANDOFF lines appended to each lock's base-algorithm blocks: meta
 * (owner, or the chain's succ[] ring, read one entry at a time) and scan
 * (announce[]). */
static size_t handoff_lines(const struct ncl_sys_cfg *c, int P)
{
    (void)P;
    if (c->mode != NCL_MODE_HANDOFF)
        return 0;
    if (c->alg == NCL_ALG_SERVER)
        return ncl_srv_chain_lines(c); /* succ[] ring */
    /* owner, and with --wait own grant[P]: each waiter's grant word on a line of its own.
     * It used to be word 1 of the waiter's announce line; that line then had two writers,
     * and a waiter's announce writeback that lands word by word (CXL does not promise
     * 64-byte write atomicity) can overwrite a grant written between its words with its
     * stale copy: a lost handoff, every node waiting (kv_emu_split_handoff_affinity hung
     * ~1 run in 10 on emu, which writes a line back word by word). */
    return 1 + (c->handoff_wait == NCL_WAIT_OWN && !c->debug_grant_line ? (size_t)P : 0);
}
/* keep: the want and keeper lines, after the base and handoff lines. */
static size_t keep_lines(const struct ncl_sys_cfg *c) { return c->keep ? 2 : 0; }
static size_t handoff_scan_lines(const struct ncl_sys_cfg *c, int P)
{
    if (c->mode != NCL_MODE_HANDOFF || c->alg == NCL_ALG_SERVER)
        return 0;
    return (size_t)P; /* announce[] */
}
/* The grant word of participant j (WAIT_OWN). */
static ncl_line_t *grant_line(struct ncl_local_lock *L, int j)
{
    return L->grant ? &L->grant[j] : &L->announce[j];
}
static int grant_word(const struct ncl_local_lock *L) { return L->grant ? 0 : 1; }
static uint64_t grant_load(struct ncl_local_lock *L, int j)
{
    return ncl_uc_load_w(grant_line(L, j), grant_word(L));
}
static void grant_store(struct ncl_local_lock *L, int j, uint64_t v)
{
    ncl_uc_store_w(grant_line(L, j), grant_word(L), v);
}
#define OWNER_FREE 0ull
/* HANDOFF_OPTS GRANT: owner value while held (never equal to a node + 1). */
#define OWNER_HELD ((uint64_t)NCL_MAX_PARTICIPANTS + 1)

static size_t round_line(size_t n) { return (n + NCL_CACHELINE - 1) & ~(size_t)(NCL_CACHELINE - 1); }

const char *ncl_mode_name(ncl_mode_t m)
{
    switch (m) {
    case NCL_MODE_PHASE1: return "phase1";
    case NCL_MODE_LOCAL: return "local";
    case NCL_MODE_HANDOFF: return "handoff";
    }
    return "?";
}

static const struct { int bit; const char *name; } ho_names[] = {
    {NCL_HO_GRANT, "grant"}, {NCL_HO_CLEAR, "clear"}, {NCL_HO_SKIP, "skip"}};

int ncl_ho_opts_parse(const char *s, int *out)
{
    if (!strcmp(s, "none")) { *out = 0; return 0; }
    if (!strcmp(s, "all")) { *out = NCL_HO_ALL; return 0; }
    int v = 0;
    while (*s) {
        size_t n = strcspn(s, ",+");
        int k = 0, nk = (int)(sizeof ho_names / sizeof ho_names[0]);
        for (; k < nk; k++)
            if (strlen(ho_names[k].name) == n && !strncmp(s, ho_names[k].name, n))
                break;
        if (k == nk)
            return -1;
        v |= ho_names[k].bit;
        s += n;
        if (*s == ',' || *s == '+')
            s++;
    }
    *out = v;
    return v ? 0 : -1;
}

const char *ncl_ho_opts_name(int opts, char *buf)
{
    buf[0] = 0;
    for (size_t k = 0; k < sizeof ho_names / sizeof ho_names[0]; k++)
        if (opts & ho_names[k].bit) {
            if (buf[0])
                strcat(buf, "+");
            strcat(buf, ho_names[k].name);
        }
    return buf[0] ? buf : "none";
}

int ncl_mode_parse(const char *s, ncl_mode_t *out)
{
    if (!strcmp(s, "phase1")) *out = NCL_MODE_PHASE1;
    else if (!strcmp(s, "local")) *out = NCL_MODE_LOCAL;
    else if (!strcmp(s, "handoff")) *out = NCL_MODE_HANDOFF;
    else return -1;
    return 0;
}

static int sys_open(const struct ncl_sys_cfg *c, const char *path, int attach)
{
    ncl_hot_k = c->hot_slots; /* before the layout: it adds lines per lock */
    struct ncl_sys_cfg resolved = *c;
    if (resolved.handoff_opts == NCL_HO_DEFAULT) {
        /* Default: every --ho option that applies (docs/handoff.md). */
        int o = 0;
        if (c->mode == NCL_MODE_HANDOFF && c->alg != NCL_ALG_SERVER) {
            o = NCL_HO_CLEAR;
            if (c->handoff_wait == NCL_WAIT_OWN)
                o |= NCL_HO_GRANT;
            if (c->announce_place == NCL_ANNOUNCE_BEFORE)
                o |= NCL_HO_SKIP;
        }
        resolved.handoff_opts = o;
    }
    c = &resolved;
    if ((c->mode == NCL_MODE_LOCAL || c->mode == NCL_MODE_HANDOFF) && c->no_submutex) {
        fprintf(stderr, "ncl: mode %s needs the submutex (no ablation)\n", ncl_mode_name(c->mode));
        return -1;
    }
    if (c->mode == NCL_MODE_HANDOFF && ncl_alg_fastsrv_like(c->alg)) {
        fprintf(stderr, "ncl: mode handoff applies to lamport, tournament, hybrid (gate + "
                        "owner) and server (holder-to-waiter chain); not fastsrv (use -M local)\n");
        return -1;
    }
    if (c->handoff_wait != NCL_WAIT_OWN && c->handoff_wait != NCL_WAIT_OWNER) {
        fprintf(stderr, "ncl: bad handoff_wait %d\n", c->handoff_wait);
        return -1;
    }
    if (c->handoff_opts & ~NCL_HO_ALL) {
        fprintf(stderr, "ncl: bad handoff_opts %#x\n", c->handoff_opts);
        return -1;
    }
    if (c->handoff_opts && (c->mode != NCL_MODE_HANDOFF || c->alg == NCL_ALG_SERVER)) {
        fprintf(stderr, "ncl: handoff options (grant, clear, skip) apply to -M handoff with "
                        "a gate algorithm\n");
        return -1;
    }
    if ((c->handoff_opts & NCL_HO_GRANT) && c->handoff_wait != NCL_WAIT_OWN) {
        fprintf(stderr, "ncl: handoff option grant needs --wait own (the grant is the handoff)\n");
        return -1;
    }
    if ((c->handoff_opts & NCL_HO_SKIP) && c->announce_place != NCL_ANNOUNCE_BEFORE) {
        fprintf(stderr, "ncl: handoff option skip needs -G before (announce, then read owner)\n");
        return -1;
    }
    if (c->chain_lines && (c->chain_lines < 2 || c->chain_lines > NCL_SRV_CHAIN_MAX ||
                           (c->chain_lines & (c->chain_lines - 1)))) {
        fprintf(stderr, "ncl: chain window must be a power of two in [2, %d]\n", NCL_SRV_CHAIN_MAX);
        return -1;
    }
    if (c->announce_place != NCL_ANNOUNCE_BEFORE && c->announce_place != NCL_ANNOUNCE_INSIDE) {
        fprintf(stderr, "ncl: bad announce_place %d\n", c->announce_place);
        return -1;
    }
    if (c->pick_policy != NCL_PICK_ADAPTIVE && c->pick_policy != NCL_PICK_SCAN) {
        fprintf(stderr, "ncl: bad pick_policy %d\n", c->pick_policy);
        return -1;
    }
    if (c->emu_wb_tear_ns && !(c->backend == NCL_BACKEND_EMU && c->meta_split)) {
        fprintf(stderr, "ncl: --emu-wb-tear applies to -b emu -U split only\n");
        return -1;
    }
    if (c->emu_word_wb && !(c->backend == NCL_BACKEND_EMU && c->meta_split)) {
        fprintf(stderr, "ncl: --emu-word-wb applies to -b emu -U split only\n");
        return -1;
    }
    if ((c->debug_skip_meta_wb || c->debug_skip_meta_inv) && !c->meta_split) {
        fprintf(stderr, "ncl: --skip-meta-wb/--skip-meta-inv apply to the split layout only\n");
        return -1;
    }
    if (ncl_fast_release == NCL_FASTREL_ALWAYS &&
        (c->alg == NCL_ALG_HYBRID || c->alg == NCL_ALG_FASTSRV)) {
        fprintf(stderr, "ncl: -F always (unconditional reopen) is unsafe for %s (splitter reset "
                        "race, docs/hybrid.md); it applies to ak only\n", ncl_alg_name(c->alg));
        return -1;
    }
    if (c->alg_per_lock && c->alg != NCL_ALG_LAMPORT && c->alg != NCL_ALG_TOURNAMENT) {
        fprintf(stderr, "ncl: per-lock algorithms: the default must be lamport or tournament\n");
        return -1;
    }
    if (c->nnodes < 1 || c->nnodes > NCL_MAX_NODES || c->nlocks < 1) {
        fprintf(stderr, "ncl: bad nnodes=%d / nlocks=%d\n", c->nnodes, c->nlocks);
        return -1;
    }
    if (c->alg == NCL_ALG_BAKERY && (ncl_bakery_arity < 0 || ncl_bakery_arity == 1)) {
        fprintf(stderr, "ncl: --bakery-arity must be 0 (flat) or >= 2\n");
        return -1;
    }
    if (c->alg == NCL_ALG_PTHREAD && c->backend != NCL_BACKEND_COHERENT) {
        /* A futex mutex needs coherent cross-node atomics: the reference point
         * "if coherent atomics existed", not a lock for non-coherent memory.
         * On uc it would fall back to x86 bus locks, which says nothing about
         * CXL. */
        fprintf(stderr, "ncl: pthread is a coherent-memory baseline: use -b coherent\n");
        return -1;
    }
    if (c->alg == NCL_ALG_PTHREAD && c->mode != NCL_MODE_PHASE1) {
        /* Cohort passing would unlock the mutex from a thread that did not lock
         * it (undefined for pthread mutexes); the gate + owner handoff needs no
         * base lock. */
        fprintf(stderr, "ncl: pthread runs in phase1 mode only\n");
        return -1;
    }
    if (c->retain && ((c->alg != NCL_ALG_TOURNAMENT && c->alg != NCL_ALG_REACTIVE && !c->alg_per_lock) ||
                      c->mode == NCL_MODE_HANDOFF || c->no_submutex)) {
        fprintf(stderr, "ncl: retain: tournament or reactive, phase1 or local mode, with the submutex\n");
        return -1;
    }
    /* With per-lock algorithms, g2 runs on the tournament locks (cfg.retain covers them). */
    if (c->hot_slots && (!c->retain ||
                         (c->alg != NCL_ALG_TOURNAMENT && c->alg != NCL_ALG_REACTIVE && !c->alg_per_lock) ||
                         ncl_tour_hot_probe || c->hot_slots < 2 || c->hot_slots > 32 ||
                         (c->hot_slots & (c->hot_slots - 1)))) {
        fprintf(stderr, "ncl: --hot K: -a tournament|reactive --retain (or per-lock algorithms "
                        "with --retain), K a power of 2 in 2..32, not with --hot-probe\n");
        return -1;
    }
    int server = c->alg == NCL_ALG_SERVER || ncl_alg_fastsrv_like(c->alg);
    if (server && c->no_submutex) {
        fprintf(stderr, "ncl: %s needs the local submutex (no ablation)\n", ncl_alg_name(c->alg));
        return -1;
    }
    if (c->keep && (c->mode != NCL_MODE_LOCAL || c->no_submutex || c->retain || server ||
                    c->alg == NCL_ALG_PTHREAD)) {
        fprintf(stderr, "ncl: --keep: local mode (-M local) with the submutex, not with --retain, "
                        "the servers or pthread\n");
        return -1;
    }
    int P = c->no_submutex ? c->nnodes * c->threads_per_node : c->nnodes;
    if (P < 1 || P > NCL_MAX_PARTICIPANTS) {
        fprintf(stderr, "ncl: %d participants exceeds NCL_MAX_PARTICIPANTS=%d\n", P,
                NCL_MAX_PARTICIPANTS);
        return -1;
    }

    size_t base_lines = ncl_base_nlines(c->alg, P), base_scan = ncl_base_nscan(c->alg, P);
    if (c->alg_per_lock) { /* room for either algorithm */
        size_t a = ncl_base_nlines(NCL_ALG_LAMPORT, P), b = ncl_base_nlines(NCL_ALG_TOURNAMENT, P);
        size_t sa = ncl_base_nscan(NCL_ALG_LAMPORT, P), sb = ncl_base_nscan(NCL_ALG_TOURNAMENT, P);
        base_lines = a > b ? a : b;
        base_scan = sa > sb ? sa : sb;
    }
    if (c->pad_lines < 0 || c->pad_lines > 1024) {
        fprintf(stderr, "ncl: pad_lines must be in [0, 1024]\n");
        return -1;
    }
    size_t lines_per_lock = base_lines + handoff_lines(c, P) + keep_lines(c) + (size_t)c->pad_lines;
    size_t scan_per_lock = base_scan + handoff_scan_lines(c, P);
    if (!c->raw_layout) {
        /* Stride rule: avoid per-lock strides that are multiples of 512 B (8 lines),
         * keeping even counts even. */
        if (lines_per_lock % 8 == 0)
            lines_per_lock += 2;
        if (scan_per_lock && scan_per_lock % 8 == 0)
            scan_per_lock += 2;
    }
    size_t hdr_sz = round_line(sizeof(struct ncl_hdr));
    size_t descs_sz = round_line(sizeof(struct ncl_lock_desc) * (size_t)c->nlocks);
    size_t locks_sz = lines_per_lock * NCL_CACHELINE * (size_t)c->nlocks;
    size_t user_sz = c->user_meta_lines * NCL_CACHELINE;
    size_t done_sz = (size_t)c->nnodes * NCL_CACHELINE;
    ncl_off_t srv_off = hdr_sz + descs_sz + locks_sz + user_sz + done_sz;
    struct ncl_srv_layout srv;
    memset(&srv, 0, sizeof srv);
    size_t srv_sz = 0;
    size_t slocks_sz = scan_per_lock * NCL_CACHELINE * (size_t)c->nlocks;
    size_t srv_scan_sz = 0;
    /* Condition variables (cond.c): one line per node each, single writer, in the scan
     * region (read in batches); same stride rule as the lock blocks. */
    size_t cond_stride = (size_t)c->nnodes;
    if (!c->raw_layout && cond_stride % 8 == 0)
        cond_stride += 2;
    if (c->nconds < 0) {
        fprintf(stderr, "ncl: nconds must be >= 0\n");
        return -1;
    }
    size_t conds_sz = cond_stride * NCL_CACHELINE * (size_t)c->nconds;
    /* Barriers (barrier.c): two lines per node each (even and odd episodes). */
    size_t bar_stride = 2 * (size_t)c->nnodes;
    if (!c->raw_layout && bar_stride % 8 == 0)
        bar_stride += 2;
    if (c->nbarriers < 0) {
        fprintf(stderr, "ncl: nbarriers must be >= 0\n");
        return -1;
    }
    conds_sz += bar_stride * NCL_CACHELINE * (size_t)c->nbarriers;
    if (server && !(srv_sz = ncl_srv_layout(c, &srv, srv_off, slocks_sz + conds_sz, &srv_scan_sz)))
        return -1;

    struct ncl_mem_cfg mc = {
        .backend = c->backend,
        .meta_size = srv_off + srv_sz,
        .scan_size = slocks_sz + conds_sz + srv_scan_sz,
        .meta_split = c->meta_split,
        .data_size = c->data_size,
        .base_addr = c->base_addr,
        .dev_lat_ns = c->dev_lat_ns,
        .mem_node = c->mem_node,
        .path = path,
        .attach = attach,
    };
    ncl_cpus_init(); /* before threads pin (default = this process's affinity) */
    if (ncl_mem_init(&mc) < 0)
        return -1;

    if (attach) {
        /* Same command line, same layout: check it against the creator's. */
        ncl_mem_node_attach(); /* drop stale cached copies before reading the header */
        hdr = (struct ncl_hdr *)ncl_meta_ptr(0);
        if (hdr->magic != NCL_MAGIC) {
            fprintf(stderr, "ncl: %s: shared region not initialized\n", path);
            goto bad;
        }
        if (hdr->cfg.app_tag != c->app_tag || hdr->participants != P ||
            hdr->lines_per_lock != lines_per_lock || hdr->scan_per_lock != scan_per_lock ||
            hdr->cfg.nnodes != c->nnodes || hdr->cfg.nlocks != c->nlocks ||
            hdr->cfg.alg != c->alg || hdr->cfg.mode != c->mode ||
            hdr->cfg.backend != c->backend || hdr->srv.grant_off != srv.grant_off ||
            hdr->cfg.nconds != c->nconds || hdr->cond_stride != cond_stride ||
            hdr->cfg.nbarriers != c->nbarriers || hdr->bar_stride != bar_stride) {
            fprintf(stderr, "ncl: %s was created with a different configuration (command "
                            "line); every node must be started with the creator's\n", path);
            goto bad;
        }
        cfg = hdr->cfg;
        return 0;
    bad:
        hdr = NULL;
        ncl_mem_fini();
        return -1;
    }

    /* The region starts zeroed: all flags/turns/x/y = 0 = initial state. */
    hdr = (struct ncl_hdr *)ncl_meta_ptr(0);
    hdr->cfg = *c;
    hdr->participants = P;
    hdr->lines_per_lock = lines_per_lock;
    hdr->scan_per_lock = scan_per_lock;
    hdr->base_lines = base_lines;
    hdr->base_scan = base_scan;
    hdr->slocks_off = 0;
    hdr->descs_off = hdr_sz;
    hdr->locks_off = hdr_sz + descs_sz;
    hdr->user_off = hdr_sz + descs_sz + locks_sz;
    hdr->done_off = hdr->user_off + user_sz;
    hdr->conds_off = slocks_sz;
    hdr->cond_stride = cond_stride;
    hdr->bars_off = slocks_sz + cond_stride * NCL_CACHELINE * (size_t)c->nconds;
    hdr->bar_stride = bar_stride;
    hdr->srv = srv;
    {
        struct ncl_lock_desc *d = (struct ncl_lock_desc *)ncl_meta_ptr(hdr->descs_off);
        for (int l = 0; l < c->nlocks; l++)
            d[l].alg = c->alg;
    }
    for (int l = 0; l < c->nlocks; l++)
        if (ncl_base_init_shared(c->alg, (ncl_line_t *)ncl_meta_ptr(hdr->locks_off) +
                                             (size_t)l * lines_per_lock) < 0)
            return -1;
    ncl_fence();
    hdr->magic = NCL_MAGIC;
    ncl_fence();
    cfg = *c;
    return 0;
}

int ncl_sys_create(const struct ncl_sys_cfg *c, const char *path) { return sys_open(c, path, 0); }
int ncl_sys_attach(const struct ncl_sys_cfg *c, const char *path) { return sys_open(c, path, 1); }
void ncl_sys_publish(void) { ncl_mem_publish(); }

void ncl_sys_destroy(void)
{
    for (int n = 0; n < NCL_MAX_NODES; n++)
        if (ctxs[n]) {
            munmap(ctxs[n]->local, ctxs[n]->local_bytes);
            free(ctxs[n]);
            ctxs[n] = NULL;
        }
    nattached = 0;
    proc_ctx = NULL;
    cur_ctx = NULL;
    hdr = NULL;
    ncl_mem_fini();
}

int ncl_lock_set_data(int lock, ncl_off_t off, size_t len)
{
    if (lock < 0 || lock >= cfg.nlocks)
        return -1;
    if (off % NCL_CACHELINE) {
        /* A writeback covers whole lines; unaligned ranges would let two
         * locks clobber each other's data (design §2 rule 2). */
        fprintf(stderr, "ncl: lock %d data offset %#lx not line-aligned\n", lock,
                (unsigned long)off);
        return -1;
    }
    if (off + len > ncl_mem.data_size)
        return -1;
    struct ncl_lock_desc *d = (struct ncl_lock_desc *)ncl_meta_ptr(hdr->descs_off);
    d[lock].data_off = off;
    d[lock].data_len = len;
    ncl_fence();
    return 0;
}

int ncl_lock_set_alg(int lock, ncl_alg_t alg)
{
    if (!hdr || lock < 0 || lock >= cfg.nlocks || !cfg.alg_per_lock ||
        (alg != NCL_ALG_LAMPORT && alg != NCL_ALG_TOURNAMENT)) {
        fprintf(stderr, "ncl: ncl_lock_set_alg(%d, %s): needs alg_per_lock and lamport or "
                        "tournament\n", lock, ncl_alg_name(alg));
        return -1;
    }
    /* Both start all-zero, so no ncl_base_init_shared. */
    struct ncl_lock_desc *d = (struct ncl_lock_desc *)ncl_meta_ptr(hdr->descs_off);
    d[lock].alg = (int32_t)alg;
    ncl_fence();
    return 0;
}

int ncl_lock_set_reactive_mode(int lock, int mode)
{
    if (!hdr || lock < 0 || lock >= cfg.nlocks || cfg.alg != NCL_ALG_REACTIVE) {
        fprintf(stderr, "ncl: ncl_lock_set_reactive_mode: needs -a reactive\n");
        return -1;
    }
    ncl_line_t *mb = (ncl_line_t *)ncl_meta_ptr(hdr->locks_off) + (size_t)lock * hdr->lines_per_lock;
    ncl_base_reactive_set_mode(mb, hdr->participants, mode);
    return 0;
}

ncl_alg_t ncl_lock_alg(int lock)
{
    const struct ncl_lock_desc *d = (const struct ncl_lock_desc *)ncl_meta_ptr(hdr->descs_off);
    return (ncl_alg_t)d[lock].alg;
}

/* ---- prefix-retention sweeper (design §4g g1) -----------------------------
 * One thread per node. It polls the opposing flags of every kept level of this
 * node's locks in batches, without any claim (kept_levels read unlocked may be
 * stale: that only makes it look at the wrong lines). On a waiter or an expired
 * lease it try-locks the lock's submutex: the submutex is the lease, so a drop
 * never overlaps a thread climbing from its kept levels. Holding it, it drops
 * every kept level (kept_levels may have changed since the poll) and unlocks
 * plainly; global_held is 0 whenever the submutex is free, so the next thread
 * knows it holds nothing globally. If the try-lock fails, a thread is in or
 * entering the protocol and its acquire or release check finds the waiter. */

int ncl_retain_poll_us = 10, ncl_retain_lease_us = 1000;

int ncl_retain_opt(const char *opt, const char *arg)
{
    char *end;
    if (!strcmp(opt, "check")) {
        if (!strcmp(arg, "acquire")) ncl_retain_check = NCL_RETAIN_CHECK_ACQUIRE;
        else if (!strcmp(arg, "release")) ncl_retain_check = NCL_RETAIN_CHECK_RELEASE;
        else if (!strcmp(arg, "none")) ncl_retain_check = 0;
        else { fprintf(stderr, "--retain-check: acquire|release|none\n"); return -1; }
        return 0;
    }
    if (!strcmp(opt, "poll") && !strcmp(arg, "off")) {
        ncl_retain_poll_us = -1;
        return 0;
    }
    long v = strtol(arg, &end, 10);
    if (*end || v < 0 || v > 100000000) {
        fprintf(stderr, "--retain-%s: a number >= 0%s\n", opt, !strcmp(opt, "poll") ? " or off" : "");
        return -1;
    }
    if (!strcmp(opt, "poll")) ncl_retain_poll_us = (int)v;
    else if (!strcmp(opt, "lease")) ncl_retain_lease_us = (int)v;
    else if (!strcmp(opt, "max")) ncl_retain_max = (int)v;
    else if (!strcmp(opt, "probe")) ncl_retain_probe = (int)v;
    else return -1;
    return 0;
}

static unsigned hot_delay_ns;

int ncl_hot_opt(struct ncl_sys_cfg *c, const char *opt, const char *arg)
{
    if (!strcmp(opt, "admit")) {
        if (!strcmp(arg, "cap")) ncl_hot_admit_always = 0;
        else if (!strcmp(arg, "always")) ncl_hot_admit_always = 1;
        else {
            fprintf(stderr, "--hot-admit: cap or always\n");
            return -1;
        }
        return 0;
    }
    char *end;
    long v = strtol(arg, &end, 10);
    if (*end || v < 0 || v > 100000000) {
        fprintf(stderr, "--%s: a number >= 0\n", !strcmp(opt, "slots") ? "hot" : opt);
        return -1;
    }
    if (!strcmp(opt, "slots")) c->hot_slots = (int)v;
    else if (!strcmp(opt, "window")) ncl_hot_window_us = (int)v;
    else if (!strcmp(opt, "lease")) ncl_hot_lease_us = (int)v;
    else if (!strcmp(opt, "debug")) ncl_debug_hot = (int)v;
    else if (!strcmp(opt, "delay")) hot_delay_ns = (unsigned)v;
    else return -1;
    return 0;
}

const char *ncl_hot_describe(char *buf, size_t n)
{
    if (!cfg.hot_slots)
        snprintf(buf, n, "-");
    else
        snprintf(buf, n, "k%d/win%d/lease%d/%s", cfg.hot_slots, ncl_hot_window_us,
                 ncl_hot_lease_us, ncl_hot_admit_always ? "always" : "cap");
    return buf;
}

const char *ncl_retain_describe(char *buf, size_t n)
{
    if (!cfg.retain) {
        snprintf(buf, n, "-");
        return buf;
    }
    static const char *const ck[] = {"none", "acquire", "release", "both"}; /* both: library only */
    char poll[16];
    if (ncl_retain_poll_us < 0)
        snprintf(poll, sizeof poll, "off");
    else
        snprintf(poll, sizeof poll, "%d", ncl_retain_poll_us);
    snprintf(buf, n, "%s/poll%s/lease%d/max%d/probe%d", ck[ncl_retain_check & 3], poll,
             ncl_retain_lease_us, ncl_retain_max, ncl_retain_probe);
    return buf;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sweep_drop(struct ncl_node_ctx *C, int l, int lease, int waiter)
{
    struct ncl_local_lock *L = &C->local[l];
    if (NCL_UNLIKELY(ncl_debug_retain & 1)) {
        ncl_tour_drop(&L->base, C->node, 1, waiter, &C->sweep_st); /* UNSAFE: races a re-entering thread */
    } else {
        if (!ncl_sub_trylock(&L->sub, &C->sweep_q)) {
            NCL_STAT(C->sweep_st.ret_sweep_busy++);
            return;
        }
        if (L->global_held) {
            fprintf(stderr, "ncl: sweeper: free submutex with the global lock held\n");
            abort();
        }
        ncl_tour_drop(&L->base, C->node, 1, waiter, &C->sweep_st);
        ncl_sub_unlock(&L->sub);
    }
    if (lease)
        NCL_STAT(C->sweep_st.ret_lease_drops++);
    else
        NCL_STAT(C->sweep_st.ret_sweep_drops++);
}

static void *sweeper_main(void *arg)
{
    struct ncl_node_ctx *C = arg;
    struct ncl_local_lock *local = C->local;
    enum { CHUNK = 64 };
    ncl_line_t *ls[CHUNK];
    uint64_t v[CHUNK];
    int lk[CHUNK]; /* lock of each line */
    int lv[CHUNK]; /* its level */
    const uint64_t lease_ns = (uint64_t)ncl_retain_lease_us * 1000u;
    while (!atomic_load_explicit(&C->sweeper_stop, memory_order_relaxed)) {
        int n = 0, last_waiter = -1;
        uint64_t now = now_ns();
        for (int l = 0; l <= cfg.nlocks; l++) {
            int k = 0;
            if (l < cfg.nlocks)
                k = atomic_load_explicit(&local[l].base.kept_levels, memory_order_relaxed);
            /* Flush the batch when full or at the end. */
            if (n && (n + k > CHUNK || l == cfg.nlocks)) {
                NCL_STAT(C->sweep_st.ret_sweep_polls++);
                ncl_uc_load_many(ls, n, v);
                for (int x = 0; x < n; x++)
                    if (v[x] && lk[x] != last_waiter) {
                        last_waiter = lk[x]; /* lines are level 1 first: the lowest waiter */
                        sweep_drop(C, lk[x], 0, lv[x]);
                    }
                n = 0;
            }
            if (!k)
                continue;
            if (now - atomic_load_explicit(&local[l].base.kept_since, memory_order_relaxed) >=
                lease_ns) {
                sweep_drop(C, l, 1, 0);
                continue;
            }
            if (k > CHUNK)
                k = CHUNK;
            ncl_tour_kept_lines(&local[l].base, C->node, k, ls + n);
            for (int x = 0; x < k; x++) {
                lk[n + x] = l;
                lv[n + x] = x + 1;
            }
            n += k;
        }
        if (ncl_retain_poll_us > 0) {
            struct timespec ts = {ncl_retain_poll_us / 1000000,
                                  (long)(ncl_retain_poll_us % 1000000) * 1000};
            nanosleep(&ts, NULL);
        } else {
            sched_yield();
        }
    }
    return NULL;
}

/* ---- keep (design §3.6) ------------------------------------------------------
 * A release without a local waiter may keep the global lock: the node stays its owner
 * (global_held) with the submutex free, and a later local acquisition takes the local
 * handoff path. While a run keeps, the lock's keeper line names the node (written by the
 * global holder only: set at the run's first keep, cleared before its global release).
 * A node waiting in a global acquisition has its sweeper read the keeper lines of the
 * locks it waits for at every poll and, while another node keeps one, write a fresh value
 * to that lock's want line (any node writes it; one word in a line of its own). The keeper's sweeper
 * reads the want lines of its kept locks; a value other than the one it read first after
 * the run started keeping is a request. It then try-locks the submutex and does the
 * deferred global release (data writeback, base unlock); if a local thread holds or waits
 * for the submutex it sets `revoke` and that thread's release departs. A kept lock not
 * acquired for ncl_keep_lease_us is released the same way. Safety rests on the submutex:
 * only its holder touches the global lock. A run that kept but served no acquisition
 * ended by another node's request with few acquisitions served doubles the lock's backoff
 * (releases not kept at this node, up to 16384). Not
 * model-checked. */
/* Poll 1 us (CXL apps 2026-12-06 09:41: at 5 us raytrace ran 1.5x slower with keep; local
 * acquisitions piled up while a requester waited, so the backoff never engaged). */
int ncl_keep_poll_us = 1, ncl_keep_lease_us = 200, ncl_debug_keep = 0;
/* --keep-min-hits: a run ended by a request with fewer hits doubles the lock's backoff
 * (8; 0 = never back off). Pooled C5022 device, 2026-12-09: two busy nodes at 16x3 end
 * their runs after ~7 hits, so the backoff keeps keep off (on one host and on four). */
int ncl_keep_min_hits = 8;
/* Sweeper pinning (CXL 2026-12-07 09:57: with unpinned sweepers a run ended when its
 * node's sweeper happened to run; node fairness 0.21 at 32x2, one lock; dev box 8x1, one
 * lock, sweeper never sleeping: 0.45 unpinned, 0.98 pinned). The holder check is off by
 * default: with every node on one lock it ends every run at once, so keep no longer
 * batches (dev box 8x1: 7.4M acq/s, fairness 0.98 without it; 1.7M, as without keep,
 * with it). */
int ncl_keep_holder = 0, ncl_keep_pin = 1, ncl_keep_pin_tpn = 0, ncl_keep_spin = 0;
int ncl_keep_pin_lo = 0, ncl_keep_pin_hi = 0; /* hi > lo: only nodes lo..hi-1 here, slots from 0 */
static int keep_cpus[NCL_MAX_NODES], keep_ncpus; /* ncl_keep_pin 2: --keep-pin cpus:LIST */

int ncl_keep_opt(const char *opt, const char *arg)
{
    if (!strcmp(opt, "poll") && !strcmp(arg, "off")) {
        ncl_keep_poll_us = -1;
        return 0;
    }
    if (!strcmp(opt, "pin") && !strncmp(arg, "cpus:", 5)) {
        int n = 0;
        for (const char *p = arg + 5; *p;) {
            char *end;
            long a = strtol(p, &end, 10), b = a;
            if (end == p)
                goto badcpus;
            if (*end == '-') {
                const char *q = end + 1;
                b = strtol(q, &end, 10);
                if (end == q || b < a)
                    goto badcpus;
            }
            for (long c = a; c <= b; c++) {
                if (n >= NCL_MAX_NODES || c < 0)
                    goto badcpus;
                keep_cpus[n++] = (int)c;
            }
            if (*end == ',')
                end++;
            else if (*end)
                goto badcpus;
            p = end;
        }
        if (!n)
            goto badcpus;
        keep_ncpus = n;
        ncl_keep_pin = 2;
        return 0;
    badcpus:
        fprintf(stderr, "--keep-pin cpus:LIST: e.g. cpus:60-91 (at most %d CPUs)\n", NCL_MAX_NODES);
        return -1;
    }
    if (!strcmp(opt, "wait")) {
        if (strcmp(arg, "sleep") && strcmp(arg, "pause")) {
            fprintf(stderr, "--keep-wait: sleep or pause\n");
            return -1;
        }
        ncl_keep_spin = !strcmp(arg, "pause");
        return 0;
    }
    if (!strcmp(opt, "holder") || !strcmp(opt, "pin")) {
        const char *on = !strcmp(opt, "holder") ? "on" : "sibling";
        if (strcmp(arg, on) && strcmp(arg, !strcmp(opt, "holder") ? "off" : "none")) {
            fprintf(stderr, "--keep-%s: %s\n", opt, !strcmp(opt, "holder") ? "on or off" : "sibling or none");
            return -1;
        }
        *(!strcmp(opt, "holder") ? &ncl_keep_holder : &ncl_keep_pin) = !strcmp(arg, on);
        return 0;
    }
    char *end;
    long v = strtol(arg, &end, 10);
    if (*arg == 0 || *end || v < 0 || v > 100000000) {
        fprintf(stderr, "--keep-%s: a number >= 0%s\n", opt, !strcmp(opt, "poll") ? " or off" : "");
        return -1;
    }
    if (!strcmp(opt, "poll")) ncl_keep_poll_us = (int)v;
    else if (!strcmp(opt, "lease")) ncl_keep_lease_us = (int)v;
    else if (!strcmp(opt, "debug")) ncl_debug_keep = (int)v;
    else if (!strcmp(opt, "min-hits")) ncl_keep_min_hits = (int)v;
    else return -1;
    return 0;
}

const char *ncl_keep_describe(char *buf, size_t n)
{
    if (!cfg.keep) {
        snprintf(buf, n, "-");
        return buf;
    }
    char poll[16];
    if (ncl_keep_poll_us < 0)
        snprintf(poll, sizeof poll, "off");
    else
        snprintf(poll, sizeof poll, "%d", ncl_keep_poll_us);
    char minhits[24] = ""; /* only when not the default, so older CSVs still match */
    if (ncl_keep_min_hits != 8)
        snprintf(minhits, sizeof minhits, "/minhits%d", ncl_keep_min_hits);
    snprintf(buf, n, "poll%s/lease%d/%s/%s%s%s", poll, ncl_keep_lease_us,
             ncl_keep_holder ? "holder" : "noholder",
             ncl_keep_pin == 2 ? "cpus" : ncl_keep_pin ? "sibling" : "nopin",
             ncl_keep_spin ? "/pause" : "", minhits);
    return buf;
}

/* A fresh want value of node C (never 0, never repeated by C). */
static void keep_announce(struct ncl_node_ctx *C, struct ncl_local_lock *L, struct ncl_base_stats *st)
{
    uint64_t q = atomic_fetch_add_explicit(&C->want_seq, 1, memory_order_relaxed) + 1;
    ncl_uc_store(L->want, (q << 8) | (uint64_t)(C->node + 1));
    NCL_STAT(st->keep_announces++);
}

/* Holder (under the submutex, about to keep): has another node asked for the lock since
 * this node's last want store? The want word holds the last requester (node + 1 in its low
 * byte); this node wrote it at the start of its global acquisition, and a waiting node's
 * sweeper re-writes its own value every poll. */
static int keep_requested(struct ncl_node_ctx *C, struct ncl_local_lock *L)
{
    (void)C;
    if (L->kslot < 0 || !atomic_load_explicit(&L->want_base_set, memory_order_acquire))
        return 0; /* no keeper visible to waiters yet, or no base: nobody can have asked */
    return ncl_uc_load(L->want) != L->want_base;
}

/* CPU for node `node`'s sweeper (ncl_keep_pin): the SMT sibling of one of its worker CPUs
 * that no worker uses, else a CPU used by no worker and no other sweeper (the last such in
 * the list), else -1. */
int ncl_keep_sweeper_cpu[NCL_MAX_NODES] = {[0 ... NCL_MAX_NODES - 1] = -1};

static int keep_is_worker_cpu(int c, int nworkers)
{
    for (int k = 0; k < nworkers; k++)
        if (ncl_cpu_slot(k) == c)
            return 1;
    return 0;
}

static int keep_sweeper_cpu(int node)
{
    const int T = ncl_keep_pin_tpn > 0 ? ncl_keep_pin_tpn : (cfg.threads_per_node > 0 ? cfg.threads_per_node : 1);
    /* ncl_keep_pin_hi > lo (interposer, one process per host): this process holds nodes
     * lo..hi-1 only and their workers use slots from 0; plan for those nodes alone. */
    const int lo = ncl_keep_pin_hi > ncl_keep_pin_lo ? ncl_keep_pin_lo : 0;
    const int N = ncl_keep_pin_hi > ncl_keep_pin_lo ? ncl_keep_pin_hi - lo : cfg.nnodes;
    const int nworkers = N * T, ncpu = ncl_cpus_count();
    node -= lo;
    if (node < 0 || node >= N)
        return -1;
    int cpu[NCL_MAX_NODES];
    /* Pass 1: every node's first worker CPU whose sibling no worker uses. Siblings of
     * different nodes' workers differ, so these never collide. */
    for (int n = 0; n < N; n++) {
        cpu[n] = -1;
        for (int i = 0; i < T && cpu[n] < 0; i++) {
            int s = ncl_smt_sibling(ncl_cpu_slot(n * T + i));
            if (s >= 0 && !keep_is_worker_cpu(s, nworkers))
                cpu[n] = s;
        }
    }
    /* Pass 2: the rest get CPUs no worker and no pass-1 sweeper uses, from the END of the
     * list: a program's threads beyond the N*T workers are pinned to the slots after them
     * (the interposer: vips, ferret, streamcluster's extra threads), and in list order
     * the sweepers took exactly those CPUs (g1, no SMT siblings: CPUs 32-35 at 4x8, where
     * vips pins threads 32-34; the waits there found their CPU shared, 2026-12-12). */
    for (int n = 0, j = ncpu - 1; n < N; n++) {
        if (cpu[n] >= 0)
            continue;
        for (; j >= 0 && cpu[n] < 0; j--) {
            int c = ncl_cpu_slot(j), used = keep_is_worker_cpu(c, nworkers);
            for (int m = 0; m < N && !used; m++)
                used = cpu[m] == c;
            if (!used)
                cpu[n] = c;
        }
    }
    return cpu[node];
}

int ncl_keep_sweeper_cpu_plan(int node)
{
    if (!cfg.keep || !ncl_keep_pin)
        return -1;
    return ncl_keep_pin == 2 ? keep_cpus[node % keep_ncpus] : keep_sweeper_cpu(node);
}

/* Holder (under the submutex): put this run in the node's kept set; 0 if it is full. */
static int keep_insert(struct ncl_node_ctx *C, struct ncl_local_lock *L, int lock)
{
    for (int i = 0; i < KEEP_SET; i++) {
        int z = 0;
        if (atomic_load_explicit(&C->kset[i], memory_order_relaxed) == 0 &&
            atomic_compare_exchange_strong(&C->kset[i], &z, lock + 1)) {
            L->kslot = i;
            atomic_store_explicit(&L->want_base_set, 0, memory_order_relaxed);
            /* Waiting nodes post requests only while they see a keeper (the caller's
             * release fences before it unlocks the submutex). */
            ncl_uc_store(L->keeper, (uint64_t)(C->node + 1));
            return 1;
        }
    }
    return 0;
}

/* How a run that kept ended. Backoff (the lock's releases not kept at this node): a run
 * ended by another node's request with fewer than ncl_keep_min_hits acquisitions served
 * doubles it (that node waited for our sweeper: dev box 2026-12-06, streamcluster 4x4
 * ran 4x slower with ~3 hits per run); a run with that many resets it; a lease end
 * leaves it (nobody waited). */
enum { KEEP_END_OTHER, KEEP_END_WANT, KEEP_END_LEASE };
#define KEEP_MAX_BO 14 /* backoff up to 16384 releases (1024: streamcluster 16x1 still
                          ~750 waited-for requests per run, one per pair per 1024) */

/* Holder, at the global release that ends a run (under the submutex). */
static void keep_end(struct ncl_node_ctx *C, struct ncl_local_lock *L, int why,
                     struct ncl_base_stats *st)
{
    /* Always: a sweeper that read the kept set before the run ended may set revoke late. */
    atomic_store_explicit(&L->kept, 0, memory_order_relaxed);
    atomic_store_explicit(&L->revoke, 0, memory_order_relaxed);
    if (L->kslot < 0)
        return;
    /* Before the global release (every caller unlocks the base lock after this): a clear
     * landing after the next holder's keeper store would hide that holder's run from
     * waiters until its lease. */
    ncl_uc_store(L->keeper, 0);
    ncl_fence();
    atomic_store_explicit(&C->kset[L->kslot], 0, memory_order_release);
    L->kslot = -1;
    if (L->keep_hits == 0)
        NCL_STAT(st->keep_idle++);
    if (L->keep_hits >= ncl_keep_min_hits) {
        L->keep_bo = 0;
    } else if (why == KEEP_END_WANT) {
        if (L->keep_bo < KEEP_MAX_BO)
            L->keep_bo++;
        L->keep_skip = 1 << L->keep_bo;
    }
    L->keep_hits = 0;
}

/* Sweeper: release kept lock l for a request (lease = 0) or on lease expiry. */
static void keep_revoke(struct ncl_node_ctx *C, int l, int lease)
{
    struct ncl_local_lock *L = &C->local[l];
    const int nolock = NCL_UNLIKELY(ncl_debug_keep & 1); /* UNSAFE: races a local acquirer */
    if (!nolock && !ncl_sub_trylock(&L->sub, &C->sweep_q)) {
        if (!lease && !atomic_exchange_explicit(&L->revoke, 1, memory_order_relaxed))
            NCL_STAT(C->sweep_st.keep_forced++);
        return;
    }
    if (L->global_held && L->kslot >= 0 && (nolock || atomic_load_explicit(&L->kept, memory_order_relaxed))) {
        static const struct ncl_range none;
        if (!(ncl_debug_keep & 2)) /* UNSAFE without the writeback */
            ncl_data_release(&L->dc, &none, 0, 1, 0);
        L->global_held = 0;
        L->st.global_releases++;
        keep_end(C, L, lease ? KEEP_END_LEASE : KEEP_END_WANT, &C->sweep_st);
        ncl_base_unlock(&L->base, L->holder, L->path, &C->sweep_st);
        if (lease)
            NCL_STAT(C->sweep_st.keep_lease_revokes++);
        else
            NCL_STAT(C->sweep_st.keep_want_revokes++);
    }
    if (!nolock)
        ncl_sub_unlock(&L->sub);
}

static void *keep_sweeper_main(void *arg)
{
    struct ncl_node_ctx *C = arg;
    enum { CHUNK = 64 };
    ncl_line_t *ls[CHUNK];
    uint64_t v[CHUNK];
    int lk[CHUNK], ks[CHUNK];
    const uint64_t lease_ns = (uint64_t)ncl_keep_lease_us * 1000u;
    const uint64_t poll_cycles = ncl_ns_to_cycles((uint64_t)(ncl_keep_poll_us > 0 ? ncl_keep_poll_us : 0) * 1000u);
#ifdef PR_SET_TIMERSLACK
    prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0); /* nanosleep's default 50 us slack: 1 us */
#endif
    if (ncl_keep_pin) {
        int cpu = ncl_keep_sweeper_cpu_plan(C->node);
        if (cpu >= 0) {
            ncl_pin_self(cpu);
            ncl_keep_sweeper_cpu[C->node] = cpu;
        } else {
            fprintf(stderr, "ncl: keep sweeper of node %d: no CPU free of workers; unpinned\n", C->node);
        }
    }
    while (!atomic_load_explicit(&C->sweeper_stop, memory_order_relaxed)) {
        /* Our waiting acquisitions: a fresh request each poll while another node keeps
         * the lock (its keeper line; a keeper may have recorded our first request as its
         * base). Nothing is written while nobody keeps (CXL 2026-12-07 19:43: announcing
         * at every global acquisition and every poll cost 2-12% where nothing was kept). */
        {
            int n = 0;
            for (int i = 0; i <= KEEP_WAIT; i++) {
                int l = i < KEEP_WAIT ? atomic_load_explicit(&C->kwait[i], memory_order_relaxed) - 1 : -1;
                if (l >= 0) {
                    ls[n] = C->local[l].keeper;
                    ks[n] = i;
                    lk[n++] = l;
                }
                if (n && (n == CHUNK || i == KEEP_WAIT)) {
                    ncl_uc_load_many(ls, n, v);
                    for (int x = 0; x < n; x++)
                        if (v[x] != 0 && v[x] != (uint64_t)(C->node + 1)) {
                            keep_announce(C, &C->local[lk[x]], &C->sweep_st);
                            atomic_store_explicit(&C->kwait_req[ks[x]], 1, memory_order_relaxed);
                        }
                    n = 0;
                }
            }
        }
        /* Our kept locks: requests and leases. */
        int n = 0;
        for (int i = 0; i <= KEEP_SET; i++) {
            int l = i < KEEP_SET ? atomic_load_explicit(&C->kset[i], memory_order_acquire) - 1 : -1;
            if (l >= 0) {
                ls[n] = C->local[l].want;
                lk[n++] = l;
            }
            if (n && (n == CHUNK || i == KEEP_SET)) {
                NCL_STAT(C->sweep_st.keep_polls++);
                ncl_uc_load_many(ls, n, v);
                const uint64_t now = now_ns();
                for (int x = 0; x < n; x++) {
                    struct ncl_local_lock *L = &C->local[lk[x]];
                    if (!atomic_load_explicit(&L->want_base_set, memory_order_relaxed)) {
                        L->want_base = v[x];
                        atomic_store_explicit(&L->want_base_set, 1, memory_order_release);
                    } else if (v[x] != L->want_base) {
                        keep_revoke(C, lk[x], 0);
                    } else if (atomic_load_explicit(&L->kept, memory_order_relaxed) &&
                               now - atomic_load_explicit(&L->kept_since, memory_order_relaxed) >= lease_ns) {
                        keep_revoke(C, lk[x], 1);
                    }
                }
                n = 0;
            }
        }
        if (ncl_keep_poll_us > 0 && ncl_keep_spin) {
            /* --keep-wait pause: spin on pause until the next poll (no syscall, no timer
             * interrupt on the SMT sibling's core). */
            const uint64_t until = ncl_cycles() + poll_cycles;
            while (ncl_cycles() < until)
                ncl_cpu_relax();
        } else if (ncl_keep_poll_us > 0) {
            struct timespec ts = {ncl_keep_poll_us / 1000000, (long)(ncl_keep_poll_us % 1000000) * 1000};
            nanosleep(&ts, NULL);
        } else {
            sched_yield();
        }
    }
    return NULL;
}

/* g2 lease eviction (design §4g g2 trigger 1), piggybacked on global releases: at
 * most once per lease/4, one worker walks the locks where this node holds a hot slot
 * and frees those it has not acquired for a lease, after try-locking their submutex
 * (never blocks, so nesting it inside the released lock's submutex is safe). */
static void hot_lease_scan(struct ncl_node_ctx *C, int skip)
{
    if (!atomic_load_explicit(&ncl_hot_held, memory_order_relaxed))
        return; /* no node of this process holds a slot */
    const uint64_t now = ncl_cycles(), lease = ncl_hot_lease_cycles;
    if (now - atomic_load_explicit(&C->hot_scan_at, memory_order_relaxed) < lease / 4)
        return;
    if (atomic_exchange_explicit(&C->hot_scanning, 1, memory_order_acquire))
        return;
    atomic_store_explicit(&C->hot_scan_at, now, memory_order_relaxed);
    struct ncl_local_lock *local = C->local;
    static _Thread_local struct ncl_qnode q; /* scratch queue node of this worker */
    for (int l = 0; l < cfg.nlocks; l++) {
        if (!local_used(C, l))
            continue;
        struct ncl_base *b = &local[l].base;
        if (l == skip || atomic_load_explicit(&b->my_slot, memory_order_relaxed) < 0 ||
            now - atomic_load_explicit(&b->hot_last, memory_order_relaxed) <= lease)
            continue;
        if (NCL_UNLIKELY(ncl_debug_hot & 1)) {
            ncl_tour_hot_free(b, NULL); /* UNSAFE: races a worker choosing the hot path */
        } else {
            if (!ncl_sub_trylock(&local[l].sub, &q))
                continue; /* in use: keeps its slot */
            if (local[l].global_held) {
                fprintf(stderr, "ncl: hot lease: free submutex with the global lock held\n");
                abort();
            }
            ncl_tour_hot_free(b, NULL);
            ncl_sub_unlock(&local[l].sub);
        }
        atomic_fetch_add_explicit(&C->hot_lease_frees, 1, memory_order_relaxed);
    }
    atomic_store_explicit(&C->hot_scanning, 0, memory_order_release);
}

int ncl_node_attach(int node_id)
{
    hdr = (struct ncl_hdr *)ncl_meta_ptr(0);
    if (hdr->magic != NCL_MAGIC) {
        fprintf(stderr, "ncl: region not initialized\n");
        return -1;
    }
    cfg = hdr->cfg;
    if (node_id < 0 || node_id >= cfg.nnodes || ctxs[node_id])
        return -1;
    if (nattached) {
        /* Several nodes in one process share its memory: emu's private per-process
         * views and the per-process server state cannot model that. */
        if (ncl_mem.backend == NCL_BACKEND_EMU || is_server()) {
            fprintf(stderr, "ncl: several nodes in one process: not with emu or %s\n",
                    ncl_alg_name(cfg.alg));
            return -1;
        }
        return node_attach_ctx(node_id);
    }
    ncl_mem.debug_skip_meta_wb = cfg.debug_skip_meta_wb;
    ncl_mem.debug_skip_meta_inv = cfg.debug_skip_meta_inv;
    ncl_mem.emu_word_wb = cfg.emu_word_wb;
    ncl_mem.emu_wb_tear_cycles = ncl_ns_to_cycles(cfg.emu_wb_tear_ns);
    {
        struct ncl_data_cfg dc = {.precise = cfg.precise_data,
                                  .skip_wb = cfg.debug_skip_data_wb,
                                  .skip_inv = cfg.debug_skip_data_inv,
                                  .debug_precise = cfg.debug_precise};
        ncl_data_configure(&dc);
    }
    ncl_mem_node_attach();
    ncl_retain = cfg.retain;
    ncl_hot_k = cfg.hot_slots;
    ncl_debug_hot_delay = ncl_ns_to_cycles(hot_delay_ns);
    ncl_hot_window_cycles = ncl_ns_to_cycles((uint64_t)ncl_hot_window_us * 1000u);
    ncl_hot_lease_cycles = ncl_ns_to_cycles((uint64_t)ncl_hot_lease_us * 1000u);
    if (node_attach_ctx(node_id) < 0)
        return -1;
    ncl_line_t *blocks = (ncl_line_t *)ncl_meta_ptr(hdr->locks_off);
    ncl_line_t *sblocks = (ncl_line_t *)ncl_scan_ptr(hdr->slocks_off);
    if (is_server() && ncl_srv_node_start(&cfg, &hdr->srv, node_id, blocks, hdr->lines_per_lock,
                                          sblocks, hdr->scan_per_lock) < 0)
        return -1;
    return 0;
}

static struct ncl_local_lock *local_setup(struct ncl_node_ctx *C, int l)
{
    struct ncl_local_lock *L = &C->local[l];
    int z = 0;
    if (!atomic_compare_exchange_strong(&L->ready, &z, 1)) {
        while (atomic_load_explicit(&L->ready, memory_order_acquire) != 2)
            ncl_cpu_relax(); /* another thread of the node sets it up */
        return L;
    }
    const struct ncl_lock_desc *d = (const struct ncl_lock_desc *)ncl_meta_ptr(hdr->descs_off);
    ncl_line_t *mb = (ncl_line_t *)ncl_meta_ptr(hdr->locks_off) + (size_t)l * hdr->lines_per_lock;
    ncl_line_t *sb = (ncl_line_t *)ncl_scan_ptr(hdr->slocks_off) + (size_t)l * hdr->scan_per_lock;
    ncl_sub_init(&L->sub);
    ncl_base_bind(&L->base, (ncl_alg_t)d[l].alg, hdr->participants, mb, sb);
    ncl_base_set_node(&L->base, &C->rxn);
    if (cfg.mode == NCL_MODE_HANDOFF && !is_server()) {
        L->owner = mb + hdr->base_lines;
        L->announce = sb + hdr->base_scan;
        L->grant = cfg.handoff_wait == NCL_WAIT_OWN && !cfg.debug_grant_line
                       ? mb + hdr->base_lines + 1
                       : NULL;
        L->pw_next = (C->node + 1) % hdr->participants;
    }
    ncl_data_ctx_init(&L->dc, d[l].data_len ? ncl_data_ptr(d[l].data_off) : NULL, d[l].data_len);
    L->kslot = -1;
    if (cfg.keep) {
        L->want = mb + hdr->base_lines + handoff_lines(&cfg, hdr->participants);
        L->keeper = L->want + 1;
    }
    atomic_store_explicit(&L->ready, 2, memory_order_release);
    return L;
}

/* Node-local state of node_id (process-wide setup done by ncl_node_attach). */
static int node_attach_ctx(int node_id)
{
    struct ncl_node_ctx *C = aligned_alloc(NCL_CACHELINE, (sizeof *C + NCL_CACHELINE - 1) & ~(size_t)(NCL_CACHELINE - 1));
    if (!C)
        return -1;
    memset(C, 0, sizeof *C);
    C->node = node_id;
    /* Zero-filled and set up per lock at the node's first use of it (local_get): only
     * the pages of locks this node uses are backed (the interposer maps every mutex a
     * program initialises, fluidanimate over a million, and locks a fraction). */
    C->local_bytes = sizeof(struct ncl_local_lock) * (size_t)(cfg.nlocks ? cfg.nlocks : 1);
    void *local = mmap(NULL, C->local_bytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (local == MAP_FAILED) {
        free(C);
        return -1;
    }
#ifdef MADV_NOHUGEPAGE
    madvise(local, C->local_bytes, MADV_NOHUGEPAGE); /* else a 2 MB page per lock used */
#endif
    C->local = local;
    ctxs[node_id] = C;
    if (!nattached++)
        proc_ctx = C;
    if ((cfg.retain && ncl_retain_poll_us >= 0) || (cfg.keep && ncl_keep_poll_us >= 0)) {
        atomic_store(&C->sweeper_stop, 0);
        if (pthread_create(&C->sweeper_tid, NULL, cfg.keep ? keep_sweeper_main : sweeper_main, C))
            return -1;
        C->sweeper_on = 1;
    }
    return 0;
}

static ncl_line_t *done_line(int n) { return (ncl_line_t *)ncl_meta_ptr(hdr->done_off) + n; }

/* Every node of this process: stop its sweeper, give back what it keeps, mark it done. */
static void node_detach_ctx(struct ncl_node_ctx *C)
{
    struct ncl_local_lock *local = C->local;
    if (C->sweeper_on) {
        atomic_store(&C->sweeper_stop, 1);
        pthread_join(C->sweeper_tid, NULL);
        C->sweeper_on = 0;
    }
    /* g2: give back hot slots (no node waits on them; capacity only). */
    if (cfg.hot_slots)
        for (int l = 0; l < cfg.nlocks; l++)
            if (local_used(C, l) &&
                atomic_load_explicit(&local[l].base.my_slot, memory_order_relaxed) >= 0) {
                ncl_sub_lock(&local[l].sub, &C->sweep_q);
                ncl_tour_hot_free(&local[l].base, NULL);
                ncl_sub_unlock(&local[l].sub);
            }
    /* keep: release every kept lock: other nodes may be waiting for them. */
    if (cfg.keep)
        for (int l = 0; l < cfg.nlocks; l++) {
            struct ncl_local_lock *L = local_used(C, l);
            if (!L)
                continue;
            ncl_sub_lock(&L->sub, &C->sweep_q);
            if (L->global_held && L->kslot >= 0) {
                static const struct ncl_range none;
                ncl_data_release(&L->dc, &none, 0, 1, 0);
                L->global_held = 0;
                L->st.global_releases++;
                keep_end(C, L, KEEP_END_OTHER, &C->sweep_st);
                ncl_base_unlock(&L->base, L->holder, L->path, &C->sweep_st);
            }
            ncl_sub_unlock(&L->sub);
        }
    /* Drop every kept level: other nodes may be waiting on them. */
    if (cfg.retain)
        for (int l = 0; l < cfg.nlocks; l++)
            if (local_used(C, l) &&
                atomic_load_explicit(&local[l].base.kept_levels, memory_order_relaxed)) {
                ncl_sub_lock(&local[l].sub, &C->sweep_q);
                ncl_tour_drop(&local[l].base, C->node, 1, 0, NULL);
                ncl_sub_unlock(&local[l].sub);
            }
    ncl_uc_store(done_line(C->node), 1);
}

void ncl_node_detach(void)
{
    for (int n = 0; n < cfg.nnodes; n++)
        if (ctxs[n])
            node_detach_ctx(ctxs[n]);
    ncl_fence();
    /* Back off: a node with nothing to do (ncl_bench --active) waits here for the whole
     * run, and spinning would take a CPU and keep reading the device under the
     * measurement. Its latency only delays teardown. */
    for (int n = 0; n < cfg.nnodes; n++)
        for (unsigned spins = 0; !ncl_uc_load(done_line(n));)
            if (++spins < 1024) {
                ncl_cpu_relax();
            } else {
                struct timespec ts = {0, 100000}; /* 100 us */
                nanosleep(&ts, NULL);
            }
    if (is_server())
        ncl_srv_node_stop();
}

void ncl_thread_init(struct ncl_thread *t, int local_idx)
{
    if (nattached != 1) {
        fprintf(stderr, "ncl: ncl_thread_init with %d nodes in this process: use ncl_thread_init_node\n",
                nattached);
        abort();
    }
    ncl_thread_init_node(t, proc_ctx->node, local_idx);
}

int ncl_thread_init_node(struct ncl_thread *t, int node, int local_idx)
{
    if (node < 0 || node >= cfg.nnodes || !ctxs[node] || local_idx < 0 ||
        local_idx >= cfg.threads_per_node)
        return -1;
    memset(t, 0, sizeof *t);
    t->ctx = ctxs[node];
    t->node = node;
    t->local_idx = local_idx;
    t->participant = node * cfg.threads_per_node + local_idx;
    cur_ctx = ctxs[node];
    return 0;
}

static void check_owner(uint64_t o)
{
    if (o > (uint64_t)hdr->participants && o != OWNER_HELD) {
        fprintf(stderr, "ncl: corrupt owner word %#llx\n", (unsigned long long)o);
        abort();
    }
}

/* Design §3.3 acquire, caller holds the submutex. Returns the NCL_PATH_*:
 * the gate's base path if the owner was FREE, else NCL_PATH_GLOBAL_HANDOFF. */
uint64_t ncl_debug_grant_delay = 0;

static int handoff_acquire(struct ncl_local_lock *L, int me, struct ncl_base_stats *bst)
{
    struct ncl_handoff_stats *h = &L->st.ho;
    (void)h; /* only NCL_STAT uses it */
    const uint64_t mine = (uint64_t)me + 1;
    ncl_line_t *ann = &L->announce[me];
    int path;

    /* WAIT_OWN: the announce word is a fresh nonzero sequence number, which
     * the releaser copies into our grant word (word 1 of this line). */
    const int own = cfg.handoff_wait == NCL_WAIT_OWN;
    const uint64_t aval = own ? ++L->ann_seq : 1;
    int need_grant = 0; /* handoff seen via owner: grant store may still be coming */
    /* GRANT: owner is only FREE/HELD; a handoff is our grant word alone, so
     * "owner == me" never means a handoff (and never occurs). */
    const int grant = cfg.handoff_opts & NCL_HO_GRANT;
    const uint64_t taken = grant ? OWNER_HELD : mine;

    if (cfg.check_announce && ncl_uc_load(ann) != 0) {
        /* We cleared it and have not announced since: a writeback of a stale
         * copy of our line (another node's grant, design §2) landed after our
         * clear. Not wrapped in NCL_STAT: the stress test fails on it. */
        h->stale_announce++;
    }
    const int place = cfg.announce_place;
    int announced = 0, waited = 0, skip = 0;
    uint64_t o;
    if (place == NCL_ANNOUNCE_BEFORE) {
        ncl_uc_store(ann, aval);
        ncl_fence(); /* announce visible before the gate's owner read */
        announced = 1;
        if ((cfg.handoff_opts & NCL_HO_SKIP) && L->acq_contended) {
            /* SKIP, only if our last global acquisition of this lock waited
             * (else the lock is likely FREE and the early read is one more
             * round trip before the gate). The gate serializes only
             * FREE -> taken, and releasers never take it, so a "held" owner
             * read here is as good as one inside the gate: the holder either
             * sees our announce (fenced above) or stores FREE after this
             * read, and our owner re-reads then send us through the gate. A
             * handoff to us (no GRANT) is ours already, as in the gate. */
            o = ncl_uc_load(L->owner);
            check_owner(o);
            if (!grant && o == mine) {
                NCL_STAT(h->wait_handoffs++);
                need_grant = own && !L->grant;
                L->acq_contended = 1;
                path = NCL_PATH_GLOBAL_HANDOFF;
                goto acquired;
            }
            skip = o != OWNER_FREE;
        }
    }
    for (;;) {
        if (skip) {
            skip = 0;
            NCL_STAT(h->gate_skips++);
        } else {
            int gpath = ncl_base_lock(&L->base, me, bst);
            NCL_STAT(h->gate_entries++);
            if (place == NCL_ANNOUNCE_INSIDE && !announced) {
                ncl_uc_store(ann, aval);
                announced = 1;
            }
            /* Announce (inside variant) before the owner read: a releaser that
             * misses it must store its FREE/handoff after our read of `owner`
             * returned "held", so our poll later sees FREE and we retry. */
            ncl_fence();
            o = ncl_uc_load(L->owner);
            check_owner(o);
            if (o == OWNER_FREE || (!grant && o == mine)) {
                /* Only gate users write a FREE owner, one at a time; a handoff
                 * to us is already ours. Single 8-byte store either way. */
                ncl_uc_store(L->owner, taken);
                ncl_fence(); /* owner store before the gate-exit stores */
                ncl_base_unlock(&L->base, me, gpath, bst);
                if (o == mine) {
                    NCL_STAT(h->gate_handoffs++);
                    need_grant = own && !L->grant;
                    L->acq_contended = 1;
                    path = NCL_PATH_GLOBAL_HANDOFF;
                } else {
                    NCL_STAT(h->gate_takes++);
                    L->acq_contended = waited;
                    path = gpath;
                }
                break;
            }
            ncl_base_unlock(&L->base, me, gpath, bst);
        }

        waited = 1;
        /* Wait: poll the owner field directly (no separate handoff flag).
         * Capped backoff paces the uncached polls. This wait depends on
         * another node's releaser and, after a handoff, on THIS thread
         * running: a handoff commits the lock to us, so if we spin while the
         * CPU is oversubscribed we can starve the very thread (ours or the
         * releaser's) that has to make progress. Hence spin-then-yield, like
         * the submutex and server waits (measured: 4 concurrent stress runs,
         * 48 threads on 20 CPUs, 14 s without the yield vs 0.14 s Phase 1). */
        struct ncl_backoff bo;
        ncl_backoff_init(&bo);
        unsigned spun = 0;
        uint64_t polls = 0, recheck = NCL_OWNER_RECHECK;
        for (;;) {
            /* WAIT_OWN: poll our own line. Re-read the shared owner word (to
             * notice FREE after a missed announce) at poll NCL_OWNER_RECHECK,
             * then at twice as many each time: O(log wait) owner loads per
             * wait, and a miss is noticed within twice the time already
             * waited. A fixed interval rebuilt the hot spot whenever waits
             * were long (Lamport at 32 nodes, docs/cxl_results.md). */
            if (own) {
                NCL_STAT(h->grant_polls++);
                if (grant_load(L, me) == aval) {
                    NCL_STAT(h->wait_handoffs++);
                    L->acq_contended = 1;
                    path = NCL_PATH_GLOBAL_HANDOFF;
                    goto acquired;
                }
            }
            if (!own || ++polls == recheck) {
                recheck *= 2;
                o = ncl_uc_load(L->owner);
                NCL_STAT(h->owner_polls++);
                check_owner(o);
                if (!grant && o == mine) {
                    NCL_STAT(h->wait_handoffs++);
                    L->acq_contended = 1;
                    path = NCL_PATH_GLOBAL_HANDOFF;
                    need_grant = own && !L->grant;
                    goto acquired;
                }
                if (o == OWNER_FREE) {
                    /* Releaser missed us: retry the gate. GRANT: a releaser
                     * either grants us or stores FREE, never both, so no
                     * grant can be on its way. */
                    NCL_STAT(h->missed_announce++);
                    break;
                }
            }
            ncl_backoff(&bo);
            if (spun < NCL_SPIN_BEFORE_YIELD)
                spun += bo.cur;
            else
                sched_yield();
        }
    }
acquired:
    if (cfg.handoff_opts & NCL_HO_CLEAR) {
        /* Keep the announce (and any wait for a grant still on its way) until
         * the global release: only the holder scans, and it skips itself. */
        L->ann_set = announced;
        L->ann_val = aval;
        L->need_grant = need_grant;
        ncl_fence(); /* ownership observed before the CS */
    } else {
        if (need_grant && !cfg.debug_no_grant_wait) {
            /* debug_grant_line only (need_grant is 0 with grant lines of their
             * own): the releaser that set owner = us stores our grant next
             * (owner, fence, grant). Wait for it before clearing the announce:
             * the two share a line, and on a cached scan region a whole-line
             * writeback of its grant must not land after our clear (it would
             * resurrect the announce). Short: the grant follows the owner store. */
            unsigned n = 0;
            NCL_STAT(h->grant_waits++);
            while (grant_load(L, me) != aval)
                ncl_spin_wait(&n);
        }
        ncl_fence(); /* ownership observed before the CS and the clear below */
        if (announced)
            ncl_uc_store(ann, 0);
    }
    return path;
}

static void handoff_release(struct ncl_local_lock *L, int me)
{
    struct ncl_handoff_stats *h = &L->st.ho;
    const int P = hdr->participants;
    const int grant = cfg.handoff_opts & NCL_HO_GRANT;
    int w = -1;
    uint64_t seq = 0; /* the picked waiter's announce word (WAIT_OWN: its sequence) */

    if (L->ann_set) {
        /* CLEAR: our announce stayed set while we held the lock. Clear it
         * now; the fence before the handoff store makes it visible before
         * anyone else can hold the lock and scan. */
        ncl_line_t *ann = &L->announce[me];
        if (L->need_grant && !cfg.debug_no_grant_wait) {
            /* See handoff_acquire: a grant still on its way must land before
             * our clear. Long since done by now, in practice. */
            unsigned n = 0;
            NCL_STAT(h->grant_waits++);
            while (grant_load(L, me) != L->ann_val)
                ncl_spin_wait(&n);
            L->need_grant = 0;
        }
        ncl_uc_store(ann, 0);
        L->ann_set = 0;
    }

    int probe = cfg.pick_policy == NCL_PICK_ADAPTIVE && !L->acq_contended;
    if (probe && P > 1) {
        /* Uncontended acquisition: one probe at this node's round-robin
         * pointer. Hit: hand off and continue after that node next time.
         * Miss: FREE (a waiter we did not probe recovers through the gate)
         * and advance by one. */
        int j = L->pw_next;
        NCL_STAT(h->announce_loads++);
        if ((seq = ncl_uc_load(&L->announce[j])))
            w = j;
        int nx = (j + 1) % P;
        if (nx == me)
            nx = (nx + 1) % P;
        L->pw_next = nx;
    } else {
        w = ncl_uc_scan_first_v(L->announce, P, me + 1, P - 1, me, &h->announce_loads, &seq); /* round-robin after me */
    }
    ncl_fence(); /* CS effects, data writeback, our clear and the scan before the handoff */
    if (w >= 0 && grant) {
        /* GRANT: owner stays HELD; the grant store alone passes the lock (and,
         * through the fence above, the data). Our copy of w's line is
         * current: we read it after an invalidate (or in the snapshot), and
         * w writes it only after seeing this grant. */
        grant_store(L, w, seq);
        NCL_STAT(h->handoffs_sent++);
    } else if (w >= 0) {
        ncl_uc_store(L->owner, (uint64_t)w + 1); /* handoff = one 8-byte store */
        NCL_STAT(h->handoffs_sent++);
        if (cfg.handoff_wait == NCL_WAIT_OWN) {
            /* Grant after owner: w may run and release (storing owner) as soon
             * as it sees the grant, so our owner store must be visible first.
             * Uncached grant: x86 keeps UC stores in order, the store-store
             * fence suffices. Cached grant (split scan region, cached-flush):
             * its writeback is not ordered after the UC store without a full
             * fence. Our copy of w's line is current: we just read it after
             * an invalidate, and w writes it only after seeing this grant. */
            if (NCL_UNLIKELY(ncl_debug_grant_delay))
                ncl_lat_spin_cycles(ncl_debug_grant_delay);
            if (ncl_meta_cached(grant_line(L, w)))
                ncl_fence();
            else
                ncl_fence_ss();
            grant_store(L, w, seq);
        }
    } else {
        ncl_uc_store(L->owner, OWNER_FREE);
        NCL_STAT(h->frees++);
    }
    ncl_fence_ss(); /* handoff store before the submutex unlock */
}

static int acquire(struct ncl_thread *t, int lock, const struct ncl_range *r, int n,
                   struct ncl_qnode *q, int try_sub);

void ncl_acquire(struct ncl_thread *t, int lock)
{
    if (cfg.precise_data) {
        fprintf(stderr, "ncl: precise_data: acquire with ncl_acquire_ranges\n");
        abort();
    }
    acquire(t, lock, NULL, 0, &t->q, 0);
}

int ncl_lock_debug(int lock, char *buf, int len)
{
    int n = 0;
    struct ncl_local_lock *any = NULL;
    if (len > 0)
        buf[0] = 0;
    if (!hdr || lock < 0 || lock >= cfg.nlocks)
        return 0;
    for (int c = 0; c < NCL_MAX_NODES; c++) {
        struct ncl_node_ctx *C = ctxs[c];
        struct ncl_local_lock *L = C ? local_used(C, lock) : NULL;
        if (!L)
            continue;
        any = any ? any : L;
        n += snprintf(buf + n, n < len ? (size_t)(len - n) : 0,
                      " [node %d: sub %s tail=%p global_held=%d rx_held=%d rx_guess=%d kept=%d handoffs=%d]",
                      C->node, atomic_load(&L->sub.tail) ? "busy" : "free",
                      (void *)atomic_load(&L->sub.tail), L->global_held, L->base.rx_held,
                      L->base.rx_guess, atomic_load(&L->kept), L->handoffs);
    }
    if (any && n < len)
        n += ncl_base_debug(&any->base, buf + n, len - n);
    return n;
}

void ncl_acquire_q(struct ncl_thread *t, int lock, struct ncl_qnode *q)
{
    if (cfg.precise_data) {
        fprintf(stderr, "ncl: precise_data: acquire with ncl_acquire_ranges\n");
        abort();
    }
    acquire(t, lock, NULL, 0, q, 0);
}

int ncl_try_acquire_q(struct ncl_thread *t, int lock, struct ncl_qnode *q)
{
    if (cfg.precise_data) {
        fprintf(stderr, "ncl: precise_data: acquire with ncl_acquire_ranges\n");
        abort();
    }
    return acquire(t, lock, NULL, 0, q, 1);
}

void ncl_acquire_ranges(struct ncl_thread *t, int lock, const struct ncl_range *r, int n)
{
    if (!cfg.precise_data) {
        fprintf(stderr, "ncl: ncl_acquire_ranges needs cfg.precise_data\n");
        abort();
    }
    acquire(t, lock, r, n, &t->q, 0);
}

/* try_sub: take the submutex only if it is free (return 0 if not); the global
 * acquisition after it still waits for other nodes. Returns 1 when held. */
static int acquire(struct ncl_thread *t, int lock, const struct ncl_range *r, int n,
                   struct ncl_qnode *q, int try_sub)
{
    struct ncl_node_ctx *C = t->ctx;
    struct ncl_local_lock *L = local_get(C, lock);
    cur_ctx = C; /* for ncl_release */
    int part;
    t->dbg_q = q;
    t->dbg_phase = 1;
    const uint64_t c0 = t->wait_stats ? ncl_cycles() : 0;
    t->w_sub = t->w_glob = 0;
    t->w_kept = 0;
    if (cfg.no_submutex) {
        part = t->participant;
    } else {
        if (try_sub) {
            if (!ncl_sub_trylock(&L->sub, q)) {
                t->dbg_phase = 0;
                return 0;
            }
        } else {
            ncl_sub_lock(&L->sub, q);
        }
        part = C->node;
    }
    t->dbg_phase = 2;
    const uint64_t c1 = t->wait_stats ? ncl_cycles() : 0;
    t->w_sub = c1 - c0;

    /* Only meaningful under the submutex: in the ablation a thread gets here
     * holding nothing and could see another thread's global_held. */
    if (cohort() && L->global_held) {
        /* Local handoff: the previous local holder passed us the submutex
         * with the node still owning the global lock. Data is coherent
         * within the node, so no invalidate (PRECISE: except ranges this
         * run has not fetched yet). The submutex handoff is an acquire on
         * coherent memory, and the releaser fenced before it. */
        ncl_fence_acq();
        L->st.acquires++;
        NCL_STAT(L->st.path[NCL_PATH_LOCAL_HANDOFF]++);
        if (cfg.keep && atomic_load_explicit(&L->kept, memory_order_relaxed)) {
            /* keep: the node kept the lock since its last release. */
            atomic_store_explicit(&L->kept, 0, memory_order_relaxed);
            L->handoffs++; /* counts toward the cap like a local handoff */
            L->keep_hits++;
            NCL_STAT(L->st.base.keep_hits++);
        }
        ncl_data_acquired(&L->dc, 0, r, n);
        t->dbg_phase = 0;
        return 1;
    }

    struct ncl_base_stats tmp = {0};
    int path;
    /* keep: our sweeper asks a keeper to let go while we wait. Without a wait slot,
     * one request now (a keeper's lease bounds the wait if it was its base). */
    int kw = -1;
    if (cfg.keep) {
        int z = 0, i = t->local_idx % KEEP_WAIT;
        if (atomic_compare_exchange_strong(&C->kwait[i], &z, lock + 1)) {
            kw = i; /* our slot: drop a request flag left from its previous wait */
            atomic_store_explicit(&C->kwait_req[i], 0, memory_order_relaxed);
        } else {
            keep_announce(C, L, &tmp);
            t->w_kept = -1; /* no wait slot: requested at once, not tracked */
        }
    }
    if (cfg.alg == NCL_ALG_SERVER) {
        uint64_t g = ncl_srv_acquire(t, lock);
        path = NCL_PATH_SERVER;
        if (cfg.mode == NCL_MODE_HANDOFF) {
            L->srv_grant = g;
            if (ncl_srv_grant_passed(g)) {
                path = NCL_PATH_GLOBAL_HANDOFF;
                NCL_STAT(L->st.ho.wait_handoffs++);
            }
        }
    } else if (ncl_alg_fastsrv_like(cfg.alg)) {
        path = ncl_fastsrv_acquire(t, lock, &L->base, &tmp);
    } else if (cfg.mode == NCL_MODE_HANDOFF) {
        path = handoff_acquire(L, part, &tmp);
    } else {
        path = ncl_base_lock(&L->base, part, &tmp);
    }
    if (kw >= 0) {
        atomic_store_explicit(&C->kwait[kw], 0, memory_order_relaxed);
        if (atomic_load_explicit(&C->kwait_req[kw], memory_order_relaxed))
            t->w_kept = 1;
    }
    if (t->wait_stats)
        t->w_glob = ncl_cycles() - c1;

    /* Global lock held: holder-only fields below (they stay with the lock,
     * not the thread, so any local thread can do the global release). */
    L->path = path;
    L->holder = part;
    L->global_held = 1;
    L->handoffs = 0;
    L->st.acquires++;
    NCL_STAT(L->st.path[path]++);
    NCL_STAT(ncl_base_stats_add(&L->st.base, &tmp));

    /* Global lock arrived at this node: the data layer drops stale data. */
    ncl_data_acquired(&L->dc, 1, r, n);
    t->dbg_phase = 0;
    return 1;
}

void ncl_release(int lock, const struct ncl_range *hints, int nhints)
{
    struct ncl_node_ctx *C = rel_ctx();
    struct ncl_local_lock *L = &C->local[lock];

    /* Departing = the lock leaves the node; else a cohort pass to a local
     * waiter (under the cap) keeps global ownership here. */
    int departing = 1, under_cap = 1, waiter = 0;
    if (cohort()) {
        int cap = cfg.local_cap > 0 ? cfg.local_cap : 64;
        under_cap = L->handoffs < cap;
        if ((waiter = ncl_sub_has_waiter(&L->sub))) {
            if (under_cap)
                departing = 0;
            else
                NCL_STAT(L->st.cap_releases++);
        }
    }
    /* keep (design §3.6): no local waiter, so keep the global lock unless another node
     * asked (revoke) or the lock's backoff says no. A request seen by the sweeper also
     * ends a run of local handoffs. Kept hits count toward the cap, and a release at the
     * cap departs: without both, a node with a steady stream of local acquisitions kept
     * the lock until its sweeper saw a request (dev box 16x1, one lock: node fairness
     * 0.001; CXL 32x2: 0.14). */
    int keep = 0, revoked = 0;
    if (cfg.keep) {
        if (atomic_load_explicit(&L->revoke, memory_order_relaxed)) {
            departing = revoked = 1;
        } else if (departing && !waiter && under_cap) {
            if (L->keep_skip > 0) {
                L->keep_skip--;
                NCL_STAT(L->st.base.keep_skips++);
            } else if (ncl_keep_holder && keep_requested(C, L)) {
                revoked = 1; /* ended by a request, as if the sweeper had revoked it */
                NCL_STAT(L->st.base.keep_holder_ends++);
            } else if (L->kslot >= 0 || keep_insert(C, L, lock)) {
                keep = 1;
                departing = 0;
            } else {
                NCL_STAT(L->st.base.keep_full++);
            }
        }
    }

    /* Data layer (design §2.1): remember the dirty ranges; on departure write
     * them back eagerly (design §2 rule 5). Overlap (ncl_wb_overlap,
     * MODE_HANDOFF only): issue the flushes without the trailing fence, so the
     * release path's leading loads (2b pick_waiter, the chain's succ[] load)
     * run while they complete. Both paths ncl_fence() before the store that
     * hands the lock (and so the data) to another node: handoff_release
     * before the owner store, ncl_srv_chain_release before the grant store,
     * send() before REL. */
    ncl_data_release(&L->dc, hints, nhints, departing,
                     ncl_wb_overlap && cfg.mode == NCL_MODE_HANDOFF);

    if (!departing) {
        /* Cohort pass: keep global ownership in the node. Fence so this
         * thread's uncached stores reach the device first. */
        if (keep) {
            NCL_STAT(L->st.base.keep_keeps++);
            atomic_store_explicit(&L->kept_since, now_ns(), memory_order_relaxed);
            atomic_store_explicit(&L->kept, 1, memory_order_relaxed);
        } else {
            L->handoffs++;
        }
        ncl_fence();
        ncl_sub_unlock(&L->sub);
        return;
    }

    if (cfg.keep)
        keep_end(C, L, revoked ? KEEP_END_WANT : KEEP_END_OTHER, &L->st.base);
    L->global_held = 0;
    L->st.global_releases++;
    if (cfg.alg == NCL_ALG_SERVER && cfg.mode == NCL_MODE_HANDOFF)
        ncl_srv_chain_release(lock, L->srv_grant, cfg.pick_policy == NCL_PICK_SCAN, &L->st.ho);
    else if (cfg.alg == NCL_ALG_SERVER)
        ncl_srv_release(lock);
    else if (ncl_alg_fastsrv_like(cfg.alg))
        ncl_fastsrv_release(lock, &L->base, L->path, &L->st.base);
    else if (cfg.mode == NCL_MODE_HANDOFF)
        handoff_release(L, L->holder);
    else
        ncl_base_unlock(&L->base, L->holder, L->path, &L->st.base);
    if (cfg.hot_slots)
        hot_lease_scan(C, lock);
    if (!cfg.no_submutex)
        ncl_sub_unlock(&L->sub);
}

const struct ncl_sys_cfg *ncl_sys_cfg(void) { return &cfg; }
int ncl_chain_window(void)
{
    return cfg.alg == NCL_ALG_SERVER && cfg.mode == NCL_MODE_HANDOFF ? (int)ncl_srv_chain_lines(&cfg) : 0;
}
int ncl_participants(void) { return hdr ? hdr->participants : 0; }
size_t ncl_lines_per_lock(void) { return hdr ? (size_t)hdr->lines_per_lock : 0; }

ncl_line_t *ncl_cond_line(int cond, int node)
{
    if (cond < 0 || cond >= cfg.nconds || node < 0 || node >= cfg.nnodes)
        abort();
    return (ncl_line_t *)ncl_scan_ptr(hdr->conds_off) + (size_t)cond * hdr->cond_stride + node;
}

ncl_line_t *ncl_barrier_line(int b, int parity, int node)
{
    if (b < 0 || b >= cfg.nbarriers || node < 0 || node >= cfg.nnodes || (parity & ~1))
        abort();
    return (ncl_line_t *)ncl_scan_ptr(hdr->bars_off) + (size_t)b * hdr->bar_stride +
           (size_t)parity * (size_t)cfg.nnodes + node;
}

ncl_line_t *ncl_user_line(size_t i)
{
    if (i >= cfg.user_meta_lines)
        abort();
    return (ncl_line_t *)ncl_meta_ptr(hdr->user_off) + i;
}

void ncl_node_stats(struct ncl_node_stats *out)
{
    memset(out, 0, sizeof *out);
    for (int n = 0; n < NCL_MAX_NODES; n++) {
        struct ncl_node_ctx *C = ctxs[n];
        if (!C)
            continue;
        for (int l = 0; l < cfg.nlocks; l++) {
            if (!local_used(C, l))
                continue;
            const struct ncl_node_stats *s = &C->local[l].st;
            out->acquires += s->acquires;
            out->global_releases += s->global_releases;
            out->cap_releases += s->cap_releases;
            for (int p = 0; p < NCL_PATH__COUNT; p++)
                out->path[p] += s->path[p];
            ncl_base_stats_add(&out->base, &s->base);
            for (size_t k = 0; k < NCL_HANDOFF_STATS_N; k++)
                ((uint64_t *)&out->ho)[k] += ((const uint64_t *)&s->ho)[k];
        }
        ncl_base_stats_add(&out->base, &C->sweep_st);
        out->base.hot_free_lease += atomic_load(&C->hot_lease_frees);
    }
    if (is_server())
        ncl_srv_stats(&out->srv);
}
