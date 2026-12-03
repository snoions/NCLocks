# Metadata backends: uncached vs explicit flush, and batched reads

Two ways to keep hot metadata consistent across nodes (design §2):
- **`uc`**: really uncached (PAT UC-, `kmod/ncl_uc.ko`).
- **`cached-flush`**: ordinary cached memory with `clflushopt` after every store and
  `clflushopt; mfence` before every load.

On this host `cached-flush` is a timing stand-in only. The host is coherent, so it cannot
expose missing flushes, and a flush of a line another core has modified costs a coherence
writeback that real non-coherent hardware would not pay.

## Where a flush can go early, and where it cannot

- **Stores** are already flushed as early as possible (`store; clflushopt`). The flush is
  asynchronous and only waited on at the next fence. Almost every store is followed by the
  fence that orders it (store-fence-load), so there is no independent work to overlap.
- **Single loads** cost two serialized trips: invalidate, then miss.
- **Do not issue an invalidate before the fence that orders an earlier store.** An
  example is `store X; flush X; flush Y; mfence; load Y`. A hardware prefetcher can
  re-fetch Y between its flush and the fence, and fences do not order prefetches. That
  copy predates X becoming visible, which is the store-to-load reordering Dekker forbids.
  For the same reason, protected data must not be invalidated before the lock is acquired.
- **Multi-line reads can be batched:** `clflushopt` every line, one `mfence`, then all
  loads, which miss in parallel. That is about 2 trips instead of K. UC loads execute one
  at a time, so the `uc` backend cannot do this.
- **Loads within a batch are unordered.** x86 load-load ordering relies on coherence
  snoops, which other hosts never send. Where an algorithm needs one read before another
  (the splitter's `door` before `present[]`), separate calls with a fence are required.
  UC loads give that order for free.

## Implementation (`include/ncl/mem.h`)

- `ncl_uc_load_many(lines, n, out)` and `ncl_uc_scan_first(arr, n, start, count, skip,
  &loads)`: batched on `cached-flush`. On `uc`, `emu` and `coherent` they are serial with
  early exit at the first set slot, so behavior on those backends is unchanged. Injected
  device latency (`-L`) is charged once per batch.
- Sites:
  - the splitter scans (release reopen check with `-F scan`, `ncl_splitter_reset_if_quiet`);
  - Lamport's slow-path `b[]` scan (a batched first pass; only nonzero slots are polled);
  - the Peterson wait (`flag[other]` and `turn` together);
  - 2b `pick_waiter` with `-X scan`;
  - the lock server's poll round (all N queue slots).
- Scans probe first (below). The A/B switch `-Q probe|batch|serial` was removed after these
  measurements; CSV column `meta_batch` is `probe` where reads are batched, else `serial`.
- Server poll on serial backends keeps load-then-process per slot. A first version loaded
  all N slots before processing any; on `uc` at N=8 that delayed each grant by up to 7
  uncached loads (about 500 ns) and cost 35% capacity (1.21 -> 0.80M).
- Tests: `stress_*_cached-flush_batch_n8` (`-F scan`, N=8) and
  `stress_tournament_cached-flush_batch_handoff_scan`. On this coherent host these check
  the batch index logic, not flush or fence placement.

## Per-operation cost (`ncl_memlat`, one core)

| | uc | cached-flush |
|---|---|---|
| 1 load | 70 ns | 99-106 ns |
| store + fence | 49 ns | 114-128 ns |
| store; fence; load (one Dekker step) | 118 ns | 145-201 ns |
| 3-line scan, serial / batched | ~230 ns / - | 290 / 109 ns |
| 7-line scan, serial / batched | 531 ns / - | 620-659 / 112-116 ns |
| unsafe: invalidate before the fence | - | 118-145 ns |

The batch cost is nearly flat in K. With real CXL latencies L the gap grows: about K*L
serial versus about 2L batched.

## Locks (uc, N=8 x 1, 200 ns CS, `-B 16`, servers `-Y sibling`, 3 interleaved reps)

Raw data: `results/backends_batch_uc_cf.csv` (`variant` column; `cf` = cached-flush).

**Capacity** (closed loop, Mops/s, fairness min/max):

| | uc | cf batch | cf serial |
|---|---|---|---|
| Lamport | 0.50 (0.85) | 0.49 (0.68) | 0.46 (0.74) |
| tournament | 1.70 | 1.64 | 1.60 |
| hybrid `-F hint` | 1.12 | 0.93 | 0.94 |
| hybrid `-F scan` | 1.13 | 0.91 | 0.95 |
| server | 1.21 | **1.24** | 0.95 |
| fastsrv | 1.06 | 0.99 | 0.88 |
| tournament 2b `-X scan` | 0.92 | 0.97 | 1.02 |

**Uncontended** (Poisson 100k; acquire p50 / hold = sojourn p50 − acquire p50):

| | uc | cf batch | cf serial |
|---|---|---|---|
| tournament | 575 / 416 ns | 767 / 512 ns | 767 / 512 ns |
| Lamport | 383 / 384 ns | 495 / 496 ns | 543 / 480 ns |
| hybrid `-F scan` | 543 / 992 ns | 703 / **640** ns | 703 / 1152 ns |
| tournament 2b `-X scan` | 959 / 960 ns | 1215 / **512** ns | 1215 / 1088 ns |

**Moderate load** (Poisson 600k, acquire p50 / p99): server uc 1.2 / 7.4 us, cf batch
1.1 / 6.9 us, cf serial 1.5 / 10.8 us. Tournament 2b `-X scan`: uc 2.0 / 10.8 us, cf batch
1.6 / 7.2 us. Hybrid `-F scan`: uc 1.5 / 10.8 us, cf batch 2.7 / 18 us.

## Reading the results

- **Batching wins where a read touches every line:**
  - a release scan that finds nobody: the hybrid and 2b release scans are 350-450 ns
    faster than uc, and 500-575 ns faster than serial cached-flush;
  - the server poll: +30% capacity over serial cached-flush, slightly above uc.
- **It loses a little under saturation.** The serial scan stops at the first set slot,
  usually the first one read, while the batch reads all of them. Hybrid `-F scan` and 2b
  `-X scan` lose 4-5% capacity against serial. Part of this is the testbed: flushing lines
  that other cores keep modifying costs coherence traffic here. The probe-first refinement
  (next section) recovers this.
- **Everything else favors uc:** single-word polls, stores, and store-fence-load steps.
  Lock acquisition is 110-200 ns slower on cached-flush for every algorithm.
- **Best of both would be per-region memory types:**
  - uncached for words that are polled or handed off;
  - cached + batched flush for arrays that are scanned (`present[]`, `announce[]`, `b[]`,
    server queues).

  This brings in the cached-metadata requirements of design §1: no clean writebacks,
  and padding to the host's writeback granularity. Implemented as `-U split`; see
  "Per-region memory types" below.

## Probe first, then batch (formerly `-Q probe`; now the only mode)

`ncl_uc_scan_first` reads the first candidate alone (one `flushopt; mfence;
load`). If that slot is 0, it batches the rest. The first candidate is the hinted or next
slot (`reset_hint`, me+1). Under contention it usually decides, so a saturated scan costs
one load as in serial mode; an empty scan costs one load plus one batch. Only scans
change; `ncl_uc_load_many` (Peterson wait, server poll) still reads all lines.

cached-flush, N=8 x 1, 3 interleaved reps (`results/scan_probe_cf.csv`):

| | serial | batch | probe |
|---|---|---|---|
| tournament 2b `-X scan`, capacity | 1.061M | 1.008M | **1.059M** |
| tournament 2b `-X scan`, hold at 100k | 960 ns | 512 ns | **576 ns** |
| tournament 2b `-X scan`, 600k p50 / p99 | 2.2 / 9.2 us | 1.5 / 6.7 us | **1.6 / 6.9 us** |
| hybrid `-F scan`, capacity | 0.930M | 0.909M | **0.931M** |
| hybrid `-F scan`, hold at 100k | 1152 ns | 672 ns | **704 ns** |
| Lamport, capacity (fairness) | 0.441M (0.77) | 0.493M (0.70) | 0.484M (0.74) |

Probe matches serial at saturation (release loads per acquisition: 1.00 vs 7.00 for
batch) and stays within one histogram bucket of batch when the scan finds nothing. Hybrid
`-F hint` (scans only in `ncl_splitter_reset_if_quiet`, which already pre-checks the hinted
slot) is unchanged within noise: 0.94 / 0.91 / 0.90M.

## Does the protocol ranking change? (N=8 x 1, 200 ns CS, defaults, 3 interleaved reps)

**Note:** hybrid and fastsrv rows below use the then-default `-F hint`, which has a
reset race (`docs/hybrid.md`, "Reset race"). The safe default `-F scan` costs about
450-580 ns uncontended at N=8 on uc and moves the hybrid behind the tournament
uncontended.

Raw data: `results/ranking_uc_cf_n8.csv`, with 2b at the current default `-G before`. An
earlier run with lazy announce is in `results/ranking_uc_cf_n8_lazy.csv`, where
Lamport-2b collapsed on cached-flush; see `docs/handoff.md`, "Announce placement
revisited". cf = cached-flush (probe scans).

**Capacity** (closed loop, Mops/s; fairness 1.00 unless noted):

| rank | uc | cached-flush |
|---|---|---|
| 1 | tournament 1.70 (0.99) | tournament 1.62 |
| 2 | server chain 1.58 | server chain 1.49 |
| 3 | server 1.21 | server 1.22 |
| 4 | hybrid 1.13 | **hybrid-2b 1.08** |
| 5 | fastsrv 1.10 | **tournament-2b 1.04** |
| 6 | Lamport-2b 0.94 | **Lamport-2b 1.02** |
| 7 | tournament-2b 0.93 | fastsrv 0.96 |
| 8 | hybrid-2b 0.92 | hybrid 0.91 |
| 9 | Lamport 0.50 (0.86) | Lamport 0.46 (0.61) |

**Uncontended** (Poisson 100k; sojourn p50 = acquire + hold):

| rank | uc | cached-flush |
|---|---|---|
| 1 | Lamport 767 ns | Lamport 991 ns |
| 2 | tournament 991 | hybrid 1343 |
| 3 | hybrid, fastsrv 1087 | tournament 1343 |
| 4 | Lamport-2b 1279 | fastsrv 1471 |
| 5 | tournament-2b 1535 | Lamport-2b 1599 |
| 6 | hybrid-2b 1599 | tournament-2b 1791 |
| 7 | server, server chain 2175 | hybrid-2b 1919 |
| 8 | | server, server chain 3199 |

**Moderate load** (Poisson 600k; acquire p50 / p99):

| rank | uc | cached-flush |
|---|---|---|
| 1 | tournament 0.6 / 3.1 us | tournament 0.9 / 4.4 us |
| 2 | **hybrid 0.9 / 9.7 us** | server 1.2 / 7.4 us |
| 3 | server chain 1.2 / 4.9 us | server chain 1.2 / 6.4 us |
| 4 | server 1.2 / 7.2 us | tournament-2b 1.9 / 10 us |
| 5 | fastsrv 1.7 / 16 us, tournament-2b 1.7 / 11 us | fastsrv 2.3 / 20 us |
| 6 | Lamport-2b 2.0 / 19 us | Lamport-2b 2.6 / 22 us |
| 7 | hybrid-2b 2.9 / 19 us | **hybrid 2.9 / 22 us** |
| 8 | | hybrid-2b 4.6 / 25 us |
| - | Lamport saturated (20% unserved) | Lamport saturated (18%) |

What changes on cached-flush:
- **The top three are the same in every metric.** Tournament first; server chain and
  server next in capacity and at 600k; last uncontended, because of the idle server's poll
  backoff.
- **All three 2b gates move ahead of fastsrv and Phase 1 hybrid in capacity** (uc: last
  three before Lamport). Their handoff cycle has fewer serialized uncached loads, and
  batched scans plus the shared fence help.
- **Phase 1 hybrid drops** from 2nd to 7th at 600k, and from 4th to 8th in capacity.
- **Tournament and hybrid tie uncontended** (1343 ns): each of the tournament's log N
  levels pays a flush plus fence per load, while the hybrid's fast path is O(1).
- **Lamport stays first uncontended** and starves under load on both backends.

## Overlapping the data writeback with release-path loads (`-O on|off`, default on)

Only the store that hands the lock to another node has to wait for the data writeback.
Two release paths load metadata before that store: 2b (`pick_waiter`) and the (c) chain
(the `succ[]` load). With overlap, `ncl_release` issues the data flushes without the
trailing fence (`ncl_data_writeback_nofence`). The fence those paths already have before
the handoff store then waits for the flushes: `handoff_release` before the owner store,
`ncl_srv_chain_release` before the grant store, and `send()` before REL. The other release
paths (Lamport, tournament, hybrid, fastsrv, Phase 1 server) start with a store, so they
keep the fenced writeback. Emu's writeback is a synchronous copy, so emu cannot detect a
misplaced fence here; correctness rests on the fence placement listed above.

**`ncl_memlat`** (one metadata load next to K dirty data-line flushes; fence first vs load
first):

| K | uc: fence, load | uc: load, fence | cf: fence, load | cf: load, fence |
|---|---|---|---|---|
| 1 | 201 ns | 201 ns | 203 ns | 191 ns |
| 8 | 230 ns | 237 ns | 252 ns | 239 ns |
| 64 | 578 ns | 671 ns | 616 ns | 652 ns |

A UC load does not get ahead of outstanding `clflushopt`s: it waits for them, as if they
were older stores (UC is strongly ordered). So on `uc` there is nothing to overlap.

**Locks** (N=8 x 1, 2b and chain, 3 interleaved reps; `results/wb_overlap_uc_cf.csv`):

| | footprint | closed off -> on | hold at 100k off -> on |
|---|---|---|---|
| tournament 2b, uc | 64 B / 4 KB | 0.920 -> 0.920 / 0.582 -> 0.592M | 512 -> 512 / 960 -> 960 ns |
| tournament 2b `-X scan`, uc | 64 B / 4 KB | 0.917 -> 0.933 / 0.585 -> 0.597M | unchanged |
| chain (server), uc | 64 B / 4 KB | 1.535 -> 1.589 / 0.785 -> 0.793M | 384 -> 320 / 896 -> 896 ns |
| tournament 2b `-X scan`, cf batched | 64 B / 4 KB | **0.949 -> 1.007 / 0.610 -> 0.644M** | 512 -> 512 / **1152 -> 1024 ns** |

- **uc:** 0-3%, about the run-to-run noise; hold times are within one histogram bucket.
- **cached-flush:** +6% capacity, and 128 ns less hold at 4 KB. That gain is not real
  overlap: the data flushes and the batched `announce[]` flushes now share ONE `mfence`
  instead of two.
- A few runs (minimums 0.47-0.96M) were disturbed by a micro-benchmark I ran concurrently
  by mistake. The medians are unaffected.

The default stays on: neutral on `uc`, and on cached-flush it saves a fence.

## Per-region memory types (`-U split`)

`-U split` (uc and emu) keeps single words uncached and moves the scanned arrays
(Lamport `b[]`, `present[]`, `announce[]`, server queue rings) to a cached region with
explicit writeback after each store and invalidate before each batched or probe-first
read (design §2, the option below the region table). On uc that region is ordinary WB
memory plus `clflushopt`; on this coherent host it measures cost only. Correctness comes
from emu, where the region has per-node private views and `--skip-meta-wb` /
`--skip-meta-inv` make stress fail (ctest `emu_split_detects_*`).

**Per operation** (`ncl_memlat uc 7 split`, one core):

| | ns |
|---|---|
| UC store; UC load | 89 |
| cached store + flush; UC load | **185** |
| UC store; mfence; UC load | 119 |
| cached store + flush; mfence; UC load | **191** |
| 1 load, scan region (flush, mfence, load) | 96 (UC: 86) |
| 7-line scan, scan region batched | **112** (UC serial: 540) |

A UC access waits for earlier `clflushopt`s to finish writing to memory, so every cached
store costs about 100 ns more than a UC store as soon as an uncached access follows,
which it always does. Batched scans save about 430 ns, but only when a scan reads many
lines (a scan that finds nobody, or the server poll).

**Locks** (N=8 x 1, 200 ns CS, defaults, 3 interleaved reps, medians;
`results/split_layout_uc_n8.csv`):

| | capacity uc / split / cf (Mops/s) | 100k sojourn p50 uc / split / cf (ns) | 600k acquire p50 uc / split / cf (us) |
|---|---|---|---|
| Lamport | 0.50 / 0.50 / 0.48 | 767 / 863 / 991 | saturated |
| tournament | 1.69 / 1.68 / 1.65 | 991 / 991 / 1343 | 0.6 / 0.6 / 0.9 |
| hybrid | 1.12 / 1.04 / 0.87 | 1087 / 1215 / 1407 | 1.0 / 1.0 / 2.8 |
| server | 1.23 / **1.32** / 1.20 | 2175 / 3071 / 3199 | 1.1 / 1.1 / 1.2 |
| fastsrv | 1.03 / 0.98 / 0.96 | 1087 / 1215 / 1407 | 1.6 / 1.7 / 2.2 |
| Lamport-2b | 0.89 / 0.83 / 0.98 | 1343 / 1599 / 1535 | 2.3 / 2.7 / 2.6 |
| tournament-2b | 0.93 / 0.86 / 1.01 | 1535 / 1727 / 1919 | 1.7 / 2.2 / 1.9 |
| hybrid-2b | 0.93 / 0.87 / 1.03 | 1599 / 1855 / 1983 | 2.8 / 3.6 / 5.1 |
| server chain | 1.66 / 1.67 / 1.54 | 2175 / 3071 / 3199 | 1.2 / 1.0 / 1.2 |

Fairness matches the uc column except Lamport (0.92 uc, 0.82 split).

- **On this host split is not the best of both.** Only the lock server gains capacity
  (+7%, from the batched poll). The tournament has no scanned arrays and is unchanged.
  Everything else is slower than uniform uc: uncontended by 100-250 ns (one or two
  cached stores per acquisition, each followed by uncached accesses), and the 2b
  variants by 6-8% in capacity. With 2b under contention, the adaptive `pick_waiter` probes one slot,
  so there is no long scan to save.
- **The lock servers lose about 900 ns uncontended** on split, as on cached-flush (3199
  ns). Not yet explained; the poll itself is cheaper.
- **What would change the verdict:** the 100 ns penalty is the time to write a flushed
  line to memory before a UC access may proceed. On a CXL device both costs grow with the
  link latency, and so does the cost of each extra serialized uncached load, so the
  balance at larger N and on real hardware is open. A store path that does not wait (a
  cached store whose flush is not followed by an uncached access before the next fence)
  would need protocol changes, not a layout change.

## Measurement overhead of the diagnostic counters

The lock paths count events for diagnosis (path mix, gate entries, polls, retries,
scan loads, server rounds): plain increments of node-local memory, plus branches on the
run's `cfg` options. `cmake -DNCL_STATS=OFF` compiles the counters out (`NCL_STAT()` in
`include/ncl/config.h`); throughput, latency and fairness are counted by `ncl_bench`
itself, and the stress test's acquire/release balance stays. Dev box, 8x1, 200 ns CS,
`-B 16`, 2 s, 3 reps interleaved, ratio stats-off / stats-on:

| | coherent L=1 | coherent L=256 | cached-flush L=1 | cached-flush L=256 |
|---|---|---|---|---|
| tournament Phase 1 | 1.002 | 1.006 | 0.974 | 1.002 |
| lamport Phase 1 | 1.024 | 1.015 | 1.010 | 1.008 |
| tournament 2b (`--ho all`) | 1.020 | 1.018 | 1.020 | 1.008 |
| tournament 2b `--ho none` | 0.997 | 1.017 | 0.977 | 1.002 |
| lamport 2b (`--ho all`) | 1.011 | 1.019 | 0.999 | 1.007 |
| server chain | 1.020 | 1.013 | 1.006 | 1.013 |

The counters cost 0-2%, in the same proportion for every variant. That is within the
run-to-run noise at L=1 (sd 1-3%) and measurable only at L=256 on coherent memory, the
fastest case (sd <0.1%). Fairness is unchanged. On CXL, where a metadata round trip
takes several times longer than with cached-flush on the dev box, the share is smaller
still. Rankings and the `--ho` comparisons are unaffected. Option branches are in both
builds; they read the constant `cfg` and are always predicted the same way.

## Device concurrency (`ncl_memconc`)

`ncl_memconc -b uc|cached-flush|coherent -T 1,2,4,... -o ops [--mem-node N] [--wb clwb]
[-C]`: T pinned threads (process CPUs in order; more threads than CPUs is refused) issue
one access pattern on their own lines (2-line stride for metadata, 4 for data) for `-s`
seconds; one row per (op, T) with aggregate Mops/s, ns per op per thread and the
per-thread min/max. It asks whether the device serves concurrent accesses in parallel,
and separates the uncached memory type from partial writes. Ops:

- `load`, `store` (8 bytes, no fence), `storef` (store + mfence), `dekker` (store own
  line, mfence, load the next thread's line): metadata through the backend (UC on uc,
  flush around the access on cached-flush).
- `shload`: all threads load the same metadata line (a polled hot spot).
- `wb64`: write the own cached data line, writeback (clflushopt or `--wb clwb`), sfence: a
  full-line write.
- `nt8` / `nt64`: one 8-byte movnti / eight filling the line, sfence: a partial vs a full
  line write from write-back memory, with no UC mapping involved.
- `rdbatch` / `wbbatch`: 64 own data lines per batch, flushed then loaded (64 misses in
  flight) / written and written back; counted per line. They measure the bandwidth the
  device sustains (`line_gbps` = Mops x 64 B), to compare with what the uc ops reach.

If the uc ops flatten at a `line_gbps` well below `rdbatch`/`wbbatch`, the limit is not
device bandwidth. Then, if uc `store`/`storef` flatten while `nt64` and `wb64` scale, and
`nt8` flattens too, the limit is partial writes; if `nt8` scales, it is the UC path. Sweep phase
`conc` (`scripts/cxl_sweep.sh conc`) runs uc (pool on MEMNODE), cf on MEMNODE and cf on
the CPU node's DRAM, at T = 1-60.

Dev box (uc pool and cf on node 0 DRAM, T = 1 / 8, Mops/s): uc `load` 11.5 / 142, `store`
32 / 246, `storef` 22 / 170, `dekker` 8 / 76; `nt8` 22 / 211, `nt64` 21 / 199, `wb64` 7.6 /
62; `rdbatch` 9.5 / 32 GB/s (flat from T=8), `wbbatch` 7.4 / 18 GB/s (peak at T=4).
Everything else scales with T except `shload`, which stops at ~21M/s from T=4 on every
backend: same-line loads are served one at a time (the reason waiters poll their own
line, `--wait own`).
