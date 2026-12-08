/*
 * Memory-access layer (design §1, §2).
 *
 * Every access to shared state goes through this header so the backend can be
 * swapped without touching the lock algorithms:
 *
 *   NCL_BACKEND_COHERENT  Plain coherent shared memory, no cache maintenance.
 *                         The "coherent NUMA" baseline (design §6.5).
 *   NCL_BACKEND_UC        REAL uncached hot metadata: mapped from the
 *                         kmod/ncl_uc driver (PAT UC-, verified at init via
 *                         the live PTE and load timing). No flushes on
 *                         metadata. Data is cached and written back /
 *                         invalidated with clflushopt.
 *   NCL_BACKEND_CACHED_FLUSH  NOT uncached. Hot metadata is ordinary cached
 *                         memory with clflushopt after every store and
 *                         clflushopt+mfence before every load — the "cached
 *                         + explicit writeback/invalidate" alternative, used
 *                         as a stand-in when the driver is unavailable. On a
 *                         coherent host it cannot expose missing flushes.
 *   NCL_BACKEND_EMU       Software non-coherence emulator. Hot metadata lives
 *                         on the "device" (shared file, physically WB) and
 *                         is accessed with single 8-byte relaxed atomics, so
 *                         it BEHAVES like uncached memory (no node-private
 *                         copy) but has cached timing. The data
 *                         region seen by each node is a PRIVATE copy (the
 *                         node's "cache"); writeback copies whole lines to the
 *                         device, invalidate copies whole lines back. A missing
 *                         writeback or invalidate therefore yields stale data,
 *                         which the stress test detects.
 *
 * Metadata layout (cfg.meta_split, docs/backends.md "Per-region memory types"):
 * metadata is split into two regions by access pattern.
 *   meta  words that are polled, stored or handed off one at a time (owner,
 *         grant slots, x/y, Peterson flag/turn, door/race, succ[]) + config.
 *   scan  arrays read as scans (Lamport b[], present[], announce[], server
 *         queue rings). Every scan-region line has a single writer.
 * Uniform (meta_split = 0): both regions get the backend's metadata type.
 * Split (uc and emu only): meta keeps the backend's uncached type; scan is
 * CACHED and accessed with explicit invalidate / writeback, batched like
 * cached-flush metadata:
 *   uc   scan = ordinary WB memory + clflushopt. On this (coherent) host that
 *        measures cost only, like cached-flush.
 *   emu  scan = a PRIVATE per-node view (the node's "cache") plus a device
 *        view; a load reads the private copy, so a missing invalidate reads
 *        stale data and a missing writeback never reaches other nodes. This
 *        is the correctness check for the split. It cannot expose missing
 *        fences (copies are synchronous), as for the rest of emu.
 * Which region a line is in is decided by its address, so the algorithms use
 * the same ncl_uc_* calls for both.
 *
 * Region layout (same virtual address in every node, design §1 option 1):
 *
 *   base                     meta   (shared, "uncached" hot metadata + config)
 *   +meta_size               scan   (scan metadata; node view if emu split)
 *   +scan_size               data   (node view; what applications dereference)
 *   +data_size               data device view (EMU only)
 *   +data_size               scan device view (EMU split only)
 *
 * Shared structures still store offsets (ncl_off_t) rather than pointers so a
 * per-node-address backend (design §1 option 2) can be added later.
 *
 * Rules enforced by construction:
 *   - Hot-metadata accesses are exactly one aligned 8-byte load or store.
 *   - Each hot-metadata variable occupies its own cache line (ncl_line_t)
 *     until sub-line device writes are verified (design §2 rule 3, Open).
 *   - Fences are explicit (ncl_fence / ncl_fence_ss) even where x86 makes them
 *     redundant (design §2 rule 4).
 */
#ifndef NCL_MEM_H
#define NCL_MEM_H

#include <stdatomic.h>
#include <stdbool.h>
#include "ncl/config.h"

#if defined(__x86_64__)
#include <immintrin.h>
#endif

typedef enum {
    NCL_BACKEND_COHERENT = 0,
    NCL_BACKEND_CACHED_FLUSH = 1,
    NCL_BACKEND_EMU = 2,
    NCL_BACKEND_UC = 3,
} ncl_backend_t;

typedef uint64_t ncl_off_t;

/* One hot-metadata variable: an 8-byte word alone on its cache line. */
typedef struct {
    _Atomic uint64_t v;
    char pad[NCL_CACHELINE - sizeof(uint64_t)];
} NCL_ALIGNED(NCL_CACHELINE) ncl_line_t;

_Static_assert(sizeof(ncl_line_t) == NCL_CACHELINE, "ncl_line_t size");

struct ncl_mem_cfg {
    ncl_backend_t backend;
    size_t meta_size;      /* bytes, rounded up to page size */
    size_t data_size;      /* bytes, rounded up to page size */
    size_t scan_size;      /* bytes of scan metadata, rounded up to page size */
    int meta_split;        /* 1: scan region cached (uc, emu only); 0: uniform */
    uintptr_t base_addr;   /* fixed VA for the region; 0 = default */
    uint32_t dev_lat_ns;   /* injected latency per device access (0 = none) */
    int mem_node;          /* NUMA node + 1 for the shared (device) regions; 0 = the
                              NCL_MEM_NODE environment variable if set, else default
                              placement. Node-private memory is never bound. */
    /* The "device": a shared file every node process maps at base_addr.
     * path == NULL: an anonymous memfd (one process only). attach == 0: create
     * (truncate) and zero it, bind it to mem_node, zero the uc pool. attach == 1:
     * map an existing one of exactly this size and only verify placement.
     * path a devdax character device (/dev/daxX.Y, the memory several hosts share):
     * no truncation; every region is rounded up to the device's alignment and the
     * creator zeroes and writes back what the layout uses; no NUMA binding (mem_node,
     * if set, must be the device's target node); not with the uc backend. */
    const char *path;
    int attach;
};

/* Per-process view of the region. Filled by ncl_mem_init in each process.
 * UC: the driver is opened, unless env NCL_UC_FD names an inherited open file
 * of it (scripts/ncl_run.sh holds one for the whole experiment: the driver
 * allows one open file at a time). */
struct ncl_mem {
    ncl_backend_t backend;
    char *meta;            /* hot metadata + static config */
    char *data;            /* node view of protected data */
    char *data_dev;        /* device view of data (== data unless EMU) */
    char *scan;            /* scan metadata (node view if EMU split) */
    char *scan_dev;        /* device view of scan (== scan unless EMU split) */
    size_t scan_size;
    int split;             /* scan region is cached (meta_split) */
    uintptr_t cm_lo;       /* [cm_lo, cm_lo + cm_len): cached metadata lines in */
    size_t cm_len;         /*   a split layout (0 otherwise) */
    int debug_skip_meta_wb;  /* DEBUG: split scan stores not written back */
    int debug_skip_meta_inv; /* DEBUG: split scan loads not invalidated first */
    int emu_word_wb;         /* EMU split: write back only the stored word (see store) */
    uint64_t emu_wb_tear_cycles; /* EMU split, DEBUG: spin between the words of a line
                                    writeback (a torn line write; CXL does not promise
                                    64-byte atomicity) */
    size_t meta_size;
    size_t data_size;
    uint32_t dev_lat_ns;
    uint64_t lat_cycles;   /* dev_lat_ns converted to TSC cycles */
    int memfd;
    int uc_fd;             /* /dev/ncl_uc (UC backend), else -1 */
    const char *meta_memtype; /* memory type of hot metadata, as verified */
    int meta_store_sfence; /* ncl_fence_ss must emit sfence: metadata stores are
                              weakly ordered (cached-flush: clflushopt after each
                              store; uc: verified PTE type is WC or unknown) */
    double meta_load_ns;   /* measured mean latency of a metadata load */
    int mem_node;          /* NUMA node of the shared regions (verified), -1 = not bound */
    int uc_pool_node;      /* uc: node of every pool page (kmod), -1 = mixed/unknown */
    int dax;               /* the device is a devdax character device (path), see ncl_mem_cfg */
    int dax_node;          /* its target NUMA node from sysfs, -1 = unknown */
    int wb_clwb;           /* writebacks use clwb instead of clflushopt (ncl_wb_mode) */
};

extern struct ncl_mem ncl_mem;

/* Map the region at a fixed address. Fails loudly (returns -1 with message on
 * stderr) if the address range is already in use — never silently relocates. */
int ncl_mem_init(const struct ncl_mem_cfg *cfg);
void ncl_mem_fini(void);

/* One-line description of the metadata mapping (backend, memtype, latency). */
const char *ncl_mem_describe(void);
/* NUMA node of the shared regions (bound, else observed; -1 = unknown). */
int ncl_mem_node(void);

/* Called in each node process before it starts: drops this process's
 * node-view copies (cached lines; EMU private views) by re-reading the device. */
void ncl_mem_node_attach(void);
/* Creator, after initializing shared state with plain stores: write back every
 * cached line of the shared regions (meta and scan if cached, data) so other
 * processes, and other hosts, see it. */
void ncl_mem_publish(void);

const char *ncl_backend_name(ncl_backend_t b);
int ncl_backend_parse(const char *s, ncl_backend_t *out);

/* ---- latency injection -------------------------------------------------- */

void ncl_lat_spin_cycles(uint64_t cycles);
uint64_t ncl_ns_to_cycles(uint64_t ns);
uint64_t ncl_cycles(void); /* TSC on x86 (calibrated by ncl_ns_to_cycles), else ns */
uint64_t ncl_cycles_to_ns(uint64_t c); /* inverse of ncl_ns_to_cycles */

static inline void ncl_dev_delay(void)
{
    if (NCL_UNLIKELY(ncl_mem.lat_cycles))
        ncl_lat_spin_cycles(ncl_mem.lat_cycles);
}

/* ---- fences ------------------------------------------------------------- */

/* Full fence: orders all earlier loads/stores/flushes before later ones.
 * Used between a store and a later load whose order matters (Dekker pattern),
 * and wherever cached and uncached accesses mix. */
static inline void ncl_fence(void)
{
#if defined(__x86_64__)
    _mm_mfence();
#endif
    atomic_thread_fence(memory_order_seq_cst);
}

/* Store-store fence: earlier stores become visible before later stores.
 * x86 already keeps ordinary stores in order (SDM 8.2.2), including WB and
 * UC/UC- stores mixed together, so the hardware sfence is needed only when
 * metadata stores are weakly ordered: after clflushopt (cached-flush backend)
 * or on a WC mapping (uc backend run with NCL_UC_ACCEPT_ANY_MEMTYPE). The
 * C11 release fence is always kept: it is the explicit fence the algorithms
 * and the data-race argument rely on, and the compiler barrier. */
static inline void ncl_fence_ss(void)
{
#if defined(__x86_64__)
    if (ncl_mem.meta_store_sfence)
        _mm_sfence();
#endif
    atomic_thread_fence(memory_order_release);
}

/* Load-load fence: a later load returns a value at least as new as an earlier
 * one saw. x86 never reorders loads with older loads (SDM 8.2.2, for WB and
 * UC alike), so there it is only a compiler barrier; other architectures need
 * a real acquire fence. Used where a protocol relies on load order instead of
 * a full fence (the reactive lock's mode read in the tournament's root check,
 * src/base.c). */
static inline void ncl_fence_ll(void)
{
#if defined(__x86_64__) || defined(__i386__)
    atomic_signal_fence(memory_order_seq_cst);
#else
    atomic_thread_fence(memory_order_acquire);
#endif
}

/* Acquire fence: earlier loads are ordered before later loads AND stores.
 * x86: a compiler barrier, since TSO never reorders a load with later loads or
 * stores, for WB and UC alike (SDM 8.2.2). Elsewhere: a real acquire fence.
 * Use it ONLY where every shared-memory access since the last full fence was a
 * load (store -> load order and pending writebacks still need ncl_fence), e.g.
 * at the end of a lock acquisition, whose last step is the load that decided
 * it. Later reads of another node's writes stay correct on non-coherent memory
 * because each brings its own full fence (cached metadata: ncl_uc_load and the
 * batched reads invalidate + mfence first; data: ncl_data_invalidate fences
 * before and after). User-approved 2026-12-02 ("if a fence is not needed on
 * x86, only add it conditionally"). */
static inline void ncl_fence_acq(void)
{
#if defined(__x86_64__) || defined(__i386__)
    atomic_signal_fence(memory_order_seq_cst);
#else
    atomic_thread_fence(memory_order_acquire);
#endif
}

/* ---- hot metadata (uncached) ------------------------------------------- */

#if defined(__x86_64__)
#ifndef __CLFLUSHOPT__
#error "build with -mclflushopt (CMake adds it on x86-64)"
#endif
static inline void ncl__flushopt(const void *p) { _mm_clflushopt((void *)p); }
/* Writeback-only flush: clwb (line may stay cached, clean) if selected, else
 * clflushopt. Never used where the line must be INVALIDATED (loads of what
 * another node wrote): those keep clflushopt. Same ordering rules as
 * clflushopt (weakly ordered; sfence/mfence orders it). */
static inline void ncl__wb(const void *p)
{
    if (ncl_mem.wb_clwb)
        __asm__ __volatile__("clwb %0" : "+m"(*(volatile char *)p));
    else
        _mm_clflushopt((void *)p);
}
#else
static inline void ncl__flushopt(const void *p) { (void)p; }
static inline void ncl__wb(const void *p) { (void)p; }
#endif

/* Writeback instruction for data/metadata writebacks. Set in every process
 * (same command line). Returns -1 (with a message) if the
 * CPU lacks clwb. */
enum { NCL_WB_CLFLUSHOPT = 0, NCL_WB_CLWB = 1 };
int ncl_wb_mode_set(int mode);
const char *ncl_wb_mode_name(void);

/* Is this metadata line cached (explicit invalidate/writeback)? Everything on
 * cached-flush; the scan region in a split layout; nothing otherwise. */
static inline int ncl_meta_cached(const ncl_line_t *l)
{
    return ncl_mem.backend == NCL_BACKEND_CACHED_FLUSH ||
           (uintptr_t)l - ncl_mem.cm_lo < ncl_mem.cm_len;
}

/* Word k of a metadata line. Word 0 is the line's variable (ncl_line_t.v).
 * Only the 2b own-line wait (`--wait own`, docs/handoff.md) uses word 1: it
 * puts a node's grant next to its announce word, a line with two writers whose
 * stores are causally ordered (never concurrent), so a whole-line writeback
 * cannot clobber the other word. */
#define NCL_LINE_WORDS 2 /* words in use per line (EMU copies these on invalidate) */
static inline _Atomic uint64_t *ncl__word(const ncl_line_t *l, int k)
{
    return (_Atomic uint64_t *)((uintptr_t)&l->v + (uintptr_t)k * sizeof(uint64_t));
}

/* EMU split: the device copy of word k of a scan-region line. */
static inline _Atomic uint64_t *ncl__emu_dev_w(const ncl_line_t *l, int k)
{
    return (_Atomic uint64_t *)((uintptr_t)ncl__word(l, k) - (uintptr_t)ncl_mem.scan +
                                (uintptr_t)ncl_mem.scan_dev);
}
static inline _Atomic uint64_t *ncl__emu_dev(const ncl_line_t *l) { return ncl__emu_dev_w(l, 0); }

/* Issue an invalidate of a cached metadata line (no fence). EMU refreshes the
 * private copy from the device. Lines hold one word (ncl_line_t), two for the
 * own-line wait; the rest of the pad is never written, so copying the words in
 * use is copying the line. */
static inline void ncl__meta_inv(ncl_line_t *l)
{
    if (NCL_UNLIKELY(ncl_mem.debug_skip_meta_inv) && ncl_mem.split)
        return;
    if (ncl_mem.backend == NCL_BACKEND_EMU) {
        for (int k = 0; k < NCL_LINE_WORDS; k++)
            atomic_store_explicit(ncl__word(l, k),
                                  atomic_load_explicit(ncl__emu_dev_w(l, k), memory_order_relaxed),
                                  memory_order_relaxed);
    } else {
        ncl__flushopt(l);
    }
}

/* Fence after invalidates, before the loads (EMU copies synchronously). */
static inline void ncl__meta_inv_fence(void)
{
#if defined(__x86_64__)
    if (ncl_mem.backend != NCL_BACKEND_EMU)
        _mm_mfence();
#endif
}

/* Word k of line l (k < NCL_LINE_WORDS); ncl_uc_load/store use word 0. */
static inline uint64_t ncl_uc_load_w(ncl_line_t *l, int k)
{
    ncl_dev_delay();
    if (ncl_meta_cached(l)) {
        /* Cached mapping: invalidate before reading what another node wrote. */
        ncl__meta_inv(l);
        ncl__meta_inv_fence();
    }
    return atomic_load_explicit(ncl__word(l, k), memory_order_relaxed);
}
static inline uint64_t ncl_uc_load(ncl_line_t *l) { return ncl_uc_load_w(l, 0); }

static inline void ncl_uc_store_w(ncl_line_t *l, int k, uint64_t v)
{
    ncl_dev_delay();
    atomic_store_explicit(ncl__word(l, k), v, memory_order_relaxed);
    if (ncl_meta_cached(l)) {
        /* Write back so other nodes can see it. Hardware writes back the
         * node's whole line, so EMU copies the node's copy of the line's other
         * words too: a stale copy of a word another node wrote overwrites it
         * at the device, as clwb/clflushopt would (design §2: the two-writer
         * announce line relies on causal order against exactly this). Word k
         * itself gets the VALUE, not a re-read of the private copy: a
         * same-node thread's concurrent invalidate may have refreshed the
         * private copy in between, which real hardware (coherent within the
         * node, clflushopt writes back dirty data) never loses.
         * emu_word_wb: only word k (the older, weaker model). */
        if (NCL_UNLIKELY(ncl_mem.debug_skip_meta_wb) && ncl_mem.split)
            return;
        if (ncl_mem.backend == NCL_BACKEND_EMU) {
            if (NCL_UNLIKELY(ncl_mem.emu_wb_tear_cycles)) {
                /* Torn line write: the stored word lands first, the node's copy of
                 * the rest of the line only after a delay. */
                atomic_store_explicit(ncl__emu_dev_w(l, k), v, memory_order_relaxed);
                ncl_lat_spin_cycles(ncl_mem.emu_wb_tear_cycles);
            }
            for (int j = 0; j < NCL_LINE_WORDS; j++) {
                if (j != k && ncl_mem.emu_word_wb)
                    continue;
                uint64_t w = j == k ? v
                                    : atomic_load_explicit(ncl__word(l, j), memory_order_relaxed);
                atomic_store_explicit(ncl__emu_dev_w(l, j), w, memory_order_relaxed);
            }
        } else {
            ncl__wb(l);
        }
    }
}
static inline void ncl_uc_store(ncl_line_t *l, uint64_t v) { ncl_uc_store_w(l, 0, v); }

/* ---- batched metadata reads -------------------------------------------- */

/* Batch invalidates for multi-line reads of CACHED lines (cached-flush, or the
 * scan region of a split layout): clflushopt every
 * line, ONE mfence, then all loads, which miss in parallel (about 2 round trips
 * instead of n). On uc (UC loads execute one at a time), emu and coherent the
 * loads stay serial, with early exit where the caller allows it, so behavior
 * there is unchanged.
 * All lines of one call must be in the same region (callers pass one array). 
 *
 * Ordering: the batch starts after earlier fences, so it is ordered after
 * earlier stores the same way a single ncl_uc_load is. Loads WITHIN a batch
 * are unordered: on non-coherent memory x86 load-load ordering does not hold
 * (it relies on snoops). A caller that needs one read before another must use
 * separate calls with ncl_fence() between them. Injected device latency
 * (dev_lat_ns) is charged once per batch: the accesses overlap. */
/* Scans (ncl_uc_scan_first_v) probe: they load the first candidate alone and
 * batch the rest only if it is 0; under contention the first, hinted, slot
 * usually decides. (Scanning in one batch, or serially, was the former -Q
 * batch|serial; probe was measured best on CXL, docs/backends.md.) */

/* Batched reads happen anywhere (cached-flush, or a split layout). */
static inline int ncl_meta_batching(void)
{
    return ncl_mem.backend == NCL_BACKEND_CACHED_FLUSH || ncl_mem.split;
}
/* Reads of l's region are batched. */
static inline int ncl_meta_batching_for(const ncl_line_t *l)
{
    return ncl_meta_cached(l);
}

/* out[k] = *ls[k] for k < n (all n loads, any backend). */
static inline void ncl_uc_load_many(ncl_line_t *const *ls, int n, uint64_t *out)
{
    if (n > 0 && ncl_meta_batching_for(ls[0])) {
        ncl_dev_delay();
        for (int k = 0; k < n; k++)
            ncl__meta_inv(ls[k]);
        ncl__meta_inv_fence();
        for (int k = 0; k < n; k++)
            out[k] = atomic_load_explicit(&ls[k]->v, memory_order_relaxed);
    } else {
        for (int k = 0; k < n; k++)
            out[k] = ncl_uc_load(ls[k]);
    }
}

/* As ncl_uc_load_many, but the loads are ordered: out[k+1] is at least as new
 * as the state out[k] observed (ncl_fence_ll between them; free on x86). */
static inline void ncl_uc_load_many_ordered(ncl_line_t *const *ls, int n, uint64_t *out)
{
    if (n > 0 && ncl_meta_batching_for(ls[0])) {
        ncl_dev_delay();
        for (int k = 0; k < n; k++)
            ncl__meta_inv(ls[k]);
        ncl__meta_inv_fence();
        for (int k = 0; k < n; k++) {
            if (k)
                ncl_fence_ll();
            out[k] = atomic_load_explicit(&ls[k]->v, memory_order_relaxed);
        }
    } else {
        for (int k = 0; k < n; k++) {
            if (k)
                ncl_fence_ll();
            out[k] = ncl_uc_load(ls[k]);
        }
    }
}

/* First j = (start + k) % n, k < count, j != skip, with arr[j] != 0 (*val = arr[j]); -1 if none.
 * Serial backends stop at the first hit; batched ones load the first candidate
 * alone and, if it is 0, the rest in one batch.
 * *nloads += metadata loads issued. */
static inline int ncl_uc_scan_first_v(ncl_line_t *arr, int n, int start, int count, int skip,
                                      uint64_t *nloads, uint64_t *val)
{
    uint64_t x;
    if (ncl_meta_batching_for(arr)) {
        ncl_line_t *ls[NCL_MAX_PARTICIPANTS];
        int idx[NCL_MAX_PARTICIPANTS];
        uint64_t v[NCL_MAX_PARTICIPANTS];
        int m = 0, k0 = 0;
        for (; k0 < count; k0++) {
            int j = (start + k0) % n;
            if (j == skip)
                continue;
            NCL_STAT(++*nloads);
            if ((x = ncl_uc_load(&arr[j]))) {
                *val = x;
                return j;
            }
            k0++;
            break;
        }
        for (int k = k0; k < count; k++) {
            int j = (start + k) % n;
            if (j != skip) {
                idx[m] = j;
                ls[m++] = &arr[j];
            }
        }
        if (m == 0)
            return -1;
        ncl_uc_load_many(ls, m, v);
        NCL_STAT(*nloads += (uint64_t)m);
        for (int k = 0; k < m; k++)
            if (v[k]) {
                *val = v[k];
                return idx[k];
            }
        return -1;
    }
    for (int k = 0; k < count; k++) {
        int j = (start + k) % n;
        if (j == skip)
            continue;
        NCL_STAT(++*nloads);
        if ((x = ncl_uc_load(&arr[j]))) {
            *val = x;
            return j;
        }
    }
    return -1;
}

/* Same, without the value. */
static inline int ncl_uc_scan_first(ncl_line_t *arr, int n, int start, int count, int skip,
                                    uint64_t *nloads)
{
    uint64_t v;
    return ncl_uc_scan_first_v(arr, n, start, count, skip, nloads, &v);
}

/* ---- protected data (cached) ------------------------------------------- */

/* Make this node's writes to [p, p+len) visible on the device. Whole cache
 * lines are written (a writeback can clobber a neighbor on the same line —
 * callers must not share lines between independently locked data). */
void ncl_data_writeback(const void *p, size_t len);
/* Same, but only ISSUES the writeback: no trailing fence. The caller must
 * ncl_fence() before any store that lets another node read the data (that
 * fence waits for the clflushopts). Lets independent loads overlap the
 * flushes (docs/backends.md). */
void ncl_data_writeback_nofence(const void *p, size_t len);

/* Discard this node's cached copy of [p, p+len) so later reads fetch the
 * device contents. Must not be called while holding unwritten dirty data in
 * the range (EMU discards it, matching an invalidate-without-writeback). */
void ncl_data_invalidate(const void *p, size_t len);

/* Offset <-> pointer helpers (data region, node view). */
static inline void *ncl_data_ptr(ncl_off_t off) { return ncl_mem.data + off; }
static inline ncl_off_t ncl_data_off(const void *p)
{
    return (ncl_off_t)((const char *)p - ncl_mem.data);
}
static inline void *ncl_meta_ptr(ncl_off_t off) { return ncl_mem.meta + off; }
static inline void *ncl_scan_ptr(ncl_off_t off) { return ncl_mem.scan + off; }

#endif
