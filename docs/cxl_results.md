# Results on the CXL host (sweep of 2026-11-12)

Host: 2 x 60 cores, CXL 2.0 memory expander as NUMA node 2 attached to socket 0
(`docs/cxl_host.md`). Every run: `numactl --cpunodebind=0 --membind=0`, shared regions
bound to node 2 (`--mem-node 2`), uc pool from `ncl_uc.ko nid=2` (UC-, checked per page),
200 ns CS, `-B 16`, 3 s, 3 interleaved reps, medians; servers `-Y next` (own cores).
Raw CSVs: `results/cxl_20261112_2329/`; tables: `scripts/cxl_summary.py <dir>`. All 1128
runs completed. The spread across reps is mostly below 5%; the largest is 23% (aksrv 4x1 cf).

Configurations:
- `uc_split_clwb`: `-b uc -U split --wb clwb`;
- `cf_clwb`: `-b cached-flush --wb clwb`.

Fairness is per-node min/max completions. All throughputs are k acquisitions/s. Every
phase except "Many locks" uses one lock (`-l 1`), i.e. maximum contention.

The host is still hardware-coherent. CXL contributes latency and device behaviour, while
non-coherence is emulated as before (uc = really uncached, cf = cost stand-in).

## Per-operation cost (`ncl_memlat`, uc pool on node 2)

| | ns |
|---|---|
| 1 UC load | 474-523 |
| UC store + mfence | 610-655 |
| Dekker step (store, fence, load) | ~1000 |
| 7 UC stores, then mfence | 4513 (each ~645: **UC stores serialize**) |
| 7 cached stores + clflushopt, mfence | 1454 |
| 7 cached stores + clwb, mfence | **401** |
| re-read after clwb / after clflushopt | 333 / 711 |
| 7-line scan, split batched / UC serial | 559 / 3030 |

On this platform every per-operation cost is about 5x the dev box, and the writeback
instruction matters: `clwb` keeps the line and its writebacks overlap.

## Phase 1 (closed loop)

Throughput (fairness in parentheses where below 0.99):

| alg | 4x1 cf / uc | 8x1 cf / uc | 16x1 cf / uc | 32x1 cf / uc | 16x3 cf / uc |
|---|---|---|---|---|---|
| tournament | **511 / 457** | **503 / 468** | **503 / 438** | **486 / 359** | **473 / 419** |
| server | 316 / 357 | 326 / 339 | 344 / 331 | 266 / 257 | 309 / 295 |
| aksrv | 263 / 260 | 290 / 290 | 289 / 284 | 244 / 233 | 260 / 265 |
| fastsrv | 263 / 264 | 277 / 270 | 256 / 255 | 230 / 216 | 241 / 232 |
| hybrid | 255 / 217 | 254 / 213 | 246 / 202 | 248 / 189 | 230 / 193 |
| ak | 204 (0.83) / 161 (0.84) | 190 (0.87) / 155 (0.81) | 164 (0.96) / 126 (0.86) | 155 / 118 (0.97) | 157 (0.92) / 118 (0.88) |
| lamport | 120 (0.91) / 106 (0.72) | 70 (0.68) / 54 (0.83) | 38 (0.79) / 27 (0.92) | 19 (0.81) / 13 (0.85) | 36 (0.84) / 27 (0.90) |

- **The tournament wins at every N, and is nearly flat in N.** It loses only 5% from 4 to
  32 nodes on cf, and 21% on uc.
- **The fast paths do not pay under saturation.** Hybrid, fastsrv and aksrv take the
  fast path 0% of the time, so they pay the fast-path cost and then the slow path. AK
  takes it 0-33% of the time and is unfair.
- **cf beats uc by 10-45%** for all but the servers. This is the cost of each serialized
  UC access versus a cached access with a `clwb`.
- **Lamport collapses** as O(N) serialized ~500 ns loads, 13k/s at 32 nodes.

**Ablation** (layout and writeback, 8x1 / 16x1, uc):

| alg | uniform + clflushopt | split + clflushopt | split + clwb |
|---|---|---|---|
| server | 206 / 118 | 300 / 279 | **339 / 331** |
| fastsrv | 186 / 113 | 226 / 208 | 270 / 255 |
| aksrv | 187 / 113 | 269 / 246 | 290 / 284 |
| tournament | 431 / 418 | 442 / 408 | 468 / 438 |
| hybrid | 201 / 192 | 194 / 189 | 213 / 202 |
| ak / lamport | 155 / 127, 49 / 24 | 155 / 127, 54 / 27 | 155 / 126, 54 / 27 |

**The split layout reverses the dev-box verdict for the servers**, which gain +46% at 8
nodes and 2.4x at 16 from split alone (batched polls of the queue rings), and 1.65x /
2.8x with `clwb`. `clwb` adds 6-23% to the other algorithms; AK and Lamport are unchanged.

**Coherent baselines** (`base`, cached memory, real coherence): at T=1, tournament 1.66-1.96 M/s and
pthread 1.29-1.47 M/s; pthread fairness is 0.82-0.97. Node 2 and node 0 give the same results
within noise, because the hot lines stay in the caches. So the non-coherent tournament on
CXL pays 3.4-4.6x versus coherent locking on the same memory.

## Phase 2a (local handoff, `-M local -K 64`, T=3)

Every algorithm reaches 1.2-1.6 M/s, with 98.5% local handoffs, and the tournament is
again first (1.46-1.58 M). Fairness is 1.0 except for the unfair global algorithms, where
the local cap turns their unfairness into node starvation: AK 0.5-0.68, Lamport 0.19-0.91.

## Phase 2b (cross-node handoff, `-M handoff`)

With T=3 the results look like 2a (1.1-1.5 M/s, 98.5% local). With T=1 every handoff is
global:

| alg | 4x1 cf / uc | 8x1 cf / uc | 16x1 cf / uc | 32x1 cf / uc | owner polls/acq at 32 (cf / uc) |
|---|---|---|---|---|---|
| server chain | **397 / 373** | **393 / 361** | **386 / 351** | **356 / 320** | 0 (polls own grant slot) |
| tournament-2b | 325 / 229 | 234 / 145 | 135 / 75 | 67 / 38 | 38 / 64 |
| hybrid-2b | 227 / 178 | 233 / 193 | 183 / 78 | 92 / 28 | 26 / 89 |
| ak-2b | 163 / 123 | 163 / 128 | 124 / 75 | 75 / 39 | 33 / 62 |
| lamport-2b | 200 / 202 | 112 / 108 | 72 / 65 | 39 / 35 | 67 / 70 |

Fairness is 1.0 throughout. Compared with Phase 1 at the same N (tournament uc: 457 /
468 / 438 / 359), **the gate algorithms lose throughput roughly as 1/N in 2b**, down to
about 10% of Phase 1 at 32 nodes, while the server chain is flat. On the dev box at N=8,
tournament-2b reached 55% of Phase 1; here it reaches 31%.

**Hypothesis (to verify): the shared owner field is a hot spot on the device.** The
`-M handoff` waiters all poll one uncached `owner` word, with backoff capped at `-B 16`
pauses (`src/lock.c`, the wait loop after `ncl_base_unlock`). Polls per acquisition grow
as ~2N. At 32 nodes on uc, one handoff takes ~26 us, which means each waiter completes
only about 2 polls per handoff, or ~13 us per poll against a 500 ns unloaded load. That
fits same-address accesses being served one at a time (~400 ns each) at the device or
home agent, with the releaser's handoff store and the new owner's load queued behind the
other waiters' polls. Phase 1 does not see this, because each tournament node has two
contenders and they spin on different lines. The server chain does not see it either,
because every waiter polls its own grant slot (the MCS local-spinning argument, now on a
memory device).

**Backoff check** (tournament, uc split clwb, T=1, 3 reps, spread below 2%):

| -B | 2b 16x1 k/s (owner polls/acq) | 2b 32x1 | Phase 1 16x1 / 32x1 |
|---|---|---|---|
| 16 | 74.8 (31.0) | 38.2 (64.0) | 443 / 362 |
| 64 | 78.1 (29.5) | 40.1 (60.8) | 443 / 369 |
| 256 | 89.6 (25.4) | 44.8 (54.0) | 444 / 377 |
| 1024 | **103.5** (21.0) | **61.5** (38.4) | 442 / 380 |
| 4096 | 57.8 (18.8) | 56.8 (25.5) | 439 / 383 |

The check supports the hypothesis. Up to `-B 1024`, the handoff interval (1/throughput)
equals owner polls per acquisition × 420-460 ns at both N. The owner line serves one
access at a time, and every handoff waits behind all queued polls. Slower polling helps,
by +38% at 16 nodes and +61% at 32. At 4096 pauses the polls no longer saturate the line
(~900 ns per poll), but the new owner notices its handoff late, so throughput drops again.
That is the classic global-spinning trade-off. Even at its best, tournament-2b stays at
23% of Phase 1 at 16 nodes and 16% at 32, and far below the server chain (351k / 320k).
**Backoff tuning cannot fix this. The waiters must stop sharing a polled line.**

Fix, `--wait own` (`docs/handoff.md`, "Own-line wait"; now the default): the releaser
writes `owner = j`, then a grant word in j's own announce line. Waiters poll that line.
In the version measured below they re-read `owner` every 16th poll. The interval now
doubles after each re-read (16, 32, 64, ...) because of the Lamport result below.

**`--wait own` vs `owner`** (`results/cxl_20261113_0334/own.csv`, 3 reps, medians;
k acq/s, cf / uc split):

| alg | 4x1 | 8x1 | 16x1 | 32x1 | 16x3 |
|---|---|---|---|---|---|
| tournament owner | 331 / 227 | 241 / 142 | 137 / 75 | 69 / 39 | 1269 / 1156 |
| tournament **own** | 314 / 261 | 315 / 250 | **302 / 233** | **246 / 185** | 1411 / 1392 |
| hybrid owner | 219 / 181 | 221 / 194 | 173 / 80 | 91 / 28 | 1275 / 1163 |
| hybrid **own** | 223 / 182 | 274 / 209 | 266 / 191 | **243 / 174** | 1424 / 1404 |
| ak owner | 167 / 128 | 167 / 128 | 123 / 80 | 77 / 40 | 1288 / 1148 |
| ak **own** | 181 / 125 | 201 / 141 | 196 / 134 | 183 / 127 | 1419 / 1396 |
| lamport owner | 215 / 209 | 121 / 111 | 71 / 65 | 40 / 37 | 1266 / 1147 |
| lamport **own** | 322 / 274 | 303 / 242 | 155 / 90 | 44 / 32 | 1423 / 1404 |

Fairness is 1.0 everywhere, there are no missed announces, and the rep spread is mostly
below 5%. The worst spread is lamport own cf at 16x1, 39%.
- **The 1/N collapse is gone for tournament, hybrid and AK.** At 32 nodes they run
  2.4-6x faster than with `owner`, and tournament keeps 78% (cf: 80%) of its 8-node
  throughput. Owner polls per acquisition fall from ~2N to 3-9, and lock p99 at 32x1
  drops from 0.6-1.4 ms to 0.15-0.33 ms.
- **With local handoff (16x3), `own` adds 10-22%.** It reaches 1.39-1.42 M/s, about the
  same as 2a without cross-node handoff (tournament 1.46 M).
- **Lamport at 32 nodes does not improve.** Its waits are long (406-523 grant polls per
  acquisition), so the every-16th-poll rechecks still put 25-32 owner loads on each
  acquisition, ~13 us of owner-line time per handoff. The fixed recheck interval
  reintroduces the hot spot whenever waits are long. The doubling interval (now the
  default) bounds this to O(log wait); see below.
- **Doubling re-read** (`results/cxl_20261113_0423/own.csv`, same sweep; `owner` mode as
  the control matches the run above within ±6.5%, mean −0.2%). Owner polls per
  acquisition with `own` fall to 2-4.6 at 32 nodes, from 3.6-32 with the fixed interval:

  | `own`, cf / uc | fixed every 16th | doubling |
  |---|---|---|
  | lamport 16x1 | 155 / 90 | **210 / 124** (+36-38%) |
  | lamport 32x1 | 44 / 32 | **65 / 46** (+42-47%) |
  | tournament 32x1 | 246 / 185 | **290 / 222** (+18-20%; lock p99 147 → 115-147 us) |
  | hybrid / ak 32x1 | 243 / 174, 183 / 127 | 254 / 180, 188 / 131 (+3-4%) |

  Everything else is unchanged within noise (±5%), fairness is 1.0, and there are no
  missed announces. Lamport at 32 nodes is still slow (45-65k). Its owner traffic is now
  small (4.6 loads per acquisition), so the remaining cost is its gate and ~420 grant
  polls per wait, not the owner line.
- **Still below the alternatives at T=1.** Tournament-2b with `own` (uc 240k / 222k at
  16 / 32 nodes, doubling) stays below both Phase 1 (438k / 359k) and the server chain (351k /
  320k). The gate, announce and grant cost more than they save when every handoff
  crosses nodes.

### Shorter handoff path (`ho` phase, `--ho`)

`results/cxl_20261114_0711/ho.csv`: cf (`cf_clwb`) only, 3 reps, 336 runs, spread
<=10% except Lamport at L=1 (up to 28%). `errors.log` holds only the uc preflight's
`/dev/ncl_uc` "Permission denied"; no run failed. Options: `none`, `grant,clear`, and
`all`, which in this run was `grant,clear,prepick` (`prepick` has since been removed; see
below). k/s:

| T=1, L=1 | 4x1 | 16x1 | 32x1 | Lamport gate retries/acq at 16 / 32 |
|---|---|---|---|---|
| Phase 1 tournament | 510 | 504 | 499 | |
| server chain | 403 | 388 | 365 | |
| tournament-2b none -> grant,clear | 314 -> **429** | 304 -> **455** | 292 -> **462** | |
| hybrid-2b | 223 -> 238 | 273 -> 265 | 259 -> 258 | |
| ak-2b | 183 -> 185 | 202 -> 188 | 191 -> 183 | |
| lamport-2b | 333 -> 204 | 185 -> **65** | 71 -> **38** | 1.0 -> 5.8 / 4.3 -> 9.3 |

- **`grant,clear` helps only the tournament** (1.37-1.58x, now 85-93% of Phase 1 and
  above the server chain). Hybrid and AK do not move, and **Lamport gets 1.6-2.8x
  slower**, with its gate retrying 5.8-9.3 times per acquisition.
- **The gate is the bottleneck.** At saturation every acquisition still passes the gate
  once (`gate_entries_per_acq` = 1.0) to read "held". Explained, with the `skip` run,
  in the next subsection.
  This led to `--ho skip` (read `owner` before the gate, adaptively; docs/handoff.md),
  which takes the gate off every acquisition at saturation; measured below.
- **`prepick` did nothing on CXL either:** it found the next waiter in its snapshot on
  every handoff at L=1, but `all` was 0.96-1.0x of `grant,clear`. It was removed.
- **T=3 (98.5% local handoffs), L=1:** every 2b variant reaches 1.43-1.47M, whatever
  the options; the server chain gets 1.40M and Phase 1 tournament 480k.
- **L=256:** `grant,clear` gives 1.02-1.07x for all four gate algorithms (16x1:
  tournament 1548 -> 1600, Lamport 2443 -> 2592; 32x1: Lamport 4485 -> 4804). Lamport-2b
  beats Phase 1 tournament (2076 / 3351) but not the server chain (3031 / 3352 at 16x1 /
  32x1). At 16x3: Lamport-2b 6494, server chain 6882, Phase 1 tournament 5722.
- **Fairness:** 1.0 at L=1 for every option; 0.93-0.99 at L=256 (server chain 0.80 at
  32x1). p99 at L=1: 2b tournament 10-74 us with `grant,clear` vs 11-115 us with `none`;
  Lamport `grant,clear` 0.4-1.5 ms.

#### With `skip` (`results/cxl_20261114_0836/ho.csv`)

Same phase after `4134c29`, `all` = `grant,clear,skip`; cf, 3 reps, 336 runs, no
errors. k/s, T=1, L=1 (`none` / `grant,clear` / **`grant,clear,skip`**):

| | 4x1 | 16x1 | 32x1 |
|---|---|---|---|
| Phase 1 tournament | 509 | 503 | 506 |
| server chain | 394 | 382 | 367 |
| tournament-2b | 326 / 421 / **444** | 301 / 460 / **473** | 298 / 465 / **503** |
| hybrid-2b | 229 / 240 / **483** | 262 / 269 / **475** | 257 / 256 / **505** |
| ak-2b | 182 / 179 / **466** | 201 / 193 / **471** | 186 / 175 / **480** |
| lamport-2b | 330 / 184 / **505** | 211 / 67 / **471** | 69 / 39 / **486** |

- **`skip` fixes the gate collapse.** Gate entries per acquisition go from 1.0 to 0 at
  saturation, and all four gate algorithms land at 444-505k: 0.87-1.0x Phase 1
  tournament, 1.2-1.4x the server chain. Lamport goes from 39k to 486k at 32 nodes.
  p50 at 32 nodes is 62-65 us for every gate, against 61 us for Phase 1. Fairness
  1.0; no missed announces.
- **2b at T=1 now matches Phase 1** (at 16-32 nodes within 6%, at 4 nodes 0.87-0.99x),
  and the gate algorithm no longer matters at saturation. It still does not beat it:
  the handoff floor (one store seen by one waiter) is the same.
- **Where the gain came from: the gate was a second mutex in series.** Without `skip`,
  every acquisition passes the gate once, and the gate is itself a mutual-exclusion
  lock, so 2b throughput can be no higher than the gate's own contended throughput.
  It isn't on the handoff path (the node in the gate is not the next to be granted),
  but it caps the rate. The numbers match: 2b `grant,clear` runs at about the
  algorithm's own Phase 1 throughput (16x1 / 32x1: hybrid 269 / 256 vs Phase 1 242 /
  240, AK 193 / 175 vs 166 / 151, Lamport 67 / 39 vs 38 / 19, tournament 460 / 465 vs
  516 / 505). It is flat in N, as a single serial resource would be. 2b is slightly above
  Phase 1 because the gate's critical section is one owner load instead of the
  workload's CS and data writeback. `grant` made handoffs faster, so gate arrivals
  came denser. That hurts only Lamport, whose throughput collapses with contention
  (Phase 1: 120k at 4 nodes, 19k at 32); with the slower `none` handoff its gate saw
  less contention (211k at 16 nodes). With `skip`, the only serial resource left is
  the grant chain, whose rate is set by the handoff (~2 us on CXL) and not by the
  gate, so all four reach the same ~470-505k. The tournament gains least, because
  its gate already ran at ~500k. On the dev box (uc split) the gate's ~1.7M exceeded
  the ~1.05M handoff rate, so `skip` changed nothing there.
- **L=256 and T=3 are unchanged** (adaptive: the early read never fires at L=256):
  e.g. 16x1 L=256 Lamport-2b 2578, tournament-2b 1593, server chain 3055, Phase 1
  tournament 2067 (Phase 1 Lamport 3890 in the locks phase); T=3 L=1 all 1.44-1.45M.

## Many locks (Phase 1, `-l L`, T=1)

`results/cxl_20261113_0923/locks.csv` (`scripts/cxl_sweep.sh locks`): each acquisition
picks one of L locks uniformly, so contention per lock falls as L grows. Throughput k/s,
cf / uc:

| alg | 16x1 L=1 | 16x1 L=16 | 16x1 L=256 | 32x1 L=1 | 32x1 L=16 | 32x1 L=256 |
|---|---|---|---|---|---|---|
| tournament | 516 / 441 | 1881 / 930 | 2084 / 939 | 505 / 368 | 2782 / 737 | 3364 / 757 |
| server | 338 / 314 | **2309 / 2103** | 3095 / 2593 | 280 / 252 | **2301 / 1914** | 2453 / 1997 |
| lamport | 38 / 27 | 750 / 492 | **3890 / 2699** | 19 / 13 | 319 / 216 | **7100 / 2458** |
| hybrid | 242 / 205 | 1290 / 787 | 2234 / 1008 | 240 / 195 | 1571 / 543 | 3574 / 835 |
| ak | 166 / 125 | 1179 / 608 | 1653 / 671 | 151 / 119 | 1688 / 483 | 3069 / 636 |
| fastsrv | 255 / 252 | 1333 / 1032 | 2206 / 1162 | 226 / 215 | 1497 / 974 | 2249 / 884 |
| aksrv | 287 / 276 | 1309 / 740 | 1649 / 617 | 250 / 236 | 1627 / 728 | 2223 / 544 |

Fast-path fraction (hybrid, ak, fastsrv, aksrv) is 0-6% at L=1, 17-52% at L=16 and
87-95% at L=256. Lamport's is 73-75% already at L=4 but with starvation-level tails
(p99 1.4-7.9 ms up to L=16 at 32 nodes; fairness 0.82-0.87 at 32 nodes for L<=64). All
runs completed, no errors; spread mostly <5% (max 16%: server uc 32x1 L=64).

- **The winner depends on contention.** L=1: tournament (as Phase 1). L=4-64: the server
  on uc (2.1-2.6M at 16 nodes, ~1.9-2.0M at 32), the tournament or server on cf.
  L=256 (nearly uncontended): Lamport, whose fast path is the shortest (cf 3.9M / 7.1M;
  uc 2.7M / 2.5M). Lamport is unusable at L<=16.
- **uc stops scaling with L or N; cf does not.** At L=256, time per acquisition per
  thread (N / throughput) on uc roughly doubles from 16 to 32 nodes for every gate
  algorithm (tournament 17 -> 42 us, hybrid 16 -> 38, ak 24 -> 50, Lamport 6 -> 13),
  while cf stays nearly flat (tournament 8 -> 10, hybrid 7 -> 9, Lamport 4 -> 4).
  Uncontended, the tournament at 32 nodes is 5 Peterson levels, ~15 us at the
  single-thread costs above, so per-access UC latency rises with concurrent UC traffic:
  there seems to be an aggregate ceiling on UC metadata accesses to the CXL node
  (tournament uc *falls* from 939k to 757k as N doubles). The `dram` phase would show
  whether it is UC or CXL. Data handling is the same in both configs and 64 B per lock.
- **The fast paths pay for their reopen scan on uc.** At L=256 hybrid / ak / fastsrv /
  aksrv take the fast path ~90-95% of the time, yet on uc reach only 0.5-1.2M, below
  Lamport (2.5-2.7M) and the server: the strict `present[]` scan before reopening (hybrid,
  fastsrv) and AK's longer fast path add UC accesses under that ceiling. On cf, hybrid
  and ak at 32x1 L=256 (3.6M / 3.1M) beat the tournament (3.4M) but not Lamport.
- **The server saturates and turns unfair.** Server throughput is flat from L=64 to
  L=256 (cf 3.1M / 2.5M, uc 2.6M / 2.0M at 16 / 32 nodes) and fairness drops to
  0.78-0.82 (16 nodes) and 0.64-0.66 (32 nodes) at L=256, on both configs. Not yet
  explained: the per-server load is uniform (home = hash % N), and at 16 nodes the 16
  servers + 16 workers have their own cores, so CPU placement alone does not explain it.

## Open loop (Poisson, N=16, T=1)

Sojourn p50 / p99 in us. The capacity column is the highest offered load served with
less than 0.1% unserved:

| alg | 25k cf / uc | 200k cf / uc | capacity cf / uc |
|---|---|---|---|
| server | 6.1 / 6.4, p99 16 / 16 | 5.1 / 5.9, p99 20 / 24 | 300k / 300k (400k: 17-22% unserved) |
| tournament | 7.2 / 9.7, p99 12 / 16 | 8.7 / 11.8, p99 26 / 39 | **>=400k / >=400k** |
| hybrid | 6.7 / 7.7 | 37 / 205 | 250k / 200k |
| fastsrv | 6.9 / 7.9 | 12 / 13 | 250k / 250k |
| aksrv | 9.7 / 12.3 | 12 / 13 | 250k / 250k |
| ak | 9.2 / 12.3 | saturated | 150k / 100k |

- **At light load the server has the lowest median, and the tournament has the lowest
  p99.** Uncontended, the hybrid fast path saves 0.5 us on cf and 2 us on uc
  (p50 6.7 / 7.7 vs 7.2 / 9.7).
- The tournament is the only algorithm unsaturated at 400k.

## UC metadata on DRAM (`dram` phase)

`results/cxl_20261113_2050/dram.csv`: `uc_split_clwb` at 8x1 and 16x1, one lock, with
the uc pool and the data on node 0 (`ncl_uc.ko nid=0`; every row has `uc_pool_node=0`,
`mem_node=0`, `UC-`). All 42 runs completed. `errors.log` has one failed preflight
(`/dev/ncl_uc` permission) from an earlier attempt. Compared with the same config on CXL
(Phase 1) and with cf on CXL, k/s:

| alg | uc DRAM 8 / 16 | uc CXL 8 / 16 | DRAM / CXL | cf CXL 8 / 16 |
|---|---|---|---|---|
| tournament | **1132 / 1141** | 468 / 438 | 2.4-2.6x | 503 / 503 |
| server | 826 / 794 | 339 / 331 | 2.4x | 326 / 344 |
| aksrv | 731 / 685 | 290 / 284 | 2.4-2.5x | 290 / 289 |
| fastsrv | 656 / 606 | 270 / 255 | 2.4x | 277 / 256 |
| hybrid | 531 / 552 | 213 / 202 | 2.5-2.7x | 254 / 246 |
| ak | 417 / 340 | 155 / 126 | 2.7x | 190 / 164 |
| lamport | 172 / 91 | 54 / 27 | 3.2-3.4x | 70 / 38 |

Fairness is unchanged in kind: 1.0 for tournament, server and the server variants; AK
0.69 / 0.80 and Lamport 0.59 / 0.75, a little *less* fair than on CXL (0.81-0.92).
p99 drops by the same ~2.5x.

- **CXL costs a uniform ~2.4-2.7x at one lock** (Lamport 3.2-3.4x). The algorithm
  ranking does not change, so the CXL latency multiplies every algorithm's
  critical path about equally.
- **uc on DRAM beats cf on CXL by 2.2-2.4x.** So on this host most of uc's
  disadvantage against cf comes from UC accesses having to go to CXL: each UC
  access pays the full CXL round trip, while cf's clwb keeps lines and overlaps
  writebacks (per-operation table above).

### Many locks with UC metadata on DRAM

`results/cxl_20261113_2101/locks.csv`: the locks phase with `MEMNODE=0
CFGS=uc_split_clwb LOCKS="16 256"` (pool on node 0, checked per row), 84 runs, no errors,
spread <=3%. k/s, then time per acquisition per thread (N / throughput) in us:

| alg | DRAM uc 16x1 L=256 | DRAM uc 32x1 L=256 | CXL uc 16 / 32 | CXL cf 16 / 32 |
|---|---|---|---|---|
| tournament | 4355, 3.7 us | 7084, 4.5 us | 939 / 757 (17 / 42 us) | 2084 / 3364 (8 / 10 us) |
| lamport | 8585, 1.9 | **15946, 2.0** | 2699 / 2458 (6 / 13) | 3890 / 7100 (4 / 4) |
| hybrid | 4798, 3.3 | 8252, 3.9 | 1008 / 835 (16 / 38) | 2234 / 3574 (7 / 9) |
| ak | 3465, 4.6 | 6543, 4.9 | 671 / 636 (24 / 50) | 1653 / 3069 (10 / 10) |
| fastsrv | 4649, 3.4 | 7777, 4.1 | 1162 / 884 (14 / 36) | 2206 / 2249 (7 / 14) |
| aksrv | 3440, 4.7 | 6329, 5.1 | 617 / 544 (26 / 59) | 1649 / 2223 (10 / 14) |
| server | 8099, 2.0 | 12842, 2.5 | 2593 / 1997 (6 / 16) | 3095 / 2453 (5 / 13) |

- **The uc ceiling is CXL-specific.** On DRAM, uc throughput nearly doubles from 16 to 32
  nodes and the per-thread time stays flat (tournament 3.7 -> 4.5 us, Lamport 1.9 -> 2.0).
  On CXL it doubles or triples instead. Since cf on CXL scales too, the limit is not
  CXL bandwidth in general but **uncached accesses to the CXL device under concurrency**:
  at 32 nodes, L=256, DRAM is 6-12x faster for uc versus 2.4-2.7x at one lock. A
  candidate (confirmed below, "Device concurrency") is that 8-byte UC stores reach the device as partial writes (`MemWrPtl`) that
  it serves slowly or serially; untested (it would need device-side counters or a
  memlat run with concurrent UC streams).
- **With the ceiling gone, uc beats cf on CXL everywhere** (tournament 7.1M vs 3.4M,
  Lamport 15.9M vs 7.1M at 32x1 L=256), and the many-locks ranking is the same as on CXL
  cf: Lamport, then the server, at L=256; the server at L=16 (5.8M / 6.5M).
- At L=16 Lamport is still the worst at 32 nodes (827k, p99 tails), as on CXL.
- **Server unfairness persists but is smaller:** 0.94 at 16x1 and 0.80 at 32x1, L=256
  (CXL 0.78 / 0.64). It grows with load on the servers, so it is a server-side effect, not
  a CXL one.

## Device concurrency (`conc` phase, `ncl_memconc`)

`results/cxl_20261117_0804/conc.csv`: 3 reps, T = 1-60 threads on socket 0 (one per
core), no errors. Configs: `uc` (metadata ops on the kmod pool, node 2 = CXL), `cf_cxl`
(everything on node 2), `cf_dram` (node 0). The `uc` config's data ops (`wb64`, `nt*`,
`*batch`) ran on DRAM (the sweep did not bind its data region; fixed since) and match
`cf_dram`. Aggregate Mops/s; `line GB/s` = Mops x 64 B:

| op | T=1 | T=8 | T=16 | T=32 | T=60 | at T=60 |
|---|---|---|---|---|---|---|
| uc `load` (CXL) | 2.6 | 19.4 | 38.1 | 74.8 | **137.6** | 436 ns/op, flat |
| uc `store` (CXL) | 1.9 | 9.2 | 9.0 | 9.0 | **9.0** | 6.7 us/op |
| uc `storef` (CXL) | 1.8 | 9.2 | 9.0 | 9.0 | **9.0** | |
| uc `dekker` (CXL) | 1.0 | 4.7 | 6.4 | 7.3 | 6.0 | |
| `nt8` (CXL) | 2.9 | 8.5 | 8.4 | 8.4 | **8.4** | 7.2 us/op |
| `nt64` (CXL) | 2.9 | 25.0 | 50.5 | 100.1 | **179.8** | 11.5 GB/s |
| `wb64`, cf `store` (CXL, full line + clwb) | 2.4 | 21.1 | 42.7 | 84.6 | **153-174** | ~10-11 GB/s |
| `rdbatch` (CXL) | 40 | 307 | **374** | 275 | 263 | peak 24 GB/s |
| `wbbatch` (CXL) | 69 | **411** | 252 | 176 | 200 | peak 26 GB/s |
| `nt8` (DRAM) | 4.7 | 38.1 | 76.6 | 154.0 | 287.3 | scales |
| `rdbatch` / `wbbatch` (DRAM) | 86 / 90 | 670 / 715 | 1325 / 1444 | 2490 / 2407 | 4099 / 3060 | 262 / 196 GB/s |
| `shload` uc / cf CXL / cf DRAM | 2.3 / 2.0 / 4.6 | 2.6 / 2.8 / 6.7 | | | 2.6 / 2.8 / 6.9 | one line, serialized |

- **The uc ceiling is a cap on partial writes, not device bandwidth.** Every 8-byte
  write to the CXL node, UC store or 8-byte movnti from write-back memory alike, stops at
  **8.4-9.0M/s in total from T=8 on**, about 0.55 GB/s even counting a full line each:
  1/45 of the 24-26 GB/s the device sustains for full-line traffic. Full-line writes
  through the same path (`nt64`, `wb64`, cf stores) scale linearly to 150-180M/s at
  T=60, and so do UC loads (138M/s, latency flat at 436 ns). On DRAM, `nt8` scales like
  `nt64`. So the device (or the host's CXL path) serves partial writes (`MemWrPtl`) at a
  fixed aggregate rate. The memory type does not matter: `nt8` and the UC store hit
  the same cap.
- **It accounts for the lock measurements.** uc locks write a few metadata words per
  acquisition (tournament: flag and turn per level plus the release; Lamport: x, y,
  b[], release), and the uc rates at the "Many locks" plateau (tournament 757k, Lamport
  2.5M at 32x1 L=256) times those counts land at the ~9M/s cap. cf writes whole lines
  (store + clwb) and is not capped, which is why cf beat uc in every phase.
- **Device bandwidth itself:** 24 GB/s read (T=16) and 26 GB/s write (T=8), against
  262 / 196 GB/s for local DRAM; both fall by a third or more with more threads, with
  large rep spread (oversubscribed device queues).
- **Same-line loads are served one at a time** on every backend (2.6-2.8M/s on CXL,
  6.9M/s on DRAM), which is why waiters poll their own line (`--wait own`).

## Open loop with 2b (`open2b` phase, N=16, T=1, cf)

`results/cxl_20261117_0804/open2b.csv`: 3 reps, no errors. Lock latency p50 / p99 in
us (from the scheduled arrival, no coordinated omission); 2b = `--ho all`
(`grant,clear,skip`):

| L=1, offered | 25k | 100k | 200k | 300k | 400k | 450k |
|---|---|---|---|---|---|---|
| Phase 1 tournament | **5.4 / 10** | **5.4 / 14** | 6.1 / 25 | 8.2 / 41 | **12.8 / 98** | **25 / 254** |
| Phase 1 Lamport | 2.2 / 9 | saturated (37k) | | | | |
| server chain | 5.4 / 15 | **3.7 / 15** | **4.4 / 16** | **6.7 / 31** | 2% unserved | 18% unserved |
| 2b tournament `-X adaptive` | 7.9 / 29 | 8.7 / 51 | 12.3 / 61 | 18.4 / 98 | 74 / 459 | 279 / 1638 |
| 2b tournament `-X scan` | 7.9 / 15 | 8.7 / 25 | 9.2 / 39 | 15.4 / 94 | 78 / 459 | 426 / 2621 |
| 2b tournament `--ho none` | 8.7 / 31 | 9.2 / 57 | 24 / 127 | 393 / 2490 | 30% unserved | |
| 2b Lamport `-X adaptive` | 4.4 / 18 | 4.9 / 82 | 16.4 / 197 | 25 / 221 | 78 / 475 | 328 / 2032 |
| 2b Lamport `-X scan` | 4.1 / 12 | 4.6 / 41 | 7.9 / 82 | 16.4 / 111 | 74 / 442 | 279 / 1770 |
| 2b hybrid `-X scan` | 7.2 / 25 | 7.9 / 45 | 12.3 / 61 | 18.4 / 102 | 82 / 492 | 246 / 1573 |

| L=256, offered | 250k | 1M | 1.5M | 2M | 2.5M | 3M |
|---|---|---|---|---|---|---|
| Phase 1 Lamport | **2.3 / 6** | **2.3 / 9** | **2.4 / 12** | **2.7 / 16** | **4.4 / 25** | **6.1 / 39** |
| Phase 1 tournament | 5.1 / 13 | 5.6 / 29 | 11 / 59 | 94 / 721 | 21% unserved | |
| server chain | 6.4 / 22 | 5.1 / 27 | 5.9 / 31 | 7.4 / 41 | 12 / 74 | 127 / 88k |
| 2b Lamport `-X adaptive` | 4.4 / 10 | 4.6 / 21 | 6.4 / 32 | 11 / 64 | 74 / 590 | 16% unserved |
| 2b tournament / hybrid | 8 / 21 | 12 / 60 | 60-130 / 0.4-11k | ~24% unserved (cap ~1.6M) | | |

Closed loop, L=256 (`-X adaptive` -> `scan`, k/s): tournament 1582 -> 1532 (16x1), 2550 ->
2410 (32x1); Lamport 2583 -> 2311, 4769 -> 3894. Fairness 0.89-0.99 either way.

- **2b costs latency whenever the lock is not saturated.** At L=1 its median is
  2.5-3.3 us above Phase 1 tournament (7.9-8.7 vs 5.4 us at 25-100k, +50%), its p99 2-4x
  higher, and near saturation (400-450k) its queueing is far worse (p50 74-426 vs 13-25
  us), because its capacity (~470k closed loop) is slightly below Phase 1's (~500k).
  There is no load at which 2b tournament beats Phase 1 tournament on CXL. (At 4-16
  nodes Phase 1 tournament is also fair, 0.999.)
- **The adaptive pick misses 6-14% of announces at L=1** below saturation (a holder that
  got the lock uncontended probes one slot); a missed waiter waits for its next owner
  re-read. `-X scan` removes the misses and halves p99 (2b tournament 29 -> 15 us at
  25k, 51 -> 25 at 100k) at the same median. But on CXL the scan costs closed-loop
  throughput when locks are mostly uncontended: 3-6% for the tournament and 11-18% for
  Lamport at L=256 (16 / 32 slots). Neither policy is right everywhere; the default stays
  `adaptive`.
- **The server chain has the best median and tail from 50k to 300k at L=1** (3.7-6.7 /
  15-31 us) but saturates below 400k. At L=256 it is second to Phase 1 Lamport and serves
  ~3M.
- **Phase 1 Lamport is unusable at one lock** (saturates at 37k) and **best at 256
  locks** at every load (p50 2.3-6.1 us up to 3M/s): the open-loop picture matches the
  closed-loop many-locks results.
- `--ho none` (the old 2b default) saturates at ~300k: the `--ho` default is confirmed in
  open loop too.

## Multi-threaded nodes (`mt` phase, T>1, cf)

`results/cxl_20261117_2215/mt.csv`: 3 reps, 564 runs, no errors, rep spread <=7.6%
(median 0.8%). 16x3 and `-K 64` unless noted; 2b = `--ho all`. Nodes run several threads
in the deployment, so this is the main result set; the T=1 sections above are worst
cases.

**Local-handoff cap** (L=1; k/s, lock p99 in us):

| `-K` | 8 | 16 | 64 | 256 |
|---|---|---|---|---|
| tournament-2a | 1177, 123 | 1317, 205 | 1454, 688 | 1496, 2621 |
| tournament-2b / Lamport-2b | 1157, 123 | 1286-1288, 205 | 1444-1450, 688 | 1495-1504, 2621 |
| server chain | 1064, 139 | 1212, 229 | 1390, 721 | 1453, 2753 |
| Lamport-2a (fairness 0.81-0.83) | 274, 1901 | 442, 1770 | 924, 1704 | 1316, 410 |
| local handoff fraction | 0.889 | 0.941 | 0.985 | 0.996 |

- **The cap sets a protocol-independent trade-off:** K=8 -> 256 gives +27-29% throughput
  for 21x the p99 (123 us -> 2.6 ms). Every protocol except Lamport-2a sits on the same
  curve, with fairness 1.0: once ~90% of handoffs are local, the global algorithm hardly
  matters.
- **Lamport-2a fails on a hot lock** at every cap (274-1316k, fairness 0.81-0.83, p99
  up to 1.9 ms).

**Number of locks** (k/s; fairness in parentheses where below 0.93):

| | L=1 | 4 | 16 | 64 | 256 |
|---|---|---|---|---|---|
| tournament-2a | **1444** | **2374** | **4304** | 5517 | 5797 |
| tournament Phase 1 | 481 | 1621 | 3841 | 5314 | 5808 |
| tournament-2b | 1443 | 2046 | 2813 | 3358 | 4081 |
| Lamport-2a | 922 (0.87) | **489** | 1534 | 5197 | **9645** |
| Lamport Phase 1 | 36 (0.85) | 143 (0.83) | 587 (0.82) | 2386 (0.82) | **9591** |
| Lamport-2b | 1455 | 2003 | 2257 | 4577 | 6418 |
| server chain | 1392 | 2017 | 4145 (0.88) | 5777 (0.89) | 6913 (0.91) |
| server Phase 1 | 305 | 1127 | 2651 | **5830** (0.90) | 6832 (0.90) |

- **Hot to warm locks (L <= 16): tournament-2a** is first or tied, with the lowest p99 from
  L=4 on (13.8-47 us).
- **Cold locks (L=256): Lamport** (2a = Phase 1, nobody local to pass to): 9.6M, **1.66x**
  tournament-2a, fairness 0.95. The crossover is between L=64 (tournament-2a, server and
  Lamport-2a within 12%) and L=256.
- **Lamport is unusable while a lock is hot**, even with 2a: 489k at L=4 (tournament-2a
  2374k, 4.9x), 922k at L=1.
- **Gate-based 2b never beats 2a**: tournament-2b loses 14-35% from L=4 on. Lamport-2b
  fixes Lamport's hot-lock collapse (1455k at L=1, fair) but trails the best choice at
  every L (tournament-2a when hot, Lamport-2a when cold: 6418 vs 9645 at L=256).
- The server leads only at L=64 (5.8M, tied with tournament-2a within 6%) and gets
  unfair (0.88-0.91) from L=16 on.

**Threads per node** (K=64): at L=1 every cohort variant gives 1.40-1.58M at 4x3, 16x2,
16x3, 16x4 and 32x2 (Phase 1 tournament 415-486k). At L=256, tournament-2a = Phase 1
(4.0-7.3M) and Lamport-2b (4.7-7.9M) or the server chain (5.2-8.0M) lead; Lamport-2a was
not in this part.

**Open loop** (lock p50 / p99 in us):

| L=1, offered | 100k | 250k | 500k | 1M | 1.25M |
|---|---|---|---|---|---|
| tournament-2a | 5.6 / **13.8** | 6.9 / 24.6 | **13.3 / 55** | **47 / 172** | **94 / 311** |
| tournament Phase 1 | 5.6 / 15.4 | 7.4 / 34.8 | 5% unserved | saturated (~480k) | |
| server chain | **4.1** / 20.5 | **5.6 / 18.4** | 22.5 / 74 | 78 / 246 | 156 / 475 |
| tournament-2b | 9.2 / 53 | 12.3 / 57 | 24.6 / 90 | 57 / 197 | 111 / 360 |
| Lamport-2b | 5.4 / 74 | 15.9 / 180 | 25.6 / 94 | 55 / 197 | 115 / 360 |
| Lamport Phase 1 | saturated (36k) | | | | |

| L=256, offered | 500k | 1M | 2M | 3M | 4M | 5M | 6M |
|---|---|---|---|---|---|---|---|
| Lamport Phase 1 | **2.4 / 5.9** | **2.4 / 6.9** | **2.4 / 9.2** | **2.6 / 11.8** | **2.7 / 14.8** | **2.8 / 20.5** | **4.4 / 27.6** |
| server chain | 5.4 / 21.5 | 4.4 / 20.5 | 4.1 / 19.5 | 4.6 / 20.5 | 5.1 / 24.6 | 7.2 / 36.9 | 14.9 / 90 |
| tournament-2a (= Phase 1) | 5.6 / 12.8 | 5.6 / 15.4 | 5.9 / 22.5 | 6.4 / 34.8 | 11.3 / 55 | 22.5 / 148 | 4.5% unserved |
| Lamport-2b | 4.6 / 10.8 | 4.6 / 13.3 | 4.9 / 19.5 | 5.1 / 27.6 | 7.2 / 41 | 11.3 / 70 | 37 / 238 |
| tournament-2b | 8.7 / 20.5 | 8.7 / 28.7 | 9.2 / 47 | 17.4 / 98 | saturated at ~4.06M | | |

- **Hot lock: tournament-2a** has the best tail at every load and the best median from
  500k on; the server chain has the best median at light load (4.1-5.6 us up to 250k).
- **Cold locks: Lamport** has 2.2-2.6x lower median and 2-3x lower p99 than the
  tournament up to 5M/s, and serves 6M without loss.

**Summary for T>1:** tournament-2a for hot and warm locks, Lamport (2a or Phase 1) for cold
locks, the local-handoff cap as the latency/throughput knob. The wrong choice costs
1.66x on cold locks (tournament) and up to 4.9x plus unfairness on hot ones (Lamport).
That gap is what a per-lock reactive Lamport/tournament lock would recover on mixed
workloads (Zipfian KV). Gate-based 2b is dominated in every regime measured with T>1.

## KV store (`kv` phase, 16x3, cf, 2a, precise data)

`results/cxl_20261118_2256/kv.csv`: 3 reps, 222 runs, no errors, KV checks clean in every
run, rep spread median 1.3% (max 8.3%). 100k keys x 100 B. Algorithm map `top:H`: the H
stripes with the highest expected load on the tournament, the rest Lamport (`docs/kv.md`).
k ops/s, lock p99 in us, fairness.

**Per-lock map, Zipf 0.99:**

| | A, L=64 | A, L=1024 | B, L=64 | B, L=1024 |
|---|---|---|---|---|
| all Lamport (H=0) | 1349, 852 us, 0.84 | 1485, 819, 0.87 | 1331, 852, 0.84 | 1505, 819, 0.86 |
| H=1 | 2180, 590 | 2601, 492 | 2172, 590 | 2759, 475 |
| H=4 | 3532, 262 | 5624, 55 | 3536, 279 | 5518, 82 |
| **H=16** | **5316**, 41, 0.95 | **6894**, 39, 0.94 | **5605**, 37, 0.96 | **7492**, 32, 0.97 |
| H=64 | (= all) | 6566, 37 | (= all) | 7030, 30 |
| all tournament (H=L) | 4903, 30, 0.94 | 5249, 27, 0.94 | 5067, 27, 0.95 | 5498, 23, 0.95 |
| server chain | 4957, 41 | 5481, 43 | 5242, 35 | 5973, 37 |

**Key skew x node affinity** (A, L=1024):

| | all Lamport | H=16 | all tournament | server chain |
|---|---|---|---|---|
| uniform | **11158** | 10901 | 5804 | 6925 |
| uniform, affinity 0.9 | **11674** | 11324 | 5870 | 6938 |
| Zipf 0.9 | 2428 (p99 557 us) | **8570** | 5587 | 6467 |
| Zipf 0.9, affinity 0.9 | **11588** | 10820 | 5912 | 7023 |
| Zipf 0.99 | 1494 (p99 786 us) | **6964** | 5240 | 5521 |
| Zipf 0.99, affinity 0.9 | **11282** | 10595 | 5994 | 7130 |

**Data maintenance** (all tournament, A, Zipf 0.99): precise 4944 / 5283 vs `--full` 136
(p99 2.4 ms) / 1980 at L=64 / 1024: **36x** / 2.7x.

**Open loop** (A, L=1024, Zipf 0.99; lock p50 / p99 in us):

| offered | 1M | 2M | 4M | 6M | 8M |
|---|---|---|---|---|---|
| H=16 | **2.7 / 12.3** | **2.8 / 18.4** | 5.9 / 74 | 17% unserved | 43% |
| server chain | 4.6 / 20.5 | 4.6 / 20.5 | **7.4 / 47** | **10%** (5.5M served) | 39% |
| all tournament | 5.9 / 17.4 | 6.1 / 26.6 | 18.4 / 156 | 27% | 51% |
| all Lamport | saturated at ~0.53M | | | | |

- **A per-lock choice pays a lot on skewed, shared data.** With Zipf keys and no
  affinity, H=16 beats all-tournament by 8-11% at L=64 and **31-36% at L=1024**, and
  all-Lamport by 4-5x. The hot stripes need the tournament (all-Lamport: p99 0.8 ms,
  fairness 0.84); the cold tail is faster on Lamport.
- **Too few tournament locks is worse than none of the per-lock benefit**: H=1-4 at L=64
  leaves hot stripes on Lamport (2.2-3.5M).
- **Without shared hot locks, Lamport wins** (uniform keys, or affinity 0.9 so hot locks
  are owned by one node and stay there through cohort passing): all-Lamport 11.2-11.7M,
  ~2x all-tournament. H=16 stays within 2-7% of it, so a map that only moves truly
  shared hot locks to the tournament is near-best in every row.
- The server chain is between all-tournament and H=16 in closed loop, but has the highest
  open-loop capacity (5.5M served at 6M offered) and the best tail at 4M.
- The oracle map uses the known key distribution; a reactive lock would have to find the
  hot, shared set online. Its upper bound here is the H=16 row.

## Reactive lock in the KV store (`kvreact` phase, 16x3, cf, 2a)

`results/cxl_20261119_0332/kvreact.csv`: 3 reps, 156 runs, no errors, KV checks clean,
rep spread median 1.1% (max 8.3%). k ops/s (fairness where below 0.85); "tour" = share of
global acquisitions on the tournament.

| keys, L | all Lamport | top-16 (oracle) | all tournament | server chain | reactive 2:64 | reactive 4:512 |
|---|---|---|---|---|---|---|
| Zipf 0.99, 64 | 1292 (0.82) | **5342** | 4880 | 4888 | 4609 (tour 1.00) | 4486 (1.00) |
| Zipf 0.99, 1024 | 1476 (0.83) | **6917** | 5232 | 5584 | 5882 (0.38) | 5940 (0.34) |
| uniform, 64 | 5212 | 5248 | 5394 | **5699** | 5014 (1.00) | 5089 (1.00) |
| uniform, 1024 | **11144** | 10899 | 5774 | 6839 | 8514 (0.14, 55k switches) | 9150 (0.04) |
| Zipf + affinity 0.9, 64 | **9094 (0.48)** | 9012 (0.78) | 6758 | 7864 | 6783 (0.77, 80k sw.) | 6376 (1.00) |
| Zipf + affinity 0.9, 1024 | **11325** | 10552 | 5958 | 7120 | 9435 (0.05) | 9529 (0.05) |

Open loop (Zipf 0.99, L=1024; lock p50 / p99 us): reactive 4:512 3.1 / 12.3 at 1M, 3.2 /
18.4 at 2M, 6.7 / 53 at 4M, 1.1% unserved at 6M; top-16 2.6 / 11.8, 2.8 / 16.4, 5.6 / 37,
and serves 6M (p99 156 us); server chain 4.6 / 21.5, 4.6 / 21.5, 8.2 / 53, 12% unserved at 6M.

- **Reactive is the most robust online choice but leaves 14-30% to the oracle.** Its worst
  case against the best fixed choice is -18% (uniform, 1024) to -30% (affinity, 64), against
  -48% for all-tournament (uniform, 1024) and -79% for all-Lamport (Zipf, 1024). On Zipf
  keys at L=1024 it beats all-tournament by 12-14% and all-Lamport by 4x, but trails the
  oracle by 14%.
- **The extra `mode` load is the main cost on cold locks:** at uniform L=1024 with 4:512
  only 4% of global acquisitions use the tournament, yet reactive is 18% below all-Lamport.
  That is one more CXL round trip on a ~2-round-trip Lamport acquisition.
- **The "any cross-node contention" trigger over-promotes:** at L=64 every lock ends on the
  tournament (tour 1.00), while the oracle keeps the 48 coldest on Lamport (+16%). Warm locks
  meet occasional contention but are still faster on Lamport. 2:64 also thrashes (55-80k
  switches per run); 4:512 mostly stops it without closing the gap.

### Reactive lock, second version (`kvreact`, 2026-11-19 04:59)

`results/cxl_20261119_0459/kvreact.csv`: same setup, after `9ddd81f` (INVALID marker in
Lamport's `y`, so no `mode` read on a Lamport fast-path acquisition; rate trigger). 3 reps,
156 runs, no errors, KV checks clean, rep spread median 1.0% (max 5.0%). k ops/s; in
brackets the change against the best fixed lock choice in the same run (all Lamport, top-16
map, all tournament); the server chain is listed separately.

| keys, L | best fixed lock | server chain | first version (best of 2:64, 4:512) | **12:4** | 8:4 |
|---|---|---|---|---|---|
| Zipf 0.99, 64 | 5291 (top-16) | 4880 | 4609 (-13%) | **4884 (-8%)** | 4661 (-12%) |
| Zipf 0.99, 1024 | 6890 (top-16) | 5478 | 5940 (-14%) | **6456 (-6%)** | 6347 (-8%) |
| uniform, 64 | 5373 (all tournament) | **5660** | 5089 (-5%) | 5045 (-6%) | 5119 (-5%) |
| uniform, 1024 | 11068 (all Lamport) | 6848 | 9150 (-18%) | **10398 (-6%)** | 10283 (-7%) |
| Zipf + affinity, 64 | 9190 (all Lamport, fairness 0.52) | 7820 | 6783 (-25%) | **9367 (+2%, fairness 0.81)** | 8746 (-5%) |
| Zipf + affinity, 1024 | 11279 (all Lamport) | 7029 | 9529 (-16%) | **10758 (-5%)** | 10639 (-6%) |

Open loop (Zipf 0.99, L=1024; lock p50 / p99 us): 12:4 2.6 / 11.8 at 1M, 2.7 / 18.4 at 2M,
5.1 / 49 at 4M, and it serves 6M (p50 51, p99 410); top-16 2.6 / 11.8, 2.8 / 16.4, 5.6 / 37,
19 / 156 at 6M; server chain 12% unserved at 6M. The first version dropped 1% at 6M.

- **The gap to the best fixed choice fell from 5-25% to 2-8%** (12:4); in the affinity case
  at L=64 it now beats every fixed choice, with fairness 0.81 against all-Lamport's 0.52.
  Against the best uniform choice it gains 24% (Zipf L=1024 vs all-tournament) and 4.3x
  (vs all-Lamport), while losing at most 6-8% where one uniform choice is right.
- **Uniform keys no longer promote at L=1024** (tournament share 0.000 vs 0.04-0.14), so the
  INVALID marker shows its effect directly: 10398 vs all-Lamport's 11068 (-6%), against -18%
  for the first version.
- **12:4 beats 8:4 in five of six cases**; 8:4 still thrashes where contention hovers near
  the threshold (141k switches at L=64 with affinity, against 35k for 12:4).
- **Remaining gaps:** at L=64 with uniform keys all locks are warm and the lock promotes
  nearly all of them (0.95), like all-tournament minus 6%; the server chain is best there.
  At Zipf L=64 it is 8% below the top-16 map at a similar tournament share (0.55 vs 0.44).

### Reactive lock: demotion dwell (`kvreact`, 2026-11-19 05:47)

`results/cxl_20261119_0547/kvreact.csv`: after `7e545d0` (`--react U:D:W`, history reset on a
mode change); 3 reps, 216 runs, no errors, spread median 1.1% (max 5.5%). Eager promotion
with a long dwell (6:4:256, 4:4:256, 4:2:1024) against 12:4:64. (A run at 05:23,
`results/cxl_20261119_0523`, used the previous build by mistake and repeated the 04:59 run
within ~10%.)

| | 16-hottest map | 12:4:64 | 6:4:256 | 4:4:256 | 4:2:1024 |
|---|---|---|---|---|---|
| open 6M: p50 / p99 (us) | 20 / 172 | 53 / 442 | 115 / 1901 | 2.9% unserved | 6.3% unserved |
| open 6M: tournament share | 0.27 | 0.19 | 0.31 | 0.45 | 0.52 |
| closed Zipf L=1024 (k/s) | 6874 | **6434** | 6176 | 5863 | 5699 |
| closed uniform L=1024 | 10917 | **10337** | 10132 | 7755 | 6611 (share 0.62) |
| closed Zipf L=64 | 5270 | **4881** | 4482 | 4427 | 4546 |
| closed affinity L=64 | 9008 | **9395** | 8255 | 7567 | 6967 |

- **Promoting more locks made it worse everywhere.** 6:4:256 matches the map's tournament
  share (0.31 vs 0.27) yet is slower, so the gap is not the number of promoted locks. With
  three threads on 16 nodes many warm locks meet another node now and then; the binary
  contended/uncontended signal cannot tell them from hot ones, and they are slower on the
  tournament.
- 12:4:64 remains the best setting; whether the rest of the gap at 6M is the policy (which
  locks) or the mechanism (e.g. the `mode` read on every tournament acquisition) is the
  question of the isolation experiment (`kviso`).

### Reactive lock: mechanism vs policy (`kviso`, 2026-11-19 06:13)

`results/cxl_20261119_0613/kviso.csv`: after `e80ca43`; 3 reps, 72 runs, no errors, spread
median 0.2% (max 3.6%). "Pinned" = the reactive lock started in the fixed map's assignment
with switching off (`--react off`), so it differs from the fixed map only by the reactive
mechanism. k ops/s; lock p50 ns.

| | fixed | reactive pinned | diff | reactive 12:4:64 |
|---|---|---|---|---|
| Zipf 0.99, L=1024, 16-hottest map | 6943 | 6295 | **-9.3%** | 6412 |
| Zipf 0.99, L=64, 16-hottest map | 5464 | 4923 | **-9.9%** | 4877 |
| Zipf 0.99, L=1024, all tournament | 5204 | 4827 | -7.2% | |
| uniform, L=1024, all tournament | 5810 | 5411 (p50 6.4 vs 5.9 us) | -6.9% | |
| uniform, L=1024, all Lamport | 11085 | 10388 (p50 2.69 vs 2.56 us) | **-6.3%** | |

Open loop, Zipf 0.99, L=1024 (lock p50 / p99 us): at 6M fixed map 20 / 172, reactive pinned
**70 / 590**, reactive 12:4:64 45 / 377; at 4M 5.6 / 37, 6.1 / 49, 5.1 / 49; at 1-2M all
within ~10%.

- **The gap is the mechanism, not the policy.** With exactly the map's assignment and no
  switching, the reactive lock is 9-10% below the fixed map in closed loop and worse than
  reactive 12:4:64 at 6M; the online policy is as good as the oracle within the mechanism.
- **Both paths cost ~6-7%.** The tournament path: the `mode` read after each acquisition.
  The Lamport path is unexpected: its fast path has no extra metadata access (dev box:
  -1.5%), yet on CXL it is 6.3% slower (+130 ns p50, about a quarter of a round trip).
  Candidates: the layout (the reactive block is [mode][x][y][tree], 48 lines; the fixed
  per-lock layout puts x, y in lines 0-1 of a 45-line block) and slow-path `mode` reads.
- Near saturation the ~9% capacity loss becomes 3.5x the p50 at 6M.

### Reactive lock after folding the tournament's `mode` read (`kviso`, 2026-11-19 20:28)

`results/cxl_20261119_2028/kviso.csv`: after `c181d9b` (`mode` read in the root's entry
check, one batched round trip with the root's flag and turn); 3 reps, 72 runs, no errors,
spread median 0.0% (max 3.5%). k ops/s; in brackets the change against the fixed lock, and
the 06:13 run (separate `mode` read) for comparison.

| | fixed | reactive pinned | 06:13 pinned | reactive 12:4:64 | 06:13 12:4:64 |
|---|---|---|---|---|---|
| Zipf, L=1024, 16-hottest map | 6876 | 6842 (-0.5%) | -9.3% | **6928 (+0.8%)** | 6412 |
| Zipf, L=64, 16-hottest map | 5380 | 5275 (-2.0%) | -9.9% | **5343 (-0.7%)** | 4877 |
| Zipf, L=1024, all tournament | 5216 | 5138 (-1.5%) | -7.2% | | |
| uniform, L=1024, all tournament | 5807 | 5754 (-0.9%) | -6.9% | | |
| uniform, L=1024, all Lamport | 11055 | 10321 (**-6.6%**) | -6.3% | | |

Open loop, Zipf 0.99, L=1024 (lock p50 / p99 / p99.9 us):

| offered | fixed 16-hottest map | reactive 12:4:64 | 06:13 reactive 12:4:64 |
|---|---|---|---|
| 1M | 2.6 / 11.8 / 17.4 | 2.6 / 11.8 / 41.0 | 2.6 / 11.8 / 28.7 |
| 2M | 2.8 / 16.4 / 24.6 | 2.7 / 17.4 / 47.1 | 2.6 / 18.4 / 43.0 |
| 4M | 5.6 / 38.9 / 59.4 | **4.4 / 36.9** / 69.6 | 5.1 / 49.2 / 81.9 |
| 6M | 18.4 / 156 / 246 | **19.5 / 172** / 279 | 45.1 / 377 / 623 |

- **The open-loop gap is closed:** at 6M the reactive lock is within 6% of the oracle map
  at p50 and 10% at p99 (it was 2.4x / 2.2x), and at 4M it is ahead at p50 and p99.
- **The tournament path now costs 1-2%** against the fixed tournament (was 7%), and with
  Zipf keys the reactive lock matches the oracle map in closed loop (+0.8% at L=1024,
  -0.7% at L=64).
- **The Lamport path still costs 6.6% on CXL** (uniform keys, all Lamport; dev box 1.5%).
  Its fast path has no extra metadata access, so the cause is still open (layout and
  slow-path `mode` reads are the candidates).
- **p99.9 at light load is 2x the map's** (41-47 vs 17-25 us at 1-2M): at low load few
  locks show enough contention to be promoted (5-10% of global acquisitions on the
  tournament vs 29%), so occasional bursts on a hot lock meet Lamport's slow path.

## KV store: coherent baselines (`kvbase`, 16x3, all on the CXL node)

`results/cxl_20261119_2143/kvbase.csv`: after `cf34f59`; 3 reps, 144 runs, no errors, KV
checks clean, spread median 0.5% (max 3.2%). "Coherent" = this host's own cache coherence
on the CXL memory (no writeback or invalidate; `pthread` = futex, coherent atomics): an
upper bound, what a coherent device used by one host would give, not several hosts sharing
a non-coherent one. k ops/s; lock p50.

| | uniform L=1024 | Zipf 0.99 L=1024 | Zipf 0.99 L=64 |
|---|---|---|---|
| coherent pthread, no submutex | **97244** (p50 0.29 us) | 16140 | 14111 |
| coherent pthread + submutex | 94148 | **16557** | **14409** |
| coherent reactive 2a | 66597 (0.54 us) | 15748 | 13434 |
| coherent tournament 2a | 44669 (0.86 us) | **16609** | 13856 |
| non-coherent reactive 12:4:64 (cf) | 10380 (2.69 us) | 6888 | 5237 |
| non-coherent 16-hottest map (cf) | 10862 | 6852 | 5413 |

Open loop, Zipf 0.99, L=1024 (lock p50 / p99 us): coherent pthread 0.35 / 0.9 at 2M,
0.35 / 1.3 at 6M, 0.37 / 22 at 15M, saturates at ~16M; non-coherent reactive 2.7 / 18 at
2M, 18 / 164 at 6M, saturates at ~6.9M (37% unserved at 10M).

- **The non-coherent locks reach 1/9 of coherent locking on uncontended locks and 0.37-0.42
  of it on contended ones** (uniform: 10.4M vs 97M; Zipf: 6.9M vs 16.6M at L=1024, 5.2-5.4M
  vs 14.4M at L=64). Under contention all locks are bound by the hot keys' serialization,
  so the gap narrows.
- **Most of the gap is non-coherence, not the algorithm.** The same reactive lock on
  coherent memory gives 66.6M (uniform) and 15.7M (Zipf): non-coherence costs 6.4x and
  2.3x. The rest is algorithm: the futex mutex beats the reactive lock by 1.46x uncontended
  (one atomic vs Lamport's store-fence-load round trips) and only 5% under Zipf.
  Non-coherence costs twice over: every metadata access goes to the device, and each
  arriving acquisition invalidates its record and fetches it from CXL, where coherent
  caches keep hot records.
- **Latency:** at 2-6M the coherent mutex's median is 8-50x lower (0.35 vs 2.7-18 us), and
  its capacity 2.4x higher (~16M vs ~6.9M).
- The non-coherent reactive lock again matches the oracle map (6888 vs 6852 at Zipf
  L=1024).

## Metadata layout of the reactive lock (`klayout`, 2026-11-20 02:53)

`results/cxl_20261120_0253/klayout.csv`: after `34eb4ed`; 3 reps, 33 runs, no errors.
16x3, cf, 2a, L=1024. k ops/s (median); block = metadata lines per lock (stride = 64 B x
block).

| uniform keys | block (stride) | x, y | k ops/s |
|---|---|---|---|
| fixed per-lock layout | 45 (2880 B) | every other block mid-pair | 11097 |
| fixed, padded by 1 | 46 (2944 B) | one 128 B pair | 11072 |
| plain Lamport | 2 (128 B) | one pair | 11021 |
| **fixed, padded by 3** | **48 (3072 B)** | one pair | **10618 (-4.3%)** |
| reactive pinned to Lamport, [mode][x][y] | 48 (3072 B) | split | 10362 (-6.6%) |
| reactive pinned to Lamport, [x][y][mode] | 48 (3072 B) | one pair | 10567 (-4.8%) |

| Zipf 0.99 | k ops/s | open loop 6M p50 / p99 (us) |
|---|---|---|
| fixed 16-hottest map (45-line blocks) | 6913 | 20.5 / 164 |
| reactive 12:4:64, [mode][x][y] | 6888 | |
| reactive 12:4:64, [x][y][mode] | **6944** | **17.4 / 164** |

- **On CXL it is the stride, not the pair alignment** (the opposite of the dev box): 45-,
  46- and 2-line blocks are within 0.7%, while 48-line blocks (3072 B, a multiple of 1 KB)
  cost 4.3% even with x and y in one pair. The reactive block is 48 lines, so most of its
  Lamport-path cost is this stride; the [x][y][mode] order recovers another 2 points.
  Likely the device's interleaving: with a 3 KB stride every lock's hot lines fall on the
  same offsets modulo 1 KB.
- Slow-path `mode` reads stay negligible (1.6% of global acquisitions).
- With Zipf keys the reordered reactive lock now slightly beats the oracle map, also in open
  loop at 6M (p50 17.4 vs 20.5 us).

## Lock-block stride (`kstride`, 2026-11-20 03:07)

`results/cxl_20261120_0307/kstride.csv`: after `56d822a`; 3 reps, 69 runs, no errors.
Uniform keys, L=1024, 16x3, cf, 2a. k ops/s (median) by meta lines per lock (stride = 64 B
x lines), via `--pad-lines`:

| stride | multiple of 512 B? | fixed layout | reactive (xy-first) | plain Lamport |
|---|---|---|---|---|
| 128 B, 192 B | no | | | 11142, 11136 |
| 512 B | **yes** | | | **10457** |
| 1024 B, 1088 B | yes, no | | | **10636**, 11054 |
| 2048 B | **yes** | | | **10634** |
| 2880-3008 B (45-47 lines) | no | 11131, 11106, 11053 | | |
| **3072 B (48 lines)** | **yes** | **10418** | **10466** | **10412** |
| 3136-3264 B (49-51 lines) | no | 11027, 11104, 11065 | 11066, 10996, 10988 | 11053 (3136) |
| 3584 B (56 lines) | **yes** | **10453** | | |
| 4096 B (64 lines) | **yes** | **10405** | **10428** | **10438** |

- **Every stride that is a multiple of 512 B costs 4-6%; every other stride is within ~1% of
  the best**, for all three lock types and the same code. So with such a stride every lock's
  hot metadata lines fall on the same offsets modulo 512 B, which on this device (or its
  interleaving) costs throughput. Pair alignment does not matter here (odd and even line
  counts are equal), unlike on the dev box.
- **The reactive lock's remaining Lamport-path cost was this:** at 49 lines it gets 11066,
  0.6% below the best fixed layout (11131), against 10466 at its natural 48.
- The scan region (Lamport's `b[]`, announce lines) has P = 16 lines per lock, a 1 KB
  stride, in every configuration measured so far; it may carry the same penalty for all of
  them.

## Flat merged bakery (`bakery`, `kvbakery`, 2026-11-23 19:49)

`results/cxl_20261123_1949/`: `-a bakery` (design §4g g5/g6) against the tournament,
Lamport and reactive 12:4:64; cf + clwb, CXL node 2, 3 reps, medians, 516 + 132 runs, no
errors, spread mostly below 5% (max 11%). k acquisitions/s, fairness = per-node min/max.

**Nearly uncontended (L=256), closed loop:**

| N x T | tournament | Lamport | reactive | bakery | bakery line reads/s |
|---|---|---|---|---|---|
| 4x3 (2a) | 2714 | 2982 | 2962 | **3550** | 32M |
| 8x3 (2a) | 3922 | 5660 | 5586 | **6119** | 86M |
| 16x2 (2a) | 4008 | 7167 | 7021 | **7227** | 217M |
| 16x3 (2a) | 5779 | **9638** | 9467 | 7692 | 231M |
| 32x2 (2a) | 6136 | **10938** | 10825 | 4349 (fair 0.83) | 270M |
| 16x1 (P1) | 2077 | 3894 | | **4247** | 127M |
| 32x1 (P1) | 3365 | **7084** | | 4421 | 274M |

- **Per acquisition, the bakery is the fastest lock measured.** Open loop at 16x3 L=256, its
  lock p50 / p99 is the lowest at every rate (0.5M: 3.6 / 6.9 us; Lamport 4.0 / 7.4,
  tournament 7.7 / 14.8) and it stays unsaturated at 6M, where the tournament saturates.
  At 16x1 its lock p50 equals Lamport's (2.4 us) with a lower p99.
- **In aggregate it hits the device's read bandwidth.** Each acquisition reads the other
  P-1 slots twice (rounds 2 and 4). Its plateau is 230-275M line reads/s (last column),
  the device's measured ceiling (`rdbatch` 263-275M at T=32-60, "Device concurrency"). Below
  that (N <= 8, 16x1) it beats Lamport; at 16x3 it is 20% below, at 32 nodes 60% below and
  less fair. The §4g cost model ("width is nearly free") holds for latency, not for
  bandwidth: reads per acquisition grow as 2(N-1) against O(1) for Lamport's fast path.

**Contended (L=1):**

| N x T | Phase 1: tournament / bakery | 2a: tournament / bakery |
|---|---|---|
| 4x3 | 417 / 210 | 1530 / 1447 |
| 8x3 | 478 / 178 | 1525 / 1448 |
| 16x3 | 486 / 146 | 1441 / 1318 |
| 32x2 | 478 / 108 | 1388 / 1219 |
| 16x1 / 32x1 | 507 / 142, 507 / 104 | |

- **A cross-node handoff costs 3-4.5x the tournament's** (16x3: 6.8 us vs 2.1 us), and the
  gap grows with N. Cohort passing (2a, `-K 64`) hides most of it (-5 to -12%). Fairness
  is 1.00 throughout (Lamport: 0.15-0.87).
- Open loop 16x3 L=1: lowest p50 at 100k (3.7 us; tournament 7.9), 4.5x the tournament's
  from 500k on (70 vs 15 us); no rate up to 1.25M saturates it.
- Middle contention (16x3, 2a): L=4 bakery 1399 vs tournament 2397; L=16 3911 vs 4227;
  L=64 **7145** vs 5332 (Lamport 5134).
- Likely cause (not measured on CXL; the CSV has no bakery counters): the strict wait rule
  (`wait while slot[j].choosing ...`) makes the successor wait for the releasing node's next
  doorway. In Phase 1 the node's next thread (or, at T=1, the releaser itself) starts its
  doorway right after the release, so the successor's re-read often finds it choosing and
  waits two more rounds. On the dev box 26-37% of contended waits saw a choosing blocker.
  Classic bakery does not wait there: once j was seen with choosing = 0 after our ticket
  was published, only j's ticket matters, and {choosing, 0} has ticket 0.

**Predecessor polling (g6)** vs re-reading every blocker on each poll: Phase 1 L=1
1.4-1.8x faster (16x3 146k vs 103k; 32x2 109k vs 59k); 2a L=1 +6-15%; 2a L=16 mixed (16x3:
3872k vs 4428k, poll-all 14% faster; 32x2 equal).

**KV store (16x3, 2a):**

| keys, L | Lamport map | top:16 | tournament map | reactive | bakery | server chain |
|---|---|---|---|---|---|---|
| uniform, 1024 | **11.14M** | 10.87M | 5.78M | 10.97M | 7.72M | 7.00M |
| Zipf 0.99, 1024 | 1.50M | **6.91M** | 5.22M | 6.88M | 3.53M | 5.57M |
| Zipf 0.99, 64 | 1.31M | 5.31M | 4.99M | **5.32M** | 3.10M | 5.07M |
| Zipf 0.99 + F 0.9, 1024 | **11.32M** | 10.48M | 5.96M | 11.29M | 8.07M | 7.15M |

- Uniform: the read-bandwidth plateau again (-31% vs Lamport). Zipf: the hot stripes are
  contended, so the handoff cost dominates (-49% vs reactive). Fairness 0.96-0.98 (others
  0.84-0.95).
- Open loop, Zipf L=1024: the bakery has the lowest op p50 / p99 at 1M (3.7 / 8.7 us vs
  reactive 4.4 / 13.8) and saturates at 3.5M; the map and reactive reach 6M.

## k-ary bakery tree (`bktree`, `kvbktree`, 2026-11-23 21:07)

`results/cxl_20261123_2107/`: `-a bakery --bakery-arity K` (design §4g g5b; flat = K 0)
against the tournament and Lamport; cf + clwb, CXL node 2, 3 reps, medians, 684 + 63 runs,
no failed runs. Median spread is 0.9%; the largest is 16% (flat 16x2 L=256 P1) and the next 10%.
Arities >= N are not run. `preflight` did not run (typo `preflisht` in `errors.log`).
k acquisitions/s.

**Contended (L=1, Phase 1):**

| N x T | tournament | flat | K2 | K4 | K8 | Lamport |
|---|---|---|---|---|---|---|
| 4x3 | **419** | 213 | 294 | | | 125 |
| 8x3 | **493** | 176 | 387 | 271 | | 69 |
| 16x2 | **486** | 142 | 387 | 313 | 258 | 36 |
| 16x3 | **483** | 146 | 383 | 299 | 255 | 37 |
| 32x2 | **473** | 109 | 379 | 336 | 325 | 18 |
| 16x1 | **505** | 143 | 390 | 350 | 248 | 36 |
| 32x1 | **501** | 104 | 390 | 345 | 366 | 18 |

- **K2 recovers most of the gap and stays flat in N**: 78-81% of the tournament from 8
  to 32 nodes (flat: 21-36%). A cross-node handoff costs 2.6 us against the tournament's
  2.1 us; the flat bakery's 6.8 us (16x3) was its width, not the doorway alone. Fairness
  0.98-1.00.
- **2a, L=1:** the tree matches the tournament (16x3: K2-K8 1408-1431 vs 1441; 32x2
  1378-1382 vs 1392; flat 1312 / 1229).
- Open loop 16x3 L=1: the flat bakery has the lowest p50 at 100k (2.6 us; tournament 5.6,
  K2 7.7). From 500k the tournament leads (p50 12.8 us; K2 23.6, K4 34.8, flat 69.6).
  Nothing saturates up to 1.25M except Lamport.

**Nearly uncontended (L=256), closed loop:**

| N x T | tournament | Lamport | flat | K2 | K4 | K8 |
|---|---|---|---|---|---|---|
| 4x3 (2a) | 2696 | 2959 | **3465** | 2190 | | |
| 8x3 (2a) | 3882 | 5637 | **5997** | 3080 | 4151 | |
| 16x2 (2a) | 4010 | **7140** | 7131 | 3130 | 5286 | 5171 |
| 16x3 (2a) | 5767 | **9610** | 7716 | 4462 | 7310 | 7060 |
| 32x2 (2a) | 6039 | **11036** | 4516 (fair 0.84) | 4771 | 6790 | 7532 |
| 16x1 (P1) | 2069 | 3890 | **4195** | 1655 | 2841 | 2814 |
| 32x1 (P1) | 3359 | **7089** | 4614 | 2600 | 3940 | 5136 |

- **Each level costs about 1.9 us uncontended.** Open loop 16x3 L=256 at 0.5M, lock p50:
  flat 2.4 us (= Lamport), K4 / K8 (2 levels) 4.1, K2 (4 levels) 7.7, tournament 5.6.
  Below the bandwidth ceiling (N <= 16), fewer levels win, and the flat bakery is fastest.
- **At 32 nodes the tree lifts the ceiling:** K8 reads 20 lines per acquisition instead of
  62. 32x2 K8 7.5M = 150M line reads/s, below the device's 230-275M; flat 4.5M = 280M.
  K8 beats the tournament by 25% but is 32% below Lamport, which reads O(1) lines.
- Open loop 16x3 L=256: K2 saturates at 5M (4.46M served) and the tournament at 6M
  (5.73M). Flat, K4, K8 and Lamport serve 6M; flat and Lamport have the lowest p99 (21-27
  us at 6M; K4 70, K8 86).
- Middle contention (16x3, 2a): L=4 tournament **2342**, K2 1994, K4 1756, flat 1390; L=16
  tournament **4264**, K4 4017, flat 3840; L=64 flat **7343**, K4 6327, tournament 5351,
  Lamport 5177.

**KV store (16x3, 2a, L=1024), M ops/s:**

| keys | Lamport map | top:16 | reactive | flat | K2 | K4 | K8 |
|---|---|---|---|---|---|---|---|
| uniform | **11.11** | 10.89 | 10.95 | 7.73 | 4.54 | 7.60 | 7.29 |
| Zipf 0.99 | 1.49 | **6.89** | **6.89** | 3.52 | 4.09 | 5.29 | 4.41 |
| Zipf 0.99 + F 0.9 | **11.25** | 10.50 | 11.19 | 8.07 | 4.65 | 7.75 | 7.58 |

- K4 is the best bakery under Zipf (+50% over flat) but 23% below top:16 and reactive.
  Uniform: the flat bakery and K4 tie, 30% below the Lamport map. All runs: 0 errors.

**Summary.** No single arity is best: K2 is best under contention and flat (N <= 16) or K8
(32 nodes) when uncontended, and each is beaten by the tournament or Lamport in the same
regime. The bakery wins only at middle contention with many locks (L=64, flat +37% over
the tournament). In the KV store, it never wins. Per level, a 2-way bakery node handoff
(2.6 us) costs more than a Peterson node (2.1 us). Whether the strict wait rule causes this
(previous section) is still unmeasured. An adaptive root (§4g g7) can at best pick the better
of the two root algorithms per regime; with these numbers it would not beat
reactive Lamport/tournament.

## Bakery wait rule (`bkwait`, `kvbkwait`, 2026-11-23 22:52)

`results/cxl_20261123_2252/`: `--bakery-wait strict` (default, the spec's pseudocode) vs
`classic` (design §4g g3) at flat, K=2 and K=4, with the tournament as reference; cf + clwb,
CXL node 2, 3 reps, medians, 438 + 54 runs, no errors. Spread is mostly below 5% (max 10%).
k acquisitions/s, classic / strict.

**Contended (L=1, Phase 1):**

| N x T | tournament | flat | K2 | K4 |
|---|---|---|---|---|
| 4x3 | **420** | 291 / 201 | 375 / 297 | |
| 8x3 | **496** | 246 / 179 | 384 / 373 | 334 / 283 |
| 16x2 | **490** | 228 / 142 | 386 / 387 | 332 / 311 |
| 16x3 | **485** | 220 / 147 | 380 / 382 | 330 / 299 |
| 32x2 | **473** | 205 / 110 | 374 / 374 | 362 / 335 |
| 16x1 | **507** | 232 / 142 | 388 / 394 | 341 / 366 |
| 32x1 | **510** | 216 / 105 | 377 / 380 | 370 / 334 |

- **The flat bakery gains 1.4-2.1x**, more at larger N: the strict rule was most of its
  contended cost. K4 gains 0-11% (16x1: -7%, within its 8% spread). K2 is unchanged at 8 nodes and above.
  At 4x3, where the tree has a single 2-way root, it gains 26%.
- **The tournament still leads by 22-27%** over the best bakery (K2 at 8+ nodes). The
  strict rule does not explain the K2 tree's slower handoff.
- Likely reason (hypothesis; the CSV has no bakery counters): the choosing case shows up
  in the batched re-read of the *other* blockers after the predecessor changes. A
  2-way node has no other blockers, so the predecessor poll sees its slot change to 0
  before the re-entry.

**L=16:**

| N x T | 2a: tournament | flat | K4 | P1: tournament | flat | K4 |
|---|---|---|---|---|---|---|
| 4x3 | 2502 | **2719** / 2646 | | 2285 | **2422** / 2286 | |
| 8x3 | 3277 | **3689** / 3436 | 3112 / 3051 | 2972 | **3232** / 2835 | 2757 / 2681 |
| 16x2 | 3276 | **3668** / 3431 | 3402 / 3352 | 3074 | **3476** / 2849 | 3253 / 3152 |
| 16x3 | **4241** | 4154 / 3885 | 4149 / 4043 | **3808** | 3316 / 2212 | 3652 / 3570 |
| 32x2 | **4195** | 3621 / 3276 | 3952 / 3879 | **3923** | 3244 / 1670 | 3664 / 3667 |

- With classic, the flat bakery beats the tournament at L=16 up to 16x2 (+6-13%). At 16x3
  and 32x2 the tournament stays ahead. Phase 1 flat 32x2 nearly doubles (1670 → 3244),
  and its p99 drops from 623 to 119 us.
- 2a L=1: flat +4-10%, the trees ±2%; all within 3% of the tournament.

**KV store (16x3, 2a, L=1024):** classic vs strict within ±2.5% everywhere (Zipf: flat
3.60 / 3.53M, K4 5.46 / 5.33M; uniform flat 7.52 / 7.68M). Cohort passing and the many locks
hide the doorway.

**Summary.** Classic is never worse beyond noise and fixes most of the flat bakery's
contended handoff. It does not change the overall picture: under contention the
tournament still wins at every N, by about 22% over K2.

## Prefix-retention go/no-go (`g1bound`, 2026-11-24 21:00)

`results/cxl_20261124_2100/`: design §4g g1's ceiling. Only a subset of the N nodes
acquires (`ncl_bench --active`), L=1, closed loop with think time 0 / 2 / 10 us; the bound
is the tournament over just the levels g1 would still climb (`-n 2` with node 0 alone for
one node, `-n 2` for {0, N/2}, `-n 4` for {0, N/4, N/2, 3N/4}). cf + clwb, CXL node 2,
2 reps, medians, 648 runs, no failed runs. Median spread 3.8%; 41 of 324 cells spread more
than 15%, mostly the leaf-meeting subsets (near2, near4) and reactive there (it flips
modes between runs). The bound runs use other CPUs than the subset runs (nodes 0..n-1
are adjacent), which is not controlled. The bound ignores g1's own costs (release check,
sweeper).

**Bound / best existing lock** (the best of tournament, Lamport and reactive at the same
subset), by think time 0 / 2 / 10 us:

| N x T, mode | one {0} | far2 {0, N/2} | far4 {0, N/4, N/2, 3N/4} |
|---|---|---|---|
| 16x1 P1 | 1.55 / 1.28 / 1.10 | 2.08 / 1.15 / 1.05 | 1.05 / 1.33 / 1.20 |
| 16x1 2a | 1.41 / 1.21 / 1.08 | 1.62 / 1.15 / 1.05 | 1.08 / 1.21 / 1.24 |
| 16x3 P1 | 1.43 / 1.32 / 1.09 | 1.49 / 1.48 / 1.83 | 0.93 / 0.96 / 0.91 |
| 16x3 2a | 1.04 / 1.33 / 1.08 | 1.09 / 1.52 / 1.08 | 1.00 / 1.08 / 1.17 |
| 32x2 P1 | 1.54 / 1.46 / 1.07 | 1.96 / 2.00 / 1.53 | 1.30 / 1.20 / 1.56 |
| 32x2 2a | 1.11 / 1.19 / 1.08 | 1.21 / 2.06 / 1.05 | 1.16 / 1.37 / 1.38 |

Against the plain tournament alone the bound is 1.2-3.7x for one node, 1.15-2.1x for
far2 and 0.9-1.7x for far4.

- **Go.** The bound beats every existing lock by >= 10% in 36 of 54 cells, by 8-106% (median 21%) in
  2a at think 2 us (the deployment case, moderate load). It does not help where cohort
  passing already hides the global path (2a, think 0: 0-21%), at light load for a single
  node (think 10 us: 7-10%), or for 4 contenders at 16x3 Phase 1 (0.91-0.96; the
  tournament with 2 unused lower levels is slightly faster than `-n 4`, possibly the CPU
  placement).
- **Per level.** Lock p50 for one node at 16x1 P1: tournament (4 levels) 5.2 us, bound
  (root only) 1.3 us, Lamport 2.2 us: ~1.3 us per uncontended Peterson level, and one
  level is cheaper than Lamport's fast path. g1's release check (one load round) comes out
  of that 0.9 us margin; the acquire check alone is free on cf.
- **Leaf meetings cost the tournament dearly.** {0,1} vs {0,8} at 16x1 P1 think 0: 155k vs
  249k; 16x3 2a think 2 us: 371k vs 578k. The waiter climbs the upper levels after every
  handoff, on the critical path. g1 keeps nothing there (g2's case).
- **Reactive mispicks near2.** It often runs the tournament where Lamport is faster (16x1
  P1 think 2 us: 239k vs 339k; 32x2 P1 think 10 us: 89k vs 239k), bimodal between runs.

## Prefix retention (`g1`, 2026-11-24 22:32)

`results/cxl_20261124_2232/`: `-a tournament --retain` (design §4g g1) with the default
adaptive policy (`retain`, penalty 16) and keeping at every release (`retain_always`,
penalty 0), against the plain tournament, reactive and the CPU-matched bounds (now on the
subset's own CPUs) at the g1bound subsets, L=1, think 0 / 2 / 10 us; plus every node at
L = 1, 16, 256. cf + clwb, CXL node 2, 2 reps (means), 792 runs, no failures. Median
spread 2.3%; 40 of 396 cells spread more than 15%.

**Retain (adaptive) at the subsets**, 18 cells each (3 N x T, Phase 1 and 2a, 3 think times):

| subset | / tournament | / reactive | / best of both | / bound |
|---|---|---|---|---|
| one {0} | 1.08-2.60, median 1.82 | 0.89-1.30, median 1.04 | 0.89-1.30, median 1.04 | 0.70-1.00, median 0.89 |
| far2 {0, N/2} | 1.16-2.62, median 1.74 | 0.99-2.70, median 1.48 | 0.99-2.62, median 1.48 | 0.85-1.30, median 0.95 |
| far4 {0, N/4, N/2, 3N/4} | 0.96-1.37, median 1.02 | 0.92-1.31, median 1.12 | 0.92-1.19, median 1.01 | 0.76-1.11, median 0.89 |
| near2 {0, 1} | 0.88-1.28, median 0.96 | 0.58-1.15, median 0.97 | 0.58-1.04, median 0.92 | (leaf meeting, nothing to keep) |

Selected cells, k acquisitions/s (tournament / reactive / retain / retain_always / bound):

| cell | one | far2 | far4 |
|---|---|---|---|
| 16x1 P1 think 0 | 126 / 248 / 324 / 313 / 396 | 249 / 231 / 512 / 508 / 451 | 490 / 422 / 492 / 476 / 513 |
| 16x1 P1 think 2 us | 107 / 177 / 195 / 197 / 216 | 201 / 266 / 393 / 381 / 426 | 401 / 300 / 393 / 457 / 506 |
| 16x3 2a think 2 us | 329 / 554 / 597 / 596 / 694 | 583 / 553 / 796 / 797 / 877 | 817 / 821 / 829 / 851 / 857 |
| 32x2 P1 think 2 us | 106 / 256 / 266 / 256 / 365 | 169 / 165 / 444 / 446 / 371 | 288 / 330 / 394 / 419 / 419 |
| 32x2 2a think 2 us | 192 / 409 / 424 / 371 / 484 | 322 / 274 / 688 / 684 / 709 | 495 / 529 / 624 / 623 / 695 |

**Every node** (think 0), retain / retain_always relative to the plain tournament:

| N x T, mode | L=1 | L=16 | L=256 |
|---|---|---|---|
| 16x1 P1 | -10% / -7% | -2% / -83% | -4% / -75% |
| 16x3 P1 | -4% / -3% | -1% / -71% | -1% / -79% |
| 32x2 P1 | -6% / -8% | -1% / -71% | -1% / -78% |
| 16x1 2a | -8% / -10% | -2% / -84% | -4% / -76% |
| 16x3 2a | -1% / -1% | -3% / -73% | -0% / -79% |
| 32x2 2a | -0% / +1% | -0% / -72% | -1% / -78% |

- **One and two far-apart contenders: retention delivers.** far2 is 1.16-2.62x the
  tournament and 1.48x reactive (median), and is the best lock in every far2 cell but one (16x3 2a think 10 us, 1% under reactive); one
  node is 1.82x the tournament and matches or beats reactive (median 1.04; 0.89 at 32x2 2a
  think 10 us). Fairness is unchanged or better (32x2 P1 far2 think 2 us: min/max 0.81 vs
  0.66). Counters: one hit per acquisition, depth-1 levels skipped, almost no drops.
- **Gap to the bound for one node (median 0.89, 0.70 at 32x2 P1 think 0).** 16x1 P1
  think 0: 3.1 vs 2.5 us per acquisition, ~0.6 us, one load round: the release check,
  which reads depth-1 flags and finds nothing. far2 meets or exceeds its bound (up to
  1.30x at 32x2; the `-n 2` bound has another lock layout, so read it as approximate).
- **far4: the policy is all-or-nothing, and that loses the gain.** The four nodes meet at
  level depth-1, so the right prefix is depth-2 levels. When the release check finds no
  waiter, the node keeps depth-1 levels; a node then arrives at level depth-1 and is
  freed by an acquire check or the sweeper, which charges the penalty, and the node stops
  keeping anything (16x1 P1 think 2 us: 99% policy skips, 393k = tournament, while
  retain_always reaches 457k; 32x2 P1 think 0: 56% skips). At think 10 us retain_always
  loses (-11 to -21%: waiters wait for the sweeper), so neither fixed setting is right.
- **near2 costs 4-12%** (median 0.96 of the tournament): nothing can be kept, but every
  release pays the release check, which finds the sibling at level 1 and is not charged.
- **Every node: the policy works where it must.** Keeping at every release collapses
  (-71 to -84% at L=16 and 256, as on the dev box); the adaptive policy skips 90-99% of
  keeps there and costs 0-4%. At L=1 it costs up to 10% (16x1 P1): again the release
  check, which finds a waiter at level 1 each time.
- **Next: learn the keep height instead of on/off.** Per lock, node-local: the lowest
  level at which a waiter forced a drop (acquire check, sweeper) or the release check found
  one caps the next keep below it, and the release check is skipped while the cap is 0
  (re-probe occasionally). Expected: far4 at retain_always's level without its idle-node
  losses, near2 and all-nodes L=1 at the tournament's cost. Separately, `retain_acq`
  (no release check) measures how much of the one-node gap the release check is.

## Prefix retention, learned keep height (`g1`, 2026-11-25 18:47)

> **Caveat for every `--active` run so far (g1bound, g1, both g1 sections):** inactive
> nodes spun in `ncl_node_detach`'s barrier for the whole run (uncached loads of a done
> line, no backoff; fixed 2026-11-25: spin, then 100 us sleeps). At N=16, `one` ran with
> 15 such pollers, the bounds (`-n 2`, `-n 4`) with 0-3, so the subsets competed with
> device reads and unpinned spinning processes that the bounds did not. Comparisons at one
> subset share the effect; subset-vs-bound ratios may be biased against the subsets. On
> the dev box (DRAM, 20 CPUs) `-n 8 --active 0` is unchanged (0.77M), while `-n 16
> --active 0-7` in 2a went from 0.43M to 2.33M (oversubscribed). Re-run g1 to check.

`results/cxl_20261125_1847/`: same grid as the previous section, with the learned keep
height (`--retain-probe 16`) replacing the on/off policy. Variants: `retain_both`
(the default then: acquire and release checks), `retain_acq` (acquire check only),
`retain_both_always` (keep depth-1 levels at every release); plus the plain tournament,
reactive and the CPU-matched bounds. 972 runs, 2 reps, no failures; median rep spread
1.5-3.8% (reactive the highest). Tables: `scripts/cxl_summary.py results/cxl_20261125_1847 g1`.

**Ratios over the 18 cells per subset (min / median / max):**

| subset | retain_both / tour | retain_acq / tour | retain_both / reactive | retain_acq / reactive | retain_acq / bound |
|---|---|---|---|---|---|
| one {0} | 1.09 / 1.83 / 2.43 | 1.08 / 2.03 / 3.19 | 0.99 / 1.03 / 1.21 | 1.01 / 1.19 / 1.40 | 0.83 / 0.97 / 1.02 |
| far2 {0, N/2} | 0.97 / 1.69 / 2.68 | 1.20 / 1.81 / 2.33 | 1.02 / 1.64 / 2.59 | 1.07 / 1.79 / 2.37 | 0.83 / 0.99 / 1.23 |
| far4 | 0.98 / 1.15 / 1.53 | 1.00 / 1.20 / 1.49 | 0.99 / 1.15 / 1.49 | 1.02 / 1.20 / 1.63 | 0.87 / 0.98 / 1.16 |
| near2 {0, 1} | 0.95 / 1.00 / 1.16 | 0.94 / 1.01 / 1.15 | 0.44 / 0.98 / 1.04 | 0.43 / 0.98 / 1.04 | (nothing to keep) |

The previous run's on/off policy: far4 1.02, near2 0.96 of the tournament (median).

Selected cells, k acq/s (tournament / reactive / retain_both / retain_acq / retain_both_always):

| cell | one | far2 | far4 |
|---|---|---|---|
| 16x1 P1 think 0 | 131 / 256 / 309 / 358 / 313 | 249 / 222 / 519 / 526 / 480 | 474 / 461 / 489 / 494 / 482 |
| 16x1 P1 think 2 us | 108 / 174 / 194 / 218 / 196 | 208 / 345 / 382 / 421 / 382 | 407 / 352 / 456 / 492 / 446 |
| 16x3 2a think 2 us | 329 / 543 / 620 / 708 / 615 | 592 / 546 / 866 / 908 / 854 | 837 / 821 / 866 / 837 / 849 |
| 32x2 P1 think 2 us | 106 / 252 / 258 / 339 / 265 | 213 / 184 / 439 / 427 / 483 | 293 / 315 / 448 / 436 / 449 |
| 32x2 2a think 2 us | 195 / 399 / 447 / 472 / 448 | 324 / 261 / 556 / 599 / 578 | 471 / 537 / 595 / 643 / 703 |

**Every node** (think 0), relative to the plain tournament: retain_both 0.96-1.02,
retain_acq 0.96-1.02, keep-always 0.17-0.29 at L = 16, 256 (0.95-1.00 at L=1). Reactive
was not run in this part.

- **The learned height fixes the on/off policy's losses.** far4 settles at depth-2 kept
  levels (2 of 4 skipped at N=16, 3 of 5 at N=32, a hit on every Phase 1 acquisition) and
  probes the meeting level about once per 4096 releases (cap lowerings 0.0003/acq): 1.15x
  the tournament (was 1.02). near2 and every node at L=1 settle at cap 0 and skip the
  release check: 1.00 (was 0.96, and up to -10% at L=1).
- **The release check costs more than it saves.** Without it (`retain_acq`) one node is
  2.03x the tournament (vs 1.83) and 0.97 of the bound (vs 0.90); far2 and far4 reach
  0.99 and 0.98 of their bounds. It loses nowhere measurable (every-node cells within
  noise of retain_both). **Default changed to `--retain-check acquire`** (2026-11-25).
  Caveat: with the acquire check alone a waiter on an idle node's kept levels depends on
  the sweeper; on an oversubscribed host with keep-always (`--retain-probe 0`) that is
  slow (dev box stress under ctest -j8: timeouts), the learned height avoids it.
- **Against reactive** (retain_acq): faster in every cell of one, far2 and far4 (54 of
  54, 16 / 18 / 16 of 18 by more than 5%), median 1.19x for one node (reactive runs
  Lamport's fast path; retention's single root level is cheaper), 1.79x for far2 (reactive
  climbs the full tree or retries Lamport's slow path), 1.20x for far4. Fairness is
  better too (min/max at far2: worst cell 0.95 vs reactive 0.71; far4 0.88 vs 0.74).
  near2 (leaf meeting): median 0.98, but reactive wins clearly where it picks Lamport for
  two light contenders: 16x1 think 2 us 335k vs 145k (P1), 246k vs 144k (2a); think 10 us
  144k vs 113k. Retention keeps nothing there; that is g2's case, or a reason to combine
  the two (reactive's Lamport mode for leaf-meeting pairs, retention in tournament mode).

## Hot-slot subtree go/no-go (`g2bound`, 2026-11-26 06:49)

`results/cxl_20261126_0649/`: design §4g g2's bounds, tournaments over just the levels a
g2 path climbs with the other side idle, on the CPUs of the subset they model (`hot1_k2`
`-n 4 --active 0`, `hot2_k2` `-n 4 --active 0,1`, `hot2_k4` `-n 8 --active 0,2`, `hot4_k4`
`-n 8 --active 0-3`), and the cold path's extra level (`cold1` `-n 2N --active 0` vs the
tournament's `one`; `coldall` `-n 2N --active 0..N-1` vs every node on the tournament).
References at the g1 subsets: tournament, reactive, g1 (`--retain`, acquire check). cf +
clwb, 2 reps, 792 runs, no failures; idle nodes now back off in the detach barrier. Tables:
`scripts/cxl_summary.py results/cxl_20261126_0649 g2bound`.

**Bound / best existing lock (tournament, reactive, g1), min / median / max over 18 cells:**

| case | ratio |
|---|---|
| near2 {0,1}: hot2_k2 | 0.94 / 1.71 / 2.33 (>= 1.2 in 12 of 18; 5 of 6 at think 2 us) |
| near2: hot2_k4 (placed) | 0.84 / 1.67 / 2.44 |
| near4 {0-3}: hot4_k4 | 1.03 / 1.39 / 1.85 |
| one {0}: hot1_k2 | 0.63 / 0.80 / 1.00 |
| far2: hot2_k4 | 0.46 / 0.63 / 1.00 |
| far4: hot4_k4 | 0.54 / 0.58 / 1.01 |
| **cold path, one node: cold1 / tournament** | 0.82 / 0.88 / 1.02 |
| **cold path, every node: coldall / tournament** | **0.53 / 0.59 / 0.98** |

Selected cells, k acq/s (near2 tournament / reactive / g1 / hot2_k2; all tournament /
coldall): 16x1 P1 think 0: 117 / 149 / 143 / 257; 474 / 264. 32x2 P1 think 2 us: 110 /
108 / 111 / 228; 445 / 264. 16x3 2a think 2 us: 347 / 350 / 367 / 591; 778 / 543.

- **The hot path delivers where g1 cannot.** Leaf-meeting pairs get 1.71x the best existing
  lock (median), four adjacent nodes 1.39x. The criterion (>= 1.2x in most near2 cells at
  think 2 us) is met. Not at 16x1 think 10 us (0.94; light load, reactive's Lamport).
  Placement (k=4, meeting at H's top) is no better than k=2 here (1.67 vs 1.71): one more
  level offsets the shorter post-handoff climb.
- **Where g1 works, g1 is better.** One node: hot1_k2 is 0.80 of the best (g1 climbs the
  root only, g2 an H level plus R); far2 0.63, far4 0.58. So g2 must not admit nodes that
  g1 already serves.
- **The structural cold level fails the criterion (<= ~10%).** Uncontended it costs 12%
  (one level of ~5); when every node contends, 41% (median; 2a with cohort passing at
  think 0 hides it: 0.97-0.98). Under contention the extra level is on the handoff's
  critical path: after the cold tree's top is handed over, the waiter still climbs R
  before entering (16x1 P1: 2.1 us per acquisition on the tournament, 3.8 us with the extra
  level). **g2 as specified: no-go.** It would slow every contended lock by ~40% to speed up
  leaf-meeting pairs.
- **What would make it go** (design §4g g2, revision): bypass R while no slot is held, so
  the cold level is paid only while hot nodes exist; and admit only nodes whose g1 cap shows
  contenders meeting low (g1 cannot help them). Then the remaining cost is the mixed case,
  hot nodes plus contending cold nodes, which the fairness trigger already returns to the
  plain shape.

**g1 rerun (same directory, `g1.csv`) after the barrier fix:** within noise of the 18:47 run
(median change per subset and variant -2.4% to +4.3%), so the spinning idle nodes did not
bias those results. Acquire check, learned height: one 1.98x the tournament (1.15x the best
existing lock, 0.98 of the bound), far2 1.77x (1.46x, 1.00), far4 1.14x (1.14x, 1.00), near2
1.00x; every node 0.93-1.00x. Keeping at every release with the acquire check alone is now
clearly wrong at far4 (0.63x the tournament: waiters at the meeting level wait for the
sweeper), which the learned height avoids.

## Cost of g2's root bypass (`g2bypass`, 2026-11-26 07:58)

`results/cxl_20261126_0758/`: `-a tournament --hot-probe` (one more line per lock,
`hot_mode`, never written, read in the root's entry-check batch after the root's flag and
turn: what a cold node pays in g2 while no hot slot is held, design §4g g2) vs the plain
tournament, back to back; every node at L = 1, 16, 256 and the subsets one {0} and far2
{0, N/2}; Phase 1 and 2a, think 0 and 2 us, 16x1 16x3 32x2. cf + clwb, 3 reps, 360 runs, no
failures. `scripts/cxl_summary.py results/cxl_20261126_0758 g2bypass`.

**probe / plain, min / median / max over 12 cells per case:** every node L=1 0.920 / 0.983 /
1.004; L=16 0.969 / 0.991 / 1.029; L=256 0.984 / 0.993 / 1.005; far2 0.948 / 1.003 / 1.060;
one 0.949 / 1.000 / 1.024. All 60 cells: median 0.993.

- **Small almost everywhere.** Median 0.7%; spread locks (L=16, 256) and the subsets are
  within rep spread (subset cells spread up to 14%, so their 5% swings both ways are noise).
- **One systematic loss: a single lock contended by every node, Phase 1, growing with N.**
  16x1 1.5%, 16x3 2.5%, 32x2 6-8% (think 0: 457k -> 418-434k, think 2 us: 471k ->
  436-447k, lower in all 3 reps; rep spread 3.8% / 2.6%). In 2a the same cells are within
  noise (0.98-1.00): cohort passing takes the root handoff off most acquisitions. The waiter
  at the root polls three lines instead of two, and the poll that sees the release is on
  the handoff's critical path; an ordered 3-line batch completes with the slowest load.
  Any fresh `hot_mode` read must be ordered after the loads that grant entry, so the
  alternative is a separate round (worse); folding it into the flag word does not work
  (a flag can be older than the latest `hot_mode` change from our own side).
- **Verdict: go for g2 with the bypass** (criterion: median <= 2%, no cell more than 5%
  beyond rep spread: the worst, 8.0% at spread 3.8%, is 4.2% beyond). The cost to locks
  without hot nodes is ~1%, except up to 8% on one lock hammered by 32 nodes in Phase 1,
  against 41% for an always-present R.

## Hot-slot subtree, first implementation (`g2`, 2026-11-26 08:47)

`results/cxl_20261126_0847/`: `-a tournament --retain --hot K` (design §4g g2: g1 in the
cold tree, K hot slots; `g2_k2`, `g2_k4`) vs g1 (`--retain`), the tournament and reactive
at the g1 subsets (Phase 1 and 2a, L=1, think 0 / 2 / 10 us), and every node at L = 1, 16,
256 (think 0). Defaults: window 1 ms, lease 1 ms, cold-share eviction at 8 of the last 16
hot acquisitions. cf + clwb, 2 reps, 1044 runs, no failures. Tables:
`scripts/cxl_summary.py results/cxl_20261126_0847 g2`.

**Ratio to g1, min / median / max over 18 cells:**

| subset | g2_k2 / g1 | g2_k4 / g1 | g2_k2 / best existing | g2_k4 / best existing |
|---|---|---|---|---|
| near2 {0,1} | 1.05 / **1.66** / 2.46 | 1.06 / **1.74** / 2.43 | 0.94 / 1.64 / 2.49 | 0.84 / 1.70 / 2.41 |
| near4 {0-3} | 0.99 / 1.04 / 1.75 | 1.05 / **1.39** / 1.88 | 0.96 / 1.04 / 1.71 | 1.04 / 1.40 / 1.84 |
| one {0} | 0.95 / 0.99 / 1.02 | 0.96 / 1.00 / 1.06 | | |
| far2 | 0.97 / 1.00 / 1.13 | 0.95 / 0.99 / 1.09 | | |
| far4 | 0.96 / 0.99 / 1.04 | 0.96 / 0.99 / 1.02 | | |

Every node, ratio to g1: L=1 0.91-1.02, L=16 0.91-0.98, L=256 **0.84-0.89**.

- **The target case works.** Leaf-meeting pairs 1.66x g1 (1.64x the best existing lock),
  fairness 1.00; four adjacent nodes need k=4 (1.39x; k=2 holds only two of them). Where g1
  already works (one, far2, far4) g2 is never admitted and costs nothing measurable.
- **Every node on one lock: unfair.** About half the acquisitions take the hot path and the
  hot nodes take most of the lock: min/max fairness 0.12-0.25 in most cells (g1 ~1.0).
  near4 with k=2 likewise (0.40-0.72). The cold-share trigger reads R's `turn`, the side
  of R's last *announcer*; under contention that is the hot node itself (the arriving H
  winner announces after the waiting cold node and is the victim), so a cold node waiting
  at R is never seen.
- **Many locks, little reuse (L=256): -11 to -16%.** 3-15% of releases claim a slot and
  63-87% of acquisitions climb R. A node acquires a given lock about once per ms, so the
  1 ms lease keeps freeing slots, the 1 ms window keeps re-admitting, lease frees do not
  back off admission, and every claim sets `hot_mode` again. L=16: -2 to -9%.
- Fixes (2026-11-26): count a cold flag set at the hot node's R entry check as cold seen;
  decide eviction from 4 hot acquisitions (at least half saw a cold node); back off
  admission after every free, lease included; default window 100 us.

## Hot-slot subtree after the policy fixes (`g2`, 2026-11-26 10:34)

`results/cxl_20261126_1034/`: same sweep as 08:47 with the fixed policy (commit a1c6627:
window 100 us, lease 250 us, cold share includes a cold flag at R, eviction from 4 hot
acquisitions but postponed to 16 while a slot is free, sticky cap eligibility, join at R,
crowd mark, 4-gap admission streak, clear check at every cold-R acquisition without a hot
node). cf + clwb, 2 reps, 1044 runs, no failures.

**Ratio to g1, min / median / max over 18 cells (08:47 medians in parentheses):**

| subset | g2_k2 / g1 | g2_k4 / g1 |
|---|---|---|
| near2 {0,1} | 0.97 / **1.67** / 2.43 (1.66) | 1.06 / **1.69** / 2.32 (1.74) |
| near4 {0-3} | 0.98 / 1.01 / 1.05 (1.04) | 0.97 / **1.39** / 1.94 (1.39) |
| one {0} | 0.90 / 0.99 / 1.03 | 0.92 / 0.99 / 1.05 |
| far2 | 0.95 / 0.99 / 1.04 | 0.91 / 0.99 / 1.09 |
| far4 | 0.94 / 0.99 / 1.02 | 0.94 / 1.00 / 1.02 |

Every node, ratio to g1 and min/max fairness:

| L | 08:47 ratio | 10:34 ratio | 08:47 fairness | 10:34 fairness (g1) |
|---|---|---|---|---|
| 1 | 0.91-1.02 | 0.97-1.01 | **0.12-0.49** | 0.89-1.00 (0.97-1.00) |
| 16 | 0.91-0.98 | **0.90-0.99** | 0.88-0.96 | 0.89-0.96 (0.87-0.96) |
| 256 | **0.84-0.89** | 0.99-1.00 | 0.86-0.95 | 0.89-0.95 (0.88-0.93) |

- **Fixed:** one-lock fairness (hot path on 0-4% of acquisitions instead of 30-50%) and
  L=256 (R climbed on 0.01% of acquisitions instead of 63-87%; claims 0.0001/acq).
  near2 and near4-at-k4 keep their gains; fairness 1.00 at every subset.
- **near4 with k=2 now stays out** (1.01, was 1.04 median and up to 1.75): the old gain
  came from two of the four nodes holding both slots, at fairness 0.40-0.72.
- **Left: L=16, 0.90 at 32x2** (both modes, both reps; 0.95-0.98 at 16x1/16x3). 9% of
  acquisitions climb R for 0.4% on the hot path; p99 39 -> 74 us. g1's retention counters
  are identical with and without g2, so the cost is the R level. With one slot of k held
  (one hot node per lock), eviction waited for 16 hot samples, about 160 cold acquisitions
  through R per tenure (dev box: 0.6% hot vs 7% cold-via-R). Dev box, 16x1 L=16:
  checking for a stale `hot_mode` 7.5x less often changes nothing (8.35 vs 8.30 M/s);
  evicting at once while a slot is free gives -2.5% instead of -4% (cold-via-R 2.3%), and
  groups still form (6/6 runs for {0,1} k2/k4 and {0-3} k4). Adopted: no postponement
  (design.md §4g).
- Single cells below 0.93: one at 2a 32x2 think 0 (0.90 / 0.92), g1 itself is 1.22x the
  tournament there and varies 1460-1563 between reps; far2 k4 at 2a 16x1 think 0 (0.91).

## Hot-slot subtree, eviction without postponement (`g2`, 2026-11-26 18:43)

`results/cxl_20261126_1843/`: same sweep with commit d11be57 (evict at once while a slot
is free). cf + clwb, 2 reps, 1044 runs, no failures.

**Ratio to g1, median (min) over 18 cells:** near2 k2 1.67 (0.96), k4 **1.71** (1.00);
near4 k2 0.99 (0.95), k4 **1.38** (0.99); one 0.99 (0.94 / 0.96); far4 0.99 (0.93-0.96);
far2 0.99 (**0.77** k2, 0.86 k4). Fairness 1.00 at every subset.

**Every node, ratio to g1 (10:34 in parentheses):** L=1 0.95-1.02 (0.97-1.01); L=16
**0.94-1.01** (0.90-0.99; 32x2 0.94-0.95, was 0.90-0.92); L=256 0.99-1.01 (0.99-1.00).
Fairness 0.88-1.00, as g1. L=16: cold-via-R 2-5% of acquisitions (was 5-9%), hot path
0.2-0.3%, p99 at 32x2 51-62 us (10:34: g1 39 us, g2 67-74 us).

- **The fix worked:** the L=16 loss halved, and the target gains held.
- **far2 at 2a 16x1 think 0** (two far-apart nodes on one lock): bimodal for every variant,
  g1 included (427 vs 576 k/s within one run). Over the three g2 runs (6 reps each), g1
  averages 533 k/s, g2_k2 0.92x, g2_k4 0.90x. g2 is never admitted there (no claim, no R),
  so this is the root-bypass read: with g1's retention each node keeps every level below
  the top and its every acquisition is the top-level handoff, so the third line in the
  top's ordered entry batch weighs more than on the plain tournament where `g2bypass`
  measured it (far2 0.948-1.060). The other far2 cells (think > 0, or T > 1) are
  0.96-1.05.

## g1 / g2 in the KV store (`kvg2`, 2026-12-01 04:41)

`results/cxl_20261201_0441/`: commit e893f80, cf + clwb, -M local, L=1024, workload A,
16x3 and 32x2, 2 reps, 280 runs, no errors. Variants: Lamport, reactive, top16 (16 hottest
stripes on the tournament), every lock on the tournament, each of the last two with g1 and
with g2 (k2, k4). Keys: uniform, Zipf 0.99, Zipf + affinity 0.9 (each node's own
partition), and the same with partitions shared by G nodes (`--share G:adj|far|rand`).

**Baselines (k ops/s, 16x3 / 32x2):** uniform: Lamport 10826 / 13538, top16 0.99 / 0.98 of
it. Zipf without affinity: Lamport collapses (1471 / 557, fairness 0.82 / 0.23); reactive
and top16 ~6.7k / 6.6k. Zipf + affinity: Lamport is best at 16x3 (10998) but collapses at
32x2 (5120, fairness 0.30-0.41 in every affinity layout); there reactive is best (14084
plain, 12343-13139 shared), top16 0.95-1.00 of it.

**Every lock on the tournament: 0.43-0.61x the best baseline** (uniform 5777 / 6003 vs
10826 / 13538). g1 and g2 on all locks give 0.94-1.07x of it and do not close the gap. g1
and g2 only belong on the hot stripes of a per-lock map.

**top16 + g1: 0.98-1.04x top16.** Retention hits 0.32-0.65 per tournament acquisition
with affinity alone and with far / rand sharing, 0.001 with adj sharing (the partner is the
leaf sibling, so level 0 always has a waiter and there is nothing to keep). Uniform and
plain Zipf: 0.98-1.00 (no hits).

**top16 + g2, ratio to top16 (to the best baseline):**

| keys | 16x3 k2 | 16x3 k4 | 32x2 k2 | 32x2 k4 |
|---|---|---|---|---|
| uniform | 0.98 (0.97) | 0.98 (0.97) | 0.99 (0.97) | 1.00 (0.97) |
| zipf | 0.98 (0.98) | 0.98 (0.98) | 0.97 (0.97) | 0.98 (0.98) |
| zipf+aff0.9 | 1.04 (0.98) | 1.01 (0.94) | 1.03 (0.98) | 1.01 (0.96) |
| share2:adj | **1.07** (0.97) | 1.03 (0.94) | **1.10 (1.05)** | 1.06 (1.02) |
| share2:far | 1.05 (0.99) | 1.01 (0.95) | 1.06 (1.00) | 1.03 (0.97) |
| share2:rand | 1.05 (0.97) | 1.01 (0.94) | 1.06 (0.99) | 1.03 (0.96) |
| share4:adj | 0.99 (0.95) | 1.03 (0.98) | 0.99 (0.99) | **1.05 (1.05)** |

- **Admission works where it should:** hot path 0.66-0.91 of tournament acquisitions with
  affinity and share2, 0.40 with share4 at k4, ~0 with share4 at k2 (four contenders do
  not fit two slots), uniform and plain Zipf (cost 1-3%).
- **k must match the sharing group:** k2 is best for share2 and affinity alone, k4 for
  share4. k4 at share2 is 1.01-1.06 (fewer acquisitions on the hot path, 0.62-0.85).
- **Fairness and tail improve with g2 at share2:** fairness 0.92-0.96 vs top16 0.81-0.94
  (32x2 adj 0.95 vs 0.81), lock p99 at adj 9.7 vs 13.6 us (16x3) and 10.8 vs 17.4 us (32x2).
- **Against the best baseline,** g2 wins at 32x2 shared partitions with the matching k
  (adj share2 k2 1.05, share4 k4 1.05, far 1.00) and is 0.97-0.99 elsewhere: Lamport at
  16x3 (low contention per lock, two round trips) and reactive at 32x2 with affinity alone
  (one node per partition) stay ahead.
- On all locks (`tour+g2`), the hot path is at most 0.17 of tournament acquisitions
  (0.08 at share2 16x3, <= 0.02 at 32x2): most of the 1024 locks see too few repeated
  acquisitions to qualify (not separately measured).

## Fixed contender groups and reactive + g1/g2 (`g2grp`, `kvg2`, 2026-12-01 07:51)

`results/cxl_20261201_0751/`: commit 5355c40, cf + clwb, CXL node 2, 2 reps (1 s runs,
0.2 s warmup), no errors. Rep spread: g2grp median 0.9% (max 8%, none above 15%), kvg2
median 0.4% (max 6%).

**g2grp** (1152 runs): `ncl_bench --groups G:layout`, one lock per group (L = N/G, all
groups at once; ring: N overlapping windows of G nodes), 16x3 and 32x2, Phase 1 and 2a
(-K 64), think 0 / 2 us. Variants: Lamport, reactive, tournament, tournament + g1 / g2
(k2, k4), reactive + g1 / g2 (k2, k4). Ratios to reactive (to the best of Lamport,
reactive, tournament), min-max over NT / mode / think:

| groups | g1 | g2 k2 | g2 k4 | hot path (k2 / k4) |
|---|---|---|---|---|
| 1:adj (one node per lock) | 1.02-1.24 (1.01-1.24) | 1.00-1.23 | 1.01-1.23 | 0 |
| 2:adj (leaf siblings) | 0.98-1.02 (0.77-0.96) | **1.58-1.99 (1.44-1.61)**¹ | **1.63-2.24 (1.54-1.74)**¹ | 1.00 / 1.00 (P1) |
| 2:far | **1.48-2.26 (1.27-2.08)**¹ | same as g1 | same as g1 | 0 |
| 2:ring (overlapping) | 1.01-1.11 (0.69-0.98) | **1.42-1.93 (1.15-1.39)** | 1.31-1.81 (1.02-1.30) | 0.19-0.86 / 0.13-0.75 |
| 4:adj | 0.97-1.02 | 0.97-1.01 | **1.27-1.87 (1.26-1.87)**¹ | ~0 / 0.33-1.00 |
| 4:far | 0.97-1.27 (0.97-1.17) | 0.98-1.25 | 0.98-1.24 | 0 |
| 8:adj | 0.98-1.01 | 0.98-1.01 | 0.98-1.02 | 0 |
| all (one lock) | 0.97-1.08 (0.97-1.02) | 0.98-1.05 (0.96-1.00) | 0.97-1.03 (0.93-0.99) | 0.01 |

¹ Excluding 2a think 0, where local handoff (-K 64) hides the global lock: there every
variant is 0.95-1.02 of reactive except at 2:ring (g2 1.31-1.81x, the only layout where
a node contends on several locks and the submutex queues stay short).

- **The design's target case shows up clearly:** a few frequent contenders per lock. When
  they meet low in the tree (adj), g2 gives 1.6-2.2x reactive and 1.4-1.7x the best
  baseline (Lamport there, with fairness down to 0.13). When they meet at the top (far), g1
  alone gives the same gain. With more contenders than slots (4:adj, k2) or 8+
  contenders per lock, nothing changes (0.97-1.02).
- **k4 beats k2 even for pairs** (2:adj P1: 1.87-2.24 vs 1.68-1.99); not investigated.
- **g2's fairness cost is in ring:** 0.62-0.81 (k4 lowest) vs reactive 0.83-0.92; 2:adj
  0.86-0.96 (one cell 0.66: 32x2 P1 think 0, k4).
- **One node per lock (1:adj):** the g1 tournament keeps every level and beats Lamport's
  fast path by 1.2x in Phase 1 and at 2 us think.
- **Reactive + g1 / g2 = tournament + g1 / g2** (ratio 0.95-1.04 in every layout) except at
  1:adj (0.80-0.85): reactive stays in Lamport mode without cross-node contention and so
  misses that 1.2x. Wherever g1/g2 pay, reactive is in tournament mode and gets the gain.

**kvg2** (364 runs; the run of 04:41 plus reactive + g1 / g2): reactive + g1 0.98-1.00 of
reactive. Reactive + g2 matches top16 + g2 where g2 pays: share2:adj k2 1.06 / 1.05 of
reactive (16x3 / 32x2; 32x2: 13071 k ops/s, 1.05 of the best baseline, fairness 0.94 vs
0.81), share4:adj k4 1.03 / 1.05 (1.05 of best at 32x2); elsewhere 0.97-1.01. top16 + g2
repeats the 04:41 run (share2:adj k2 1.08 / 1.10 of top16). At 16x3 Lamport stays the best
baseline under sharing (10346 vs reactive+g2_k2 10177, 0.98).

## Robustness of reactive + g1 + g2 (`robust`, `kvrobust`, 2026-12-01 09:10)

`results/cxl_20261201_0910/`: commit bde27c7, cf + clwb, CXL node 2, 2 reps (1 s runs),
1346 + 414 runs, no errors, KV checks clean. Rep spread median 1.2% / 0.7%; 21 of 673
microbench cells and 7 of 207 KV cells spread more than 10% (max 60%: reactive 32x2 P1 L=16,
1667 vs 3094 k/s; the KV ones are mostly the bakery at L=64). Candidate ("react+g2"):
`-a reactive --react 12:4:64 --retain --hot 4`.

**Microbench, ratio to reactive / to the best other variant** (Lamport, tournament,
reactive, flat bakery, bakery tree K2, tournament + g2 k4), min / median / max:

| part | /reactive | /best |
|---|---|---|
| locks (4x3..32x2, L 1..256, P1 and 2a) | 0.96 / 1.00 / 5.58 | 0.33 / 0.94 / 1.03 |
| t1 (16x1, 32x1, L 1 and 256) | 0.95 / 0.99 / 1.00 | 0.92 / 0.95 / 0.97 |
| subsets far2 / near2 / near4 | 0.96-2.47, median 1.15-1.63 | 0.91-1.05, median 0.99-1.00 |
| subset far4 | 0.97 / 1.01 / 1.48 | 0.94 / 0.98 / 1.01 |
| subset one | 0.95 / 1.01 / 1.06 | 0.75 / 0.82 / 1.01 |

- **Never meaningfully worse than reactive** (min 0.95), and 1.3-2.5x reactive where a few
  nodes share a lock (matching tournament + g2 at 0.91-1.05).
- **Its worst cells are reactive's own:** at 32x2 L=64 reactive and the candidate reach
  only 0.33-0.48 of the tournament (1.8 / 2.7 vs 5.5 / 5.6 M/s, fairness 0.47-0.55).
  Reactive stays in Lamport mode: 78% of acquisitions take the fast path, so contention
  never reaches the switch-up threshold (12 of 16), yet Lamport with 22% slow paths at
  32 nodes costs 2-3x (0.29-0.35 retries per acquisition). Plain reactive also sticks
  there at 32x2 L=16 (2a: 694 vs 4113 k/s; P1 bimodal 1667 / 3094); the candidate does
  not (3876 / 3647). The same at 16x3 L=64 P1: reactive 0.77 of the tournament.
- **Bakery wins at moderate L** (16-64 locks, up to 16 nodes): the candidate is 0.58-0.87
  of it there (16x3 P1 L=64: 4.1 vs 7.1 M/s).
- **One node per lock:** 0.75-0.86 of tournament + g2 (reactive stays in Lamport mode
  without cross-node contention; g1 keeps every level).
- **Open loop** (16x3 2a): same as reactive; lock p99 up to 10% higher at L=1 (e.g.
  500k/s: 73.7 vs 69.6 us), equal at L=256; nothing unserved up to 1.25M (L=1) and 6M
  (L=256), where the tournament saturates.

**KV store** (16x3 and 32x2, workloads A and B, L=64 and 1024): ratio to reactive 0.98-1.14
(one cell 0.84: 32x2 B Zipf L=64, spread 18%); to the best other variant median 0.97 (16x3)
and 0.99 (32x2). Shared partitions (share2:adj): 1.05-1.14x reactive, best of all at 32x2
L=1024 (1.03x top16 + g2). L=1024: 0.98-1.01 of the best everywhere. L=64: the bakery wins
by up to 1.6x (uniform and affinity; the candidate 0.58-0.91), but the bakery is 0.32-0.75 of the best at L=1024.
Open loop (16x3, Zipf, L=1024): same saturation point as reactive and top16 (8M), op
p99 at 6M 258 vs 197 / 205 us.

## Reactive switch-up rule: bit count vs cost-weighted (`reactup`, `kvreactup`, 2026-12-01 22:18)

`results/cxl_20261201_2218/`: commit 1051dc5, cf + clwb, CXL node 2, 2 reps (1 s), 560 +
224 runs, no errors, KV checks clean; rep spread median 1.0% / 0.4% (max 17% / 10%). The
old rule (`12:4:64`: up when >= 12 of the last 16 Lamport acquisitions were contended)
against the cost-weighted one (`cU:D:W`: up when the sum of retries + slow paths over the
last 16 is >= U) at c3, c4, c6 and c4 with dwell 256. Ratios to the best of Lamport and
the tournament (microbench) or of the Lamport map and the 16-hottest map (KV):

| | 12:4:64 | c3 | c4 | c4:4:256 | c6 |
|---|---|---|---|---|---|
| microbench min / median, cells < 0.9 of 40 | 0.17 / 0.98, 5 | 0.56 / 0.98, 8 | 0.57 / 0.98, 8 | 0.55 / 0.98, 8 | 0.61 / 0.98, 6 |
| KV min / median, cells < 0.9 of 16 | 0.83 / 1.00, 2 | 0.53 / 0.88, 10 | 0.62 / 0.90, 8 | 0.48 / 0.87, 10 | 0.73 / 0.95, 5 |

- **The cost rule fixes the target cells:** 32x2 L=16 / 64 go from 0.17-0.47 to 0.97-0.99
  in both modes (fairness 0.42-0.52 -> 0.94-0.97), and 16x3 P1 L=64 from 0.77 to 0.99.
- **It over-promotes cold locks.** At L=256, where Lamport is best by 1.4-1.8x, every cost
  threshold spends most of the time on the tournament (Lamport fast-path share 0.04-0.37
  vs 0.90-0.98) and reaches 0.55-0.70 at 16-32 nodes and 0.72-0.93 at 8 nodes. In the KV
  store uniform L=1024 falls to 0.48-0.83 (16x3: 0.67-0.96), Zipf L=64 to 0.91, affinity
  L=64 to 0.79-0.94. Mode switches rise from 0-34 to 1-13k per run (dwell 256 cuts them 3-4x
  but not the loss: the time on the tournament is the cost, not the switches).
- **Why:** a 16-acquisition window cannot separate the rates that matter. Lamport is best at
  0.11-0.20 retries per acquisition (L=256; 8x3 L=64) and loses 2-5x at 0.22-0.30 (32x2
  L=64, 16x3 P1 L=64): a sum over 16 has mean 2-3 vs 3.5-5 with overlapping noise, and one
  contended acquisition often brings several retries.
- **Exception, KV 32x2 L=64 uniform:** every cost threshold gets 2.06-2.10x the best map
  (5.5M vs 2.7M; old rule 1.19x).
- **Verdict:** no threshold is better than the old rule overall; the default stays
  `12:4:64`. Next: keep the bit-count rule and add the cost trigger over a longer window
  (64-256 acquisitions) with a per-acquisition rate threshold around 0.2-0.25, possibly
  depending on N.

## Reactive rate trigger (`reactup`, `kvreactup`, 2026-12-01 22:48)

`results/cxl_20261201_2248/`: commit 56af6a7, cf + clwb, CXL node 2, 2 reps (1 s), 640 +
256 runs, no errors, KV checks clean; rep spread median 0.9% / 0.7% (7 microbench cells
above 10%). `12:4:64` alone and with the rate trigger `+rA:T[n]` (A = 128 or 256, T =
170-220 per 1000 acquisitions, n = scaled with N).

| | 12:4:64 | +r128:170n | +r128:190n | +r128:220n | +r256:190n | +r128:190 |
|---|---|---|---|---|---|---|
| microbench min / median, cells < 0.9 of 40 | 0.33 / 0.98, 4 | 0.17 / 0.98, 7 | 0.17 / 0.98, 7 | 0.33 / 0.98, 5 | 0.33 / 0.98, 5 | 0.17 / 0.98, 6 |
| KV min / median, cells < 0.9 of 16 | 0.81 / 0.99, 2 | 0.75 / 0.99, 2 | 0.78 / 0.99, 2 | 0.79 / 0.99, 2 | 0.79 / 1.00, 2 | 0.75 / 0.99, 2 |

- **The rate trigger does not fix the target cells.** 32x2 L=64 stays at 0.48 (2a) / 0.33
  (P1) with every setting, although the time on Lamport falls from 79% to 55-69%; 16x3 P1
  L=64 improves only from 0.76 to 0.82-0.87; 32x2 2a L=16 gets worse (0.44 -> 0.17-0.41).
  At 32x2 L=256 it over-promotes (0.80-0.91, Lamport share 0.90 -> 0.64-0.77).
- **The failing cells oscillate.** Every cell where 12:4:64 falls below 0.9 switches modes
  300-1500 times per run (32x2 L=16 / 64, 16x3 P1 L=64); with the rate trigger, 800-1100.
  In tournament mode these locks see few contended acquisitions (at most 4 of 64), so the
  down rule returns them to Lamport after the 64-acquisition dwell, where they collapse
  again until the up rule fires. The cost-rule run (22:18) fixed them because it switched
  back up within a few acquisitions (Lamport share 0.00), not because it measured better.
- **So the down rule is the lever:** tournament-mode contention does not predict how
  Lamport will do at 32 nodes. Next: back off the down switch per lock when a Lamport
  epoch ends quickly in an up switch (double the dwell, reset after a long Lamport epoch),
  with the old up rule. Control: a fixed long dwell (12:4:256).
- Default unchanged (12:4:64).

## Reactive down-switch backoff (`reactup`, `kvreactup`, 2026-12-01 23:43)

`results/cxl_20261201_2343/`: commit f4740e3, cf + clwb, CXL node 2, 2 reps (1 s), 640 +
256 runs, no errors, KV checks clean; rep spread median 0.7% / 0.8% (3 microbench cells
above 10%, all `12:4:64` at 32x2 L=16, which flips between 0.17 and 0.56 of the
tournament). `12:4:64` with the down-switch backoff `+b[K]` (K = 4, 16, 64), against a fixed
long dwell (`12:4:256`) and the backoff combined with the rate trigger.

| | 12:4:64 | 12:4:256 | +b4 | +b16 | +b64 | +r128:220n+b16 |
|---|---|---|---|---|---|---|
| microbench min / median, cells < 0.9 of 40 | 0.33 / 0.98, 5 | 0.33 / 0.98, 2 | 0.33 / 0.98, 2 | 0.33 / 0.98, 2 | 0.33 / 0.98, 2 | 0.66 / 0.98, 4 |
| KV min / median, cells < 0.9 of 16 | 0.83 / 1.00, 2 | 0.79 / 0.99, 2 | 0.82 / 0.99, 2 | 0.82 / 1.00, 2 | 0.81 / 0.99, 3 | 0.78 / 0.99, 2 |

- **The backoff fixes the oscillating cells.** 32x2 L=16 goes from 0.36 (2a) / 0.77 (P1)
  to 0.96-0.99 at every K, with 16-32 switches per run instead of 134-332. 16x3 P1 L=64
  goes from 0.77 to 0.95 (switches 1446 -> 505-528).
- **The fixed dwell does the same.** `12:4:256` matches the backoff in every microbench
  cell (32x2 L=16: 0.97; 16x3 P1 L=64: 0.92). This sweep has no phase changes, so it
  cannot show the backoff's advantage: a lock that does not oscillate keeps the short
  64-acquisition dwell and leaves the tournament soon after it cools.
- **No regressions at K <= 16.** The risk cells hold: 8x3 L=64, where Lamport is best,
  stays at 0.95 in both modes (Lamport share 0.85). KV affinity L=64 is 1.05-1.06 at
  16x3 and 1.00 at 32x2. **K = 64 overshoots:** KV zipf+aff0.9 L=64 falls to 0.94 (16x3)
  and 0.87 (32x2); the tournament share there rises from 0.08-0.14 to 0.33-0.46.
- **32x2 L=64 is not oscillation; the earlier diagnosis (22:48) was wrong for this cell.**
  It stays at 0.48 (2a) / 0.33 (P1) with every backoff setting and with `12:4:256`.
  It switches 250-320 times per run over 64 locks: about 4 switches per lock in 1 s. Each
  lock goes up at the start, comes down once after its dwell, and then stays on Lamport,
  where the bit count rarely reaches 12 of 16. A Lamport-only run of this cell takes the
  fast path on 92% of acquisitions with 0.22 retries per acquisition, yet runs at 0.40x
  (2a) / 0.22x (P1) of the tournament. Every acquisition is slow at 32 nodes, including
  uncontended ones, but few count as contended. Backoff needs an up switch to end the
  Lamport epoch, and that never comes.
- **Rate trigger + backoff** is the only variant that raises 32x2 L=64, to 0.79 / 0.66
  (Lamport share 0.11-0.13). It over-promotes 32x2 L=256, which falls to 0.76-0.77 with
  about 1000 switches per run. The rates are 0.22-0.29 vs 0.16 retries per acquisition,
  too close for any threshold over 128-acquisition windows. Without the backoff (22:48),
  this L=256 loss was 0.80-0.91; with it, wrong promotions are held longer.
- **Verdict:** `+b16` is the candidate default. It matches `12:4:256` here and keeps the
  short dwell for locks that do not oscillate. A sweep with phase changes would separate
  the two. 32x2 L=64 needs a different up signal: retries and contended acquisitions do
  not measure what Lamport costs at 32 nodes. Comparing measured acquisition latency in
  each mode would.

## Reactive latency trigger (`reactup`, `kvreactup`, 2026-12-02 01:28)

`results/cxl_20261202_0128/`: commit 7257bdf, cf + clwb, CXL node 2, 2 reps (1 s), 560 +
224 runs, no errors, KV checks clean. `12:4:64+b16` alone and with the latency trigger
`+tA:F`, which switches up when the mean Lamport slow time per acquisition over a window
of A is >= F% of the lock's tournament acquisition time. In this version the trigger
decides only at the end of each window.

| | +b16 | +t128:50 | +t128:75 | +t128:100 | +t64:75 |
|---|---|---|---|---|---|
| microbench min / median, cells < 0.9 of 40 | 0.33 / 0.98, 2 | 0.52 / 0.97, 4 | 0.46 / 0.97, 2 | 0.45 / 0.97, 2 | 0.70 / 0.97, 3 |
| KV min / median, cells < 0.9 of 16 | 0.82 / 0.99, 2 | 0.80 / 0.99, 2 | 0.81 / 0.99, 2 | 0.81 / 0.99, 2 | 0.80 / 0.99, 2 |

(All variants with `+b16`.)

- **The signal separates the cells.** At 32x2 L=64 the measured Lamport slow time is
  21-43 us per Lamport-mode acquisition against a tournament time of 7.8-8.2 us, 3-5x over
  every threshold. At 32x2 L=256 it is 1.6-1.7 us. At 8x3 L=64, where Lamport is best, it
  is 1.5-1.9 us against a tournament time of 4.4 us (35-43%: F = 50 is too close).
- **It improves 32x2 L=64 only partly:** from 0.48 / 0.33 (2a / P1) to 0.65-0.69 /
  0.45-0.52 at A = 128 and 0.77 / 0.70 at A = 64. The Lamport share falls from 0.54-0.58
  to 0.11-0.27.
- **Why only partly:** the rule decides at the end of a window of A of the node's own
  acquisitions of the lock. At this cell a node takes a given lock ~1000 times per second
  on Lamport, so a window lasts ~0.1 s (A = 128). Every down switch costs that again, so
  the smaller window wins.
- **No losses elsewhere at F >= 75.** At F = 50, 8x3 L=64 drops to 0.87 in both modes
  (Lamport share 0.85 -> 0.23-0.31). At F = 75-100 it stays at 0.94. In the KV store
  the trigger raises 32x2 uniform L=64 from 1.43x to 1.52-1.84x of the best map; every
  other KV cell is within 0.03.
- **Next (implemented after this run):** check the threshold at every acquisition instead
  of at the window's end. The sum only grows within a window, so this takes the same
  decisions, earlier: at ~100 us per retry, a few retries reach the threshold. Sweep:
  `+t64:75`, `+t128:75`, `+t128:100`, `+t256:100`, all with `+b16`.

## Reactive latency trigger, early firing (`reactup`, `kvreactup`, 2026-12-02 02:03)

`results/cxl_20261202_0203/`: commit daca75a, cf + clwb, CXL node 2, 2 reps (1 s), 560 +
224 runs, no errors, KV checks clean; rep spread median 0.7% / 0.6% (one microbench cell
above 10%). The latency trigger now switches as soon as the window's running sum
crosses the threshold. All variants with `+b16`.

| | +b16 | +t64:75 | +t128:75 | +t128:100 | +t256:100 |
|---|---|---|---|---|---|
| microbench min / median, cells < 0.9 of 40 | 0.33 / 0.98, 2 | 0.91 / 0.98, 0 | **0.94 / 0.98, 0** | 0.93 / 0.98, 0 | 0.92 / 0.97, 0 |
| 32x2 L=64, 2a / P1 | 0.47 / 0.33 | 0.97 / 0.98 | 0.97 / 0.97 | 0.96 / 0.93 | 0.95 / 0.92 |
| KV min / median, cells < 0.9 of 16 | 0.80 / 0.99, 2 | 0.80 / 1.00, 2 | 0.81 / 0.99, 2 | 0.79 / 0.99, 2 | 0.81 / 0.99, 2 |

- **32x2 L=64 is fixed.** It reaches 0.92-0.98 of the tournament in both modes, up from
  0.47 / 0.33. The Lamport share falls from 0.58 to 0.01-0.04, mode switches from 275 to
  94-153 per run, and fairness rises from 0.51 to 0.93-0.96. Early firing alone made the
  difference: the end-of-window version (01:28) reached 0.45-0.77.
- **No variant has a cell below 0.9 of the best reference** in the microbench. No earlier
  rule managed that.
- **Lamport cells hold at A >= 128.** 32x2 L=256 is at 0.98-1.04 (Lamport share 0.90).
  8x3 L=64 is at 0.94-0.95. With A = 64, 8x3 L=64 drops to 0.91-0.92 and 32x2 2a L=256
  switches 118 times per run instead of 10-20: a short window is noisier.
- **KV:** 32x2 uniform L=64 rises to 1.99-2.01x of the best map (`+b16` alone: 1.35x),
  with fairness 0.93 (from 0.70). Every other cell is within 0.03 of `+b16`. The two
  cells below 0.9 are the known share2:adj L=64 cells (0.79-0.83), unchanged by every
  switch rule so far.
- **Verdict:** `12:4:64+t128:75+b16` is the best setting (min 0.94 microbench, 0.81 KV,
  no losses against `+b16`). Candidate for the library and sweep default.

## Robustness with the new reactive default (`robust`, `kvrobust`, 2026-12-02 02:46)

`results/cxl_20261202_0246/`: commit a3b06ed, cf + clwb, CXL node 2, 2 reps (1 s), 1346
+ 414 runs, no errors, KV checks clean; rep spread median 1.1% / 2.1% (8 microbench and 9
KV cells above 10%). Same phases as 09:10, with `REACT_BEST` = `12:4:64+t128:75+b16`
for both plain reactive and the candidate ("react+g2": reactive + g1 + g2 k4).
Min / median of react+g2 against the best other variant, this run vs 09:10 (old rule):

| part | /best now | /best 09:10 | /reactive now |
|---|---|---|---|
| microbench, all nodes busy | 0.70 / 0.95 | 0.33 / 0.94 | 0.96 / 0.99 |
| microbench, subsets of nodes | 0.76 / 0.98 | 0.75 / 0.99 | 0.96 / 1.03 (max 2.35) |
| microbench, 1 thread per node | 0.93 / 0.94 | 0.92 / 0.95 | 0.95 / 0.99 |
| KV, 16x3 | 0.69 / 0.95 | 0.67 / 0.97 | 0.96 / 1.00 |
| KV, 32x2 | 0.83 / 0.99 | 0.58 / 0.99 | 0.97 / 1.01 |

- **The switch-rule cells are fixed with g1/g2 on top.** 32x2 L=64 is at 0.97 of the
  tournament in both modes (09:10: 0.33-0.48). 32x2 L=4-16 is at 0.92-0.95. KV 32x2 has
  no cell below 0.83 (09:10: 0.58).
- **g1/g2 keep their gains over reactive:** up to 2.35x where two nodes share a lock
  (near2 / far2, median 1.33-1.43x), 1.16-1.19x in KV 32x2 share2:adj L=64. Against
  plain reactive (now also on the new rule) react+g2 is never below 0.96.
- **Every remaining cell below 0.9 belongs to another lock, not to the switch rule:**
  - The flat bakery at 16-256 locks with up to 16 nodes: react+g2 at 0.70-0.92 in the
    microbench (worst: 16x3 L=64, 0.70; 8x3 L=64, 0.75-0.77), KV 16x3 L=64 at 0.69-0.91.
    At 4x3 and 8x3 the bakery beats Lamport even at L=256 (react+g2 0.86-0.92).
  - One node per lock ("one"): tournament + g2 at 0.76-0.84, as before; reactive stays on
    Lamport when nothing contends.
- **Open loop** is unchanged: react+g2's lock p99 is within ~10% of reactive's at one
  lock and equal at 256; in the KV store 258 vs 201 us p99 at 6M ops/s (near saturation),
  equal below.
- **Verdict:** reactive + g1 + g2 (k4) with `12:4:64+t128:75+b16` stays the default for
  unknown workloads. Next lever: the bakery's regime (moderate lock counts at <= 16 nodes),
  e.g. as a third reactive mode.

## Flat bakery vs bakery trees for multi-host targets (`bkhost`, 2026-12-02 22:25)

`results/cxl_20261202_2225/`: cf + clwb, CXL node 2, 2a (`-K 64`), 2 reps, 504 runs, no
errors; rep spread median 0.1% (max 6%). The CSV records no commit; the sweep phase is
9c9e373, and `ncl_fence_acq` (uncommitted at the time) is presumably not in it. Two
questions from the multi-host discussion: is the flat bakery's latency flat in N when the
device's read bandwidth is not the limit, and how do flat and tree compare on a slower
fabric (injected latency `-L`, charged once per access or batch)?

**Open loop, Poisson, lock p50 / p99 us (median), nothing unserved:**

| N x T, L | rate | flat | K4 | K8 | tournament | Lamport | reactive |
|---|---|---|---|---|---|---|---|
| 16x3, 64 | 0.5M | **2.43** / **6.1** | 4.35 / 9.7 | 4.22 / 9.7 | 5.76 / 13.6 | 2.56 / 8.2 | 2.56 / 8.7 |
| 16x3, 64 | 3M | **2.62** / **12.8** | 4.74 / 23.0 | 4.74 / 23.6 | 7.94 / 37.9 | 2.75 / 28.7 | 2.94 / 34.8 |
| 16x3, 256 | 3M | 2.62 / **10.0** | 4.61 / 19.5 | 4.61 / 20.5 | 6.66 / 34.8 | 2.62 / 12.0 | **2.56** / 12.8 |
| 32x2, 64 | 0.5M | 3.46 / **7.6** | 6.14 / 13.3 | 4.35 / 9.7 | 6.91 / 15.9 | **2.56** / 8.7 | 2.56 / 9.0 |
| 32x2, 64 | 3M | 4.10 / **18.4** | 7.17 / 33.8 | 4.74 / 20.0 | 8.70 / 42.0 | **2.69** / 31.7 | 2.82 / 38.9 |
| 32x2, 256 | 0.5M | 3.33 / 7.2 | 5.89 / 13.3 | 4.35 / 9.2 | 6.91 / 15.4 | **2.43** / **5.9** | 2.43 / 5.9 |
| 32x2, 256 | 3M | 3.84 / 13.3 | 6.66 / 27.6 | 4.61 / 16.4 | 7.68 / 36.9 | **2.62** / **11.3** | 2.69 / 11.8 |

- **16 nodes: as predicted.** The flat bakery's p50 is 2.4-2.6 us at every rate, at or
  below Lamport's, with the lowest p99 of all (half of Lamport's at L=64, 3M).
- **32 nodes: not flat in N.** Its p50 is 3.3-3.5 us already at 0.5M/s, i.e. ~31M line
  reads/s, far below the device's ceiling, so the extra ~1 us is not device bandwidth.
  Likely cause (hypothesis, not measured): one core's outstanding misses. A batch of 31
  lines exceeds the ~16 line-fill buffers of a core, so each of the two batches takes
  about two round trips instead of one. Width is cheap up to ~16 lines per batch per core,
  not without limit.
- Still, at 32x2 below the cap the flat bakery has a lower p50 than K8 (3.5 vs 4.35 us)
  and the lowest p99 at L=64. Lamport has the lowest p50 at 32 nodes and the lowest p99 at
  L=256. Each tree level adds ~1.9 us, as before (K4 at 32 nodes: 3 levels, 5.9-7.2 us).

**Closed loop, injected latency, k acq/s (median); flat / tournament, flat / Lamport:**

| N x T, L | -L | flat | K2 | K4 | tournament | Lamport | flat/tour | flat/Lamport |
|---|---|---|---|---|---|---|---|---|
| 4x3, 16 | 0 | **2678** | 1996 | | 2473 | 1900 | 1.08 | 1.41 |
| 4x3, 16 | 1000 | **1033** | 698 | | 878 | 719 | 1.18 | 1.44 |
| 4x3, 256 | 0 | **3409** | 2174 | | 2682 | 2950 | 1.27 | 1.16 |
| 4x3, 256 | 1000 | **1185** | 738 | | 917 | 986 | 1.29 | 1.20 |
| 4x8, 16 | 0 | 5318 | 4607 | | **5607** | 3138 | 0.95 | 1.69 |
| 4x8, 16 | 1000 | **2386** | 1797 | | 2268 | 1337 | 1.05 | 1.78 |
| 4x8, 256 | 0 | **8087** | 5432 | | 6682 | 7155 | 1.21 | 1.13 |
| 4x8, 256 | 1000 | **3069** | 1939 | | 2411 | 2522 | 1.27 | 1.22 |
| 16x3, 16 | 0 | **4145** | 3263 | 4103 | 4137 | 1507 | 1.00 | 2.75 |
| 16x3, 16 | 1000 | **2035** | 1266 | 1838 | 1648 | 899 | 1.23 | 2.26 |
| 16x3, 256 | 0 | 7854 | 4412 | 7171 | 5644 | **9404** | 1.39 | 0.84 |
| 16x3, 256 | 1000 | **4116** | 1613 | 2798 | 2107 | 3512 | 1.95 | 1.17 |

- **At one lock (L=1) everything but Lamport ties** (cohort passing hides the handoff:
  flat 0.96-0.99 of the tournament, Lamport 0.64-0.92 of flat), at every latency.
- **With 4 nodes (C5022-sized) the flat bakery is the best lock at 16 and 256 locks** at
  every latency: 1.08-1.29x the tournament (4x8 L=16: 0.95-1.05), 1.13-1.78x Lamport,
  1.15-1.61x the K2 tree. Fairness 0.94-1.00.
- **Latency widens its lead, as predicted** (fewer serialized rounds): 16x3 L=256 goes
  from 0.84x Lamport at 0 ns to 1.17x at 1000 ns, and from 1.39x to 1.95x the tournament;
  over the best tree from 1.10x to 1.47x. The trees lose most (K2 at 16x3 L=256: -63%
  from 0 to 1000 ns, flat -48%, Lamport -63%).
- The model's limit: `-L` is a spin before each access by the issuing thread, so it slows
  that thread but not the visibility of its writes to others; contended handoffs are
  modelled only roughly.

**Summary.** For multi-host systems of a few hosts (the C5022: up to 4), the flat bakery
is the lock to use at moderate and many locks, and its advantage grows with fabric
latency; the trees are never better there. At one lock it ties the tournament. At 32
nodes, read width costs latency even below the device's bandwidth ceiling (~1 us at
31-line batches, likely the core's outstanding-miss limit), so Lamport keeps the lowest
p50 there and K8 the best closed-loop throughput (bktree, 2026-11-23). This supports the
bakery as a third reactive mode (or the default) at <= 16 nodes.

## The bakery as reactive's third mode (`react3`, `kvreact3`, 2026-12-02 23:46)

`results/cxl_20261202_2346/`: cf + clwb, CXL node 2, 2 reps (560 microbench runs, 224 KV
runs, 0 KV errors), sweep phases and code at 3e32abb. Rep spread median 0.8% (max 10%;
KV max 26%, only in three fixed-lock baselines at 32x2). Reactive is `REACT_BEST`
(`12:4:64+t128:75+b16`), with and without `+k16` (the bakery as a third mode on locks with
<= 16 participants; inert at 32 nodes), each alone and with `--retain --hot 4` (g2).

**Microbench, k acq/s (median), where the bakery is the best fixed lock:**

| N x T, mode, L | Lamport | tour | bakery | react | react+k | react+k / best | bakery share |
|---|---|---|---|---|---|---|---|
| 4x3, 2a, 16 | 1923 | 2533 | **2774** | 2399 | 2522 | 0.91 | 0.27 |
| 4x3, 2a, 64 | 2728 | 2726 | **3398** | 2708 | 2685 | 0.79 | 0 |
| 4x3, 2a, 256 | 2973 | 2713 | **3513** | 2959 | 2962 | 0.84 | 0 |
| 8x3, 2a, 16 | 1989 | 3282 | **3753** | 3169 | 3236 | 0.86 | 0 |
| 8x3, 2a, 64 | 4399 | 3706 | **5567** | 4151 | 5058 | 0.91 | 0.91 |
| 8x3, P1, 64 | 4183 | 3600 | **5249** | 3938 | 4918 | 0.94 | 0.91 |
| 8x3, 2a, 256 | 5623 | 3831 | **6154** | 5547 | 5558 | 0.90 | 0 |
| 16x3, 2a, 64 | 5136 | 5345 | **7297** | 5244 | 5728 | 0.78 | 0.26 |

- **`+k` is safe and helps a little.** Over all 40 microbench cells, react+k / react is
  0.96-1.25 (median 1.01; the 0.96 is 32x2, where `+k` is inert, i.e. noise), and react+g2+k
  / react+g2 is 0.98-1.24. Against the best fixed lock, the median goes from 0.94 to 0.96
  and the cells below 0.9 from 13 to 9 (min 0.69 to 0.78). KV: +k / without 0.97-1.11
  (median 1.01); at 16x3 Zipf L=64 react+k is the best lock of all (1.03x the top16 map).
- **But it captures little of the bakery's lead.** It works only at 8x3 L=64 (91% of
  acquisitions in bakery mode, 1.22-1.25x react). Elsewhere the bakery wins by 1.06-1.38x
  and react+k reaches 0.78-0.92 of it, for two policy reasons:
  - **Uncontended locks stay on Lamport** (4x3 L=64/256, 8x3 L=256: bakery share 0). The
    ladder enters the bakery only through the up rule. Yet at 4-8 nodes the bakery beats
    uncontended Lamport by 1.08-1.25x (the 4-node bkhost result again); at 16x3 L=256
    Lamport wins (9582 vs 7778).
  - **The bakery leaves on Lamport's rule.** Bakery -> tournament fires when >= 12 of the
    last 16 acquisitions met another node. The bakery is not hurt by meeting others: at
    4x3/8x3 L=16 it beats the tournament contended (1.06-1.14x). So contended locks bounce:
    16x3 L=64 and 4x3 L=16 spend ~27% in bakery mode with 250-400 switches per run, and 8x3
    L=16 never leaves the tournament (it is not cold enough to come down). KV 16x3 uniform
    L=64: 0.86 of the bakery, bakery share 0.30.
- At high contention (L <= 4) the tournament beats the bakery (16x3 L=4: 2414 vs 1647), so
  the bakery does need an exit, just not on the contention bit.
- 32x2 is unchanged by `+k`, as designed; the bakery loses to the tournament there anyway.

Fixes, implemented afterwards (design.md §4f "Policy refinements"; not yet measured on
CXL, sweep phases `react3` / `kvreact3` now run them): `+l` leaves the bakery for the
tournament and back on the geometric mean acquisition time rather than the contention bit,
and `+f` makes the bakery the bottom mode at <= 8 participants. Not model-checked (neither
is `+k`).

## Bakery-mode policy fixes `+l`, `+f` (`react3`, `kvreact3`, 2026-12-03 02:17)

`results/cxl_20261203_0217/`: cf + clwb, CXL node 2, 2 reps (600 microbench runs, 480 KV
runs, 0 KV errors), code at 60aefb5. Rep spread median 0.7% (max 8.3%). REACT_BEST
(`12:4:64+t128:75+b16`) with `+k16`, `+k16+f8`, `+k16+l110`, `+k16+l110+f8`, and react+g2
(4 slots) with `+k+l+f`, at 4x3, 8x3, 16x3 (`+k` is off above 16 nodes).

**Ratio to the best fixed lock, summary over cells:**

| variant | microbench min / median | cells < 0.9 (of 30) | KV min / median | cells < 0.9 (of 24) |
|---|---|---|---|---|
| react | 0.69 / 0.92 | 12 | 0.69 / 0.87 | 14 |
| react+k | 0.75 / 0.94 | 9 | 0.76 / 0.90 | 12 |
| react+k+f | 0.75 / 0.95 | 5 | 0.76 / 0.95 | 3 |
| react+k+l | 0.79 / 0.95 | 4 | 0.81 / 0.91 | 10 |
| **react+k+l+f** | **0.91 / 0.96** | **0** | **0.90 / 0.95** | **0** |
| react+g2 | 0.68 / 0.91 | 12 | 0.69 / 0.87 | 15 |
| react+g2+k+l+f | 0.90 / 0.94 | 0 | 0.92 / 0.95 | 0 |

- **Both fixes work, and they are complementary.** `+f` fixes the cold cells (4x3 L=64/256,
  8x3 L=256: bakery share 0 -> 1.00, one switch per lock; 0.79-0.91 -> 0.91-0.96 of the
  bakery). `+l` fixes the bouncing cells (16x3 L=64: bakery share 0.25 -> 0.99, switches
  ~250 -> ~67, 0.75 -> 0.93-0.95; 8x3 L=16: 0 -> 0.97, 0.85 -> 0.95; 4x3 L=16: 0.89 -> 0.93).
- **Nothing gets worse.** react+k+l+f / react: microbench 0.97-1.35 (median 1.03); KV
  1.00-1.34 (median 1.10). Where the tournament wins (L <= 4) `+l` keeps the tournament
  (bakery share 0-0.09).
- **KV, 4 and 8 nodes** (new cells): the flat bakery is the best fixed lock in 14 of 16;
  react+k+l+f reaches 0.93-0.96 of it (react: 0.75-0.91), and beats every fixed lock at
  8x3 Zipf (1.06-1.15x the 16-hottest map) and 16x3 Zipf L=64 (1.06x).
- **Remaining gap: the reactive wrapper itself.** Cells with 100% of acquisitions in bakery
  mode reach 0.91-0.96 of the fixed bakery: the mode read in the admitting batch, timing
  (two clock reads per acquisition, which the default `+t` trigger already pays), and the
  bookkeeping.
- `+l` still switches often where bakery and tournament tie (16x3 2a L=16: ~1200 switches
  per run, 21% bakery; tournament 4271 vs bakery 4264): harmless (0.96).
- 32 nodes are unaffected by construction (P > 16: no bakery mode, no `+l` timing).

Made the default (library and sweeps, 2026-12-03): `12:4:64+t128:75+b16+k16+l110+f8`. Not
model-checked.

Wrapper overhead trimmed afterwards (commit 795db29, no policy change): the reactive timing
reads the TSC (`ncl_cycles`) instead of `clock_gettime`, and the node-wide fallback EWMAs,
which all of a node's threads write, are updated on every 16th acquisition of a lock only
(their line moved between cores on every acquisition). Dev box, cached-flush, 4x2 L=16,
median of 5, of the fixed bakery: 0.881 -> 0.913 (TSC) -> 0.939 (both); without any timed
rule 0.947. CXL: next section.

## Trimmed reactive wrapper; robustness with the three-mode default (`react3`, `kvreact3`, `robust`, `kvrobust`, 2026-12-03 09:04)

`results/cxl_20261203_0904/`: started 2 minutes after commit 795db29 (the trimmed wrapper;
the CSVs carry no version), cf + clwb, CXL node 2, 2 reps (1 s), 600 + 480 + 1346 + 414
runs, KV checks clean (0 errors); rep spread median 0.7% / 0.6% / 1.3% / 0.6% (1 / 0 / 10 / 6
cells above 10%). `REACT_BEST` = the three-mode default `12:4:64+t128:75+b16+k16+l110+f8`
for plain reactive and for react+g2 (first `robust` run with it; 02:46 had
`12:4:64+t128:75+b16`).

**Wrapper trim (react3 / kvreact3 against 02:17).** Min / median of the default
(react+k+l+f) against the best fixed lock:

| | now | 02:17 |
|---|---|---|
| microbench | 0.91 / 0.97, 0 cells < 0.9 | 0.91 / 0.96, 0 cells |
| microbench, react+g2+k+l+f | 0.92 / 0.96 | 0.90 / 0.94 |
| KV | 0.93 / 0.96 (max 1.17) | 0.90 / 0.95 (max 1.15) |

- **Pure bakery-mode cells** (bakery share >= 0.99, 10 cells at 4-16 nodes, L=64-256): 0.91-0.98
  of the fixed bakery, median 0.95 (02:17: 0.91-0.96, median 0.945). All four 4-node cells
  gained 2-3 points (0.93-0.96); 8x3 2a L=64 and 16x3 2a L=64 lost 2 points, where the
  fixed bakery itself ran 1-3% faster than at 02:17 (run-to-run noise of that size). On CXL an
  acquisition takes ~1-4 us, so the ~50 ns saved per acquisition matters less than on the
  dev box (~0.9 us). The rest of the gap is the `mode` read in the admitting batch, the probes
  in tournament mode and bookkeeping.

**Robustness of the three-mode default (robust / kvrobust against 02:46).** Min / median
against the best other variant:

| part | react+g2 now | react+g2 02:46 | react now | react 02:46 |
|---|---|---|---|---|
| microbench, all nodes busy | 0.90 / 0.96 | 0.70 / 0.95 | | |
| microbench, subsets of nodes | 0.74 / 0.98 | 0.76 / 0.98 | | |
| microbench, 1 thread per node | 0.91 / 0.96 | 0.93 / 0.94 | | |
| microbench, all parts | | | 0.41 / 0.97, 29 cells < 0.9 | 0.42 / 0.94, 44 cells |
| KV, 16x3 | 0.94 / 0.98 | 0.69 / 0.95 | | |
| KV, 32x2 | 0.82 / 0.99 | 0.83 / 0.99 | | |
| KV, all | | | 0.72 / 0.99, 2 cells < 0.9 | 0.66 / 0.98, 6 cells |

- **The bakery regime is closed** for both: react+g2's worst microbench cells at 02:46 (16x3 /
  8x3 / 4x3 L=64, 0.70-0.81 of the bakery) are now >= 0.90; KV 16x3 L=64 went from 0.69-0.91 to
  0.94-0.98, and plain reactive is now the best variant other than react+g2 in 9 of 16 KV 16x3 cells.
- **What remains below 0.9 is g2's territory, unchanged:** for react+g2, one node per lock
  ("one" subsets, the tournament + g2 at 0.74-0.85: reactive stays on Lamport or the bakery when
  nothing contends, while g1 keeps the whole path); for plain reactive, additionally the
  cells where two to four nodes share a lock (near2 / far2 / near4: 0.41-0.53, react+g2 up to
  2.29x) and KV 32x2 share2:adj L=64 (0.72-0.74; react+g2 0.82-0.86 of the tournament + g2).
  32x2 is unaffected by the bakery mode (P > 16).
- **Open loop (KV, Zipf, L=1024):** p99 at 6M ops/s react+g2 160 us, reactive 125, top16 141
  (02:46: 258 / 201 / 209; near saturation, noisy); equal below.
- **Verdict:** the three-mode default holds up in the robustness sweep. reactive + g1 + g2
  (k4) remains the choice where a few nodes share a lock; the plain three-mode reactive lock
  is the library default.


## Skewed and phased access (`skew`, 2026-12-03 20:59)

`results/cxl_20261203_2059/skew.csv`: commit 0146ccb, cf + clwb, CXL node 2, 2 reps (1 s), 768
runs, no errors; rep spread of the dominant node's throughput median 1.7% (22 of 318 cells above
10%, up to 71%: mostly reactive in Phase 1 at one lock, which settles in the bakery or the
tournament mode from run to run). One node at a time is dominant (`ncl_bench --bg-rate`:
it runs closed loop, the other nodes send Poisson background traffic, R req/s in total; part
open: `--skew F` of `-r`); `--phase US:next|far` moves the role. Variants: Lamport, the
tournament, the flat bakery, reactive (the three-mode default), tournament + g2 and react+g2
(k4). Metric: the dominant node's throughput; background lock p99.

**Static dominant node (part dom).** Reactive against the best variant, min / median: 2a 0.79
/ 0.95, Phase 1 0.59 / 0.82 (react+g2: 0.79 / 0.93 and 0.52 / 0.83).

| 16x3, k req/s (bg = background req/s) | Lamport | tour | bakery | react | tour+g2 | react+g2 |
|---|---|---|---|---|---|---|
| 2a, L=1, bg 0 / 100k / 400k | 1564 / 200 / 110 | 1482 / 1329 / 811 | 1640 / 1292 / 631 | 1657 / 1262 / 785 | 1562 / 1247 / 775 | 1658 / 1240 / 761 |
| 2a, L=16, bg 0 / 100k / 400k | 789 / 776 / 695 | 399 / 400 / 386 | 846 / 830 / 802 | 785 / 768 / 677 | 959 / 428 / 382 | 786 / 758 / 673 |
| P1, L=1, bg 0 / 100k / 400k | 260 / 2 / 2 | 127 / 109 / 40 | 296 / 202 / 14 | 249 / 133 / 39 | 312 / 110 / 40 | 258 / 106 / 36 |

- **Lamport collapses under any background traffic at one lock** (2a: 200k -> 110k from 1.56M;
  Phase 1: 2k, background p99 0.7-0.8 s, half to all of the open-loop arrivals unserved). Every
  adaptive lock avoids it.
- **The flat bakery collapses under heavy background in Phase 1** (bg 400k: 14k at 16 nodes,
  6k at 32, background p99 ~0.5 s); the tournament and reactive keep 30-40k.
- **Gap 1, Phase 1, one lock, light background (100k): the flat bakery is 1.5-1.9x reactive**
  (16x3: 202k vs 133k; 32x2: 160k vs 94k), with the same background p99 (19-21 us vs 22-24 us).
  Reactive runs in tournament mode for 72-99.9% of its acquisitions: it climbs Lamport ->
  bakery -> tournament once (Lamport's contended acquisitions take 0.4-1.6 ms) and the +l rule
  does not bring it back to the bakery, although the bakery is 1.8x faster there. At 32 nodes
  the bakery mode is off by design (+k16). The phase part shows the same (P1: 0.54-0.89 of the
  bakery at 16 nodes, 0.57-0.73 at 32). In 2a the tournament leads there instead, and reactive is
  at 0.93-0.97.
- **Gap 2, one dominant node over 16 locks without background: tournament + g2 is 1.2x**
  (16x3 2a 959k vs 785k, 32x2 651k vs 517k; react+g2 = reactive): the known one-node-per-lock
  gap (reactive stays in Lamport or bakery mode, so g1/g2 never engage). With any background
  (100k) tournament + g2 drops to the tournament (428k vs bakery 830k) and reactive is at
  0.88-0.99.
- **Background latency in 2a at one lock** is the cohort cap's cost, as in the `mt` phase:
  p99 92-230 us (bakery 92 us at 100k) against 19-24 us in Phase 1, for every lock but Lamport.

**Moving dominant node (part phase, L=1, background 100k).** Reactive against the best variant,
min / median: 2a 0.88 / 0.98, Phase 1 0.54 / 0.60 (gap 1 above).

- **Adaptation is not the problem.** In 2a the dominant node's throughput over the first
  eighth of a phase, relative to the phase's mean, is 0.91-1.00 for every lock at phases of
  1 ms and longer; reactive and react+g2 are within 0.03 of the fixed tournament. At 100 us
  phases every lock, fixed or adaptive, loses 15-20% of throughput (16x3 2a: tournament 1054-1100k
  against 1252-1291k at longer phases) and runs at 0.4-0.7 in the first eighth: the cost of
  moving the hot spot itself (the new node's first global acquisition, the old node's queued
  local waiters), not of a policy lagging behind. Far moves cost no more than next moves.
- In Phase 1 the first eighth of a 100 us phase runs at 2.1-2.6x the phase mean for every lock
  but Lamport (1.0-1.15 at 1 ms); not explained yet.

**Open loop (16x3, 2a, L=1; dominant share 0.5 / 0.9, static or moving every 1 ms to a far
node).** Nothing is unserved except with Lamport (up to 90%). Dominant lock p99 at 1M req/s,
share 0.9, moving: react+g2 56 us, tournament + g2 61, tournament 250, reactive 377, bakery 465;
static: 34-43 us for all but Lamport. At 500k all but Lamport stay at 14-64 us.

**Summary.** With one dominant node, the reactive default is at 0.95 (2a) of the best lock and
adapts to a moving dominant node as fast as the fixed locks (1 ms phases: no measurable lag).
Two gaps: in Phase 1 at one lock with light background, the flat bakery is up to 1.9x
(reactive settles in tournament mode and +l does not return it to the bakery; at 32 nodes the
bakery mode is off); and a single node cycling over many uncontended locks is 1.2x faster on
tournament + g2 (the known g2 gap). With a moving dominant node in open loop at high load,
react+g2 has the best tail (56 us p99 vs 377 us for plain reactive).

## SPLASH-2x through the interposition library (`apps`, 2026-12-04 22:03)

All nine SPLASH-2x programs (simlarge) run unmodified through `libncl_interpose.so`: every
normal pthread mutex becomes one of our locks, cached-flush + clwb on CXL node 2, all nodes as
thread groups in one process (block thread map, pinned on socket 0). **Lock cost only:** the
lock state follows the non-coherent rules, program data stays coherent and is not written back
or invalidated. Baseline `--real`: real pthread mutexes (coherent futex) with the same thread
placement. Times are `run_s` (after setup), medians of 2 runs (fmm: 7, adding
`results/cxl_20261205_0113`). 4x4, 8x4, 16x2 = nodes x threads per node.

fmm hung in 3 of these runs. The cause was a race in fmm itself, not in the locks:
`RemoveBoxFromGrid` removed a box that another thread had subdivided into a parent since the
caller checked its type, orphaning its children, which then wait forever in `SetColleagues`.
Slower locks widen the window (about 1 in 60 runs at 32 threads; never seen with pthread
mutexes). 600 runs with `--check` / `--check-plain` found no mutual-exclusion violation; the
patch `scripts/parsec_patches/fmm-remove-race.patch` (only remove leaves, under the lock) gave
0 hangs in 300 runs (`results/fmmfix_*`). Splash-3 still has the race. The fmm runs that
completed are valid (the race, once it fires, hangs).

**Run time relative to `--real`, 8x4, Phase 2a** (lock acquisitions/s with real mutexes):

| program | acq/s | Lamport | tournament | bakery | reactive | react+g2 k4 |
|---|---|---|---|---|---|---|
| radiosity | 3.6M | 4.27 | 1.32 | 2.73 | 1.33 | 1.35 |
| raytrace | 3.0M | 6.31 | 2.02 | 3.86 | 1.83 | 1.87 |
| volrend | 3.4M | 1.90 | 1.56 | 1.53 | 1.49 | 1.87 |
| barnes | 5.1M | 1.86 | 1.96 | 1.61 | 1.65 | 1.76 |
| fmm | 1.4M | 1.03 | 1.50 | 1.16 | 1.20 | 1.03 |
| water_nsquared | 1.9M | 1.17 | 1.32 | 1.16 | 1.20 | 1.29 |
| ocean_cp | 0.23M | 1.27 | 1.09 | 1.12 | 1.09 | 1.21 |
| ocean_ncp | 0.13M | 1.13 | 0.98 | 1.02 | 1.00 | 1.09 |
| water_spatial | 15k | 1.01 | 1.00 | 0.99 | 0.99 | 1.04 |

- **Reactive matches the best fixed lock in every program.** Its time against the best of
  Lamport, the tournament and the bakery over all 27 cells: geometric mean 0.985 (2a, range
  0.86-1.10) and 0.98 (Phase 1, 0.87-1.08). The best fixed lock differs by program (tournament:
  radiosity, raytrace, ocean at 8-16 nodes; bakery: barnes, water, volrend at 4-8 nodes;
  Lamport: fmm), so no fixed choice gets this. The cells below 0.9 are fmm and water_spatial
  16x2, with 2 runs each and the most run-to-run spread.
- **Lamport collapses on the hot locks** (raytrace Phase 1: 21-69x, radiosity 8-22x), as in the
  microbenchmarks; the bakery is 1.6-20x on raytrace and 1.6-6.7x on radiosity.
- **Phase 2a pays on the lock-heavy programs:** reactive's Phase 1 time over its 2a time,
  geometric mean 1.24, up to 3.1x (raytrace 16x2: 5.47 vs 2.58 of `--real`; radiosity 2.06 vs
  1.41).
- **The locks still cost a lot where locking is frequent:** reactive 2a is 1.3-2.6x of `--real`
  on radiosity, raytrace, volrend and barnes, the programs with 3-5M acquisitions/s. Where
  locking is rare (ocean, water_spatial) the tournament and reactive are within 0-18% (water_spatial
  16x2: 1.4-1.6x for every lock, 2 noisy runs).
- **react+g2 (k4) loses at 16x2:** raytrace 37.8x vs reactive's 2.58x (2a), ocean_cp 5.5 vs
  1.18, ocean_ncp 4.2 vs 1.12, volrend 4.6 vs 2.05; geometric mean 0.76 of reactive over all
  cells. At 4x4 and 8x4 it is within 0-20% of reactive. Two likely causes, not yet verified:
  g1's sweeper drops kept levels only every ~61 us (nanosleep's default 50 us timer slack), so
  nodes whose threads sit in barriers or condition waits hold levels others wait for; and
  retained acquisitions look uncontended to the reactive rule, so hot locks can fall to Lamport
  mode. g2's own hot subtree keeps nothing between acquisitions.
- **Unpinned (`plain`) differs from `--real` by 0.7-1.85x**, by program (radiosity faster
  unpinned, water slower): the thread placement matters as much as the lock in some programs,
  which is why the baseline is `--real` with the same placement.

## Phase 1 gap with a dominant node: the `+e` re-probe (`domp1`, 2026-12-03 23:47 and 2026-12-05 07:47)

Gap 1 of the skew sweep, isolated: one lock, Phase 1, a dominant node (closed loop) and
Poisson background traffic from the others (0-200k req/s in total), 16x3 and 32x2, 2 s per run,
cf + clwb, 2 reps. Variants: flat bakery, tournament, reactive default
(`12:4:64+t128:75+b16+k16+l110+f8`), with the re-probe `+e8`, and `+k32+e8` (bakery mode up to
32 nodes).

**Cause (first run, `results/cxl_20261203_2347`, without `+e`).** The `+l` rule compares each
mode's geometric-mean acquisition time, and a mode's time is only measured while the lock is in
it. A lock that left the bakery on a bad burst kept a stale bakery time of 70-150 us, against
4.6 us when measured again, and never went back. Without `+l` it flapped and was worse. At
32x2 the bakery mode is off in the default; `+k32` gave 192-199k against 104k at 30k background.

**With `+e8`** (`results/cxl_20261205_0747/domp1.csv`; after 8 `+l` windows that kept the mode,
switch to the other one with its time forgotten; a lost probe doubles the gap, up to 1024).
Dominant node, k acquisitions/s (median of 2):

| NT | bg | bakery | tournament | default | +e8 | +k32+e8 |
|---|---|---|---|---|---|---|
| 16x3 | 0 | **292** | 130 | 247 | 266 | 257 |
| 16x3 | 30k | **272** | 121 | 257 | 249 | 249 |
| 16x3 | 100k | **195** | 112 | 156 | 184 | 189 |
| 16x3 | 200k | 62 | 89 | 89 | **91** | 86 |
| 32x2 | 0 | 223 | 109 | 255 | **269** | 268 |
| 32x2 | 30k | **200** | 105 | 105 | 104 | 197 |
| 32x2 | 100k | **166** | 96 | 94 | 92 | 155 |
| 32x2 | 200k | **88** | 78 | 76 | 74 | 76 |

- **16x3, 100k (the gap):** the default spends 32-44% of acquisitions in tournament mode (156k);
  `+e8` re-probes the bakery 4 times per run, stays there 95% of the time and reaches 184k
  (0.94 of the bakery).
- **32x2, 30k / 100k:** `+e8` alone cannot help (the bakery mode is off at 32 nodes); `+k32+e8`
  reaches 197k / 155k (0.98 / 0.93 of the bakery), 96-99% in bakery mode.
- **200k background, where the bakery is the slower mode** (15-18 us per acquisition against
  8-11 us in the tournament): throughput is unchanged (0.98-1.02 of the tournament), but the
  probes raise the background p99: 59 us against 39 us (16x3, `+e8`), 76 us against 38 us (32x2,
  `+k32+e8`). At 32x2 `+k32+e8` re-probes ~100 times per run and spends 36% in bakery mode: the
  doubling backoff does not keep it away for long. The default never re-probes (0).
- **No background:** reactive is 0.88-0.91 of the bakery at 16x3 and beats it at 32x2 (269 vs
  223k); no re-probes happen.
- Against the best variant per row: default 0.53-0.98, `+e8` 0.52-1.00 (low at 32x2 30k /
  100k), `+k32+e8` 0.86-1.00.

**Status:** `+e8` closes the gap at up to 16 nodes, but in the wide grids (next section) its
per-node probe schedule cost up to 25% where the tournament is best, and `+k32` cost up to 35% at
32 nodes. The re-probe was changed (per-lock gap, short judging window) and needs this phase
and the wide grids again. Not model-checked.


## Wide grids with the `+e8` re-probe (`robust`, `kvrobust`, 2026-12-05 08:12 and 18:56)

`results/cxl_20261205_0812/` (`REACT_BEST=12:4:64+t128:75+b16+k32+l110+e8+f8`) and
`results/cxl_20261205_1856/` (`...+k16+l110+e8+f8`): cf + clwb, CXL node 2, 2 reps (1 s), 1346 +
414 runs each (plus `react3` / `kvreact3`, which do not use `REACT_BEST`), KV checks clean (0
errors). Compared with 2026-12-03 09:04 (the default `+k16+l110+f8`). The fixed locks reproduce:
the best fixed lock per cell is at a median of 1.00 (0.92-1.01) of 09:04, so the differences
are the policy's. Metric: plain reactive against the best fixed lock (Lamport, tournament, flat
bakery, bakery tree), min / median:

| | default (09:04) | +k16+e8 | +k32+e8 |
|---|---|---|---|
| microbench, all cells | 0.69 / 0.99, 4 cells < 0.9 | 0.72 / 0.98, 9 cells | 0.67 / 0.98, 19 cells |
| microbench, all nodes busy, 16x3 | 0.95 / 0.98 | 0.72 / 0.94 | 0.71 / 0.92 |
| microbench, all nodes busy, 32x2 | 0.95 / 0.98 | 0.95 / 0.98 | 0.67 / 0.82 |
| KV 16x3 | 0.92 / 1.00 | 0.78 / 0.95 | 0.78 / 0.95 |
| KV 32x2 | 0.79 / 1.01 | 0.80 / 1.01 | 0.65 / 1.01 |

- **`+e8` loses where the tournament is clearly best** (all nodes busy, 1-4 locks; KV Zipf at
  16x3, whose hot stripes run as tournament locks). Reactive throughput against the default:
  16x3 P1 L=4 1180k vs 1566k (0.75), 8x3 P1 L=4 0.83, 16x3 2a L=4 0.91, 16x3 P1 L=1 0.92; KV
  16x3 Zipf (A and B, L=64 and 1024) 0.76-0.79. The default runs these locks in bakery mode for
  0.1-1.2% of acquisitions, `+e8` for 8-12%, and the bakery is up to 4x slower there (16x3 P1
  L=4: 61 us vs 14 us per acquisition).
- **Cause: the probe schedule was per node, the mode is per lock.** Each node kept its own
  window count and gap for the lock, and a lost probe doubled only the prober's gap, so 16 nodes
  each probed at G = 8; every probe held the whole lock in the slow mode for the prober's full
  64-acquisition window (~1000 lock acquisitions at 16 contending nodes). 16x3 P1 L=4: 135
  probes per run (1 s runs give each node ~240 windows per lock, so no node's backoff got far).
- **`+k32` (bakery mode at 32 nodes):** all-busy 32x2 cells 0.67-0.85 and KV 32x2 Zipf L=1024
  0.65-0.68 (bakery share 10-27%; the flat bakery is bandwidth-bound there). It wins at 32x2
  near2 (2 of 32 nodes on 1 lock): 1.6-1.9x the best fixed lock (512k vs the tournament's
  225k, P1 and 2a): the bakery suits few active nodes even when N is large, which points to
  limiting the bakery mode on active nodes instead of N. `+k32` was not run without `+e8`, so
  the two costs are not separated.
- **react+g2** (also `REACT_BEST`) shows the same: against the best other variant, min /
  median and cells below 0.9: 0.69 / 0.96, 15 cells (`+k16+e8`) and 0.66 / 0.95, 31 cells
  (`+k32+e8`) against 0.74 / 0.97, 7 cells at 09:04 (microbench).

**Change (after these runs, not yet measured on CXL).**
- The re-probe gap is per lock: its exponent is word 1 of the lock's `mode` line, written only
  by the holder (a probe's judge). A node re-reads it when its own count of kept windows
  reaches its last view of the gap, and every mode change resets all nodes' counts, so the lock
  probes about once per gap of the busiest node's windows.
- A probe is judged on its first 16 acquisitions instead of a full 64-acquisition window, and
  a probe that another node ends first (by switching back) also counts as lost. The CSV column
  `react_l_lost` counts lost probes.
- Dev box (cached-flush, 8x1 P1, 2 s; not CXL): with `+e8` the bakery share of
  tournament-best locks is 0.06% (L=1) and 0.36% (L=4), against 0.02% for the default; 60 of 67
  probes lost.
- Next: `domp1` (does it still close the gap?) and `robust` / `kvrobust` with
  `REACT_BEST=12:4:64+t128:75+b16+k16+l110+e8+f8`. The default stays `+k16+l110+f8`. Not
  model-checked.


## The per-lock re-probe (`domp1`, `robust`, `kvrobust`, 2026-12-05 20:24 and 20:28)

`results/cxl_20261205_2024/domp1.csv` and `results/cxl_20261205_2028/` (`robust`, `kvrobust`),
commit 7ef7bc4 (per-lock gap, probe judged on 16 acquisitions), run one after the other; cf +
clwb, CXL node 2, 2 reps, no errors, KV checks clean. `REACT_BEST=12:4:64+t128:75+b16+k16+l110+e8+f8`.
The fixed locks reproduce (best fixed lock per cell at a median of 1.00 of 09:04; 0.90-1.08).

**Wide grids: the probe cost is gone in closed loop.** Plain reactive against the best fixed
lock, min / median (cells below 0.9):

| | default (09:04) | +e8, per node (18:56) | +e8, per lock (20:28) |
|---|---|---|---|
| microbench | 0.69 / 0.99 (4) | 0.72 / 0.98 (9) | 0.72 / 0.99 (3) |
| KV 16x3 | 0.92 / 1.00 | 0.78 / 0.95 | 0.91 / 1.00 |
| KV 32x2 | 0.79 / 1.01 | 0.80 / 1.01 | 0.78 / 0.99 |
| react+g2 (microbench) vs best other | 0.74 / 0.97 (7) | 0.69 / 0.96 (15) | 0.74 / 0.96 |

- The cells that lost 17-25% are back: 16x3 P1 L=4 1542k (default 1566k), 8x3 P1 L=4 1412k
  (1487k), KV 16x3 Zipf 0.97-1.00 of the default. Tournament-best locks now spend 0.3-1.3% of
  acquisitions in the bakery (per node: 8-12%), with 5-8 probes per lock per 1 s run, all lost.
- Against the default per cell: microbench 0.87-1.13, median 1.00; the lowest cells (16x3 2a
  far2/far4, 32x2 near2) are where the fixed locks also moved 4-10% between the runs. The
  cells below 0.9 are the default's (32x2 near2, g2's territory).

**Open loop (KV, Zipf, 1024 locks): the probes still cost tail latency near saturation.**
Reactive op p99: 4M ops/s 121 us (default 37; per node 2228), 6M 836 us (default 125; per node
94 ms, 9% unserved), 8M saturated for all. Below 2M the same (11 us at 1M; 31 vs 17 at 2M).
Mode switches per run at 4M: 87-98 against 31-35.

**domp1 (one lock, Phase 1, dominant node, k acquisitions/s of the dominant node):**

| NT | bg | bakery | tournament | default | +e8 | +k32+e8 |
|---|---|---|---|---|---|---|
| 16x3 | 30k | 267 | 124 | 253 | 253 | 256 |
| 16x3 | 100k | 192 | 112 | 150 | 188 | 183 |
| 16x3 | 200k | 86 | 89 | 89 | 88 | 89 |
| 32x2 | 30k | 203 | 106 | 103 | 105 | 193 |
| 32x2 | 100k | 160 | 95 | 94 | 95 | 155 |
| 32x2 | 200k | 87 | 76 | 76 | 73 | 76 |

- The gap stays closed: 16x3 100k at 188k (0.98 of the bakery; one default rep stayed in
  tournament mode at 109k, the other reached 192k), with 5 probes per run.
- **200k background, where the bakery is the slower mode:** 87-150 probes per run (37-54
  lost), 15-20% of acquisitions in the bakery, background p99 92 us against the default's 39
  (16x3; `+k32+e8` 80 us at 16x3, 72 us at 32x2 against 39). Most probes passed the
  16-acquisition window by chance, reset the gap to 8, and `+l` switched back to the
  tournament a window later (151-224 such switches per run).

**Change (after these runs, not yet measured on CXL).** A probe that passes its short window
must also keep the mode through the next full window to count as won; a won probe halves the
gap instead of resetting it to G. Dev box (8x1 P1, not CXL): all 11 / 36 probes lost, bakery
share 0.06% / 0.16%. Next: `domp1` and `kvrobust` (its open-loop part) again; `+e8` becomes the
default if the 200k tail and the KV open-loop p99 come back to the default's. Not model-checked.

## The confirming window (`domp1`, `kvrobust`, 2026-12-05 22:22 and 22:25)

`results/cxl_20261205_2222/domp1.csv` and `results/cxl_20261205_2225/kvrobust.csv`, commit
b3ea911 (a probe also has to keep the mode through the full window after its short one; a won
probe halves the gap). cf + clwb, CXL node 2, 2 reps, no errors, KV checks clean.
`REACT_BEST=12:4:64+t128:75+b16+k16+l110+e8+f8` for `kvrobust`. The fixed locks reproduce
(best fixed lock per KV cell at a median of 1.00 of 20:28).

**domp1: the 200k tail is close to the default now.** Dominant node k acquisitions/s, with the
background lock p99 (us) at 200k:

| NT | bg | bakery | tournament | default | +e8 | +k32+e8 |
|---|---|---|---|---|---|---|
| 16x3 | 30k | 275 | 125 | 259 | 254 | 254 |
| 16x3 | 100k | 194 | 110 | 130 | 184 | 185 |
| 16x3 | 200k | 76 | 90 | 92 | 89 | 90 |
| 32x2 | 30k | 205 | 105 | 103 | 104 | 195 |
| 32x2 | 100k | 164 | 96 | 95 | 94 | 156 |
| 32x2 | 200k | 85 | 77 | 74 | 73 | 75 |
| 16x3 | 200k, bg p99 | 2048 | 37 | 38 | 45 | 51 |
| 32x2 | 200k, bg p99 | 100 | 38 | 41 | 41 | 48 |

- 16x3 200k: 25 probes per run (12-15 lost) against 87-150 (37-54) at 20:24; bakery share
  4-5% against 15-20%; switches 84-112 against 305-450. Background p99 45 us (20:24: 92;
  default 38), dominant p99 67 us (82; default 62).
- 16x3 100k keeps the gap closed (184k, 0.95 of the bakery; the default at 130k: one rep
  stayed in tournament mode, the other spent 53% of its acquisitions in the bakery). 4-6 probes per run, 3-5 lost: the bakery is the right mode and
  the probes are of the tournament.
- `+k32+e8` at 16x3 200k varies between reps (15 and 51 probes, bakery share 2% and 15%,
  background p99 39 and 63 us).

**KV closed loop: unchanged.** Plain reactive against the best fixed map: 16x3 0.94 / 1.00,
32x2 0.88 / 0.99 (one cell below 0.9, 32x2 A Zipf L=64, as in the default); against 20:28 per
cell 0.96-1.05, median 1.00.

**KV open loop: the tail is not fixed.** Reactive lock p99 (us), Zipf 0.99, 1024 locks, 16x3:

| ops/s | default (09:04) | 20:28 | 22:25 | 16-hottest map |
|---|---|---|---|---|
| 1M | 9 | 9 | 9 | 12 |
| 2M | 15 | 29 | 17 | 16 |
| 4M | 35 | 117 | 102 | 36 |
| 6M | 121 | 836 | 737 | 143 |

Mode switches per run at 4M: 87-94 (default 31-35); bakery share 10% against 6-9%, tournament
share 10% against 11-14%, the same as at 20:28 (87-98 switches). The shares suggest that,
unlike in `domp1`, the probes into the bakery pass the geometric-mean test on the hot stripes
and keep the mode for a while before `+l` switches back. The extra bakery time costs tail
latency, not throughput: `+l` compares geometric-mean acquisition times, not queueing tails.
This is inferred, not counted: `ncl_kv` does not report probes yet (`react_l_reprobes`,
`react_l_lost`). `+e8` stays out of the default.

## PARSEC through the interposition library: does g2 help? (`apps`, 2026-12-06 01:13)

`results/cxl_20261206_0113/apps.csv`: fluidanimate, streamcluster, dedup, bodytrack, vips and
ferret, simlarge, 4x4, 8x4, 16x2, Phase 1 and 2a, 2 reps, cf + clwb, lock state on CXL node 2,
committed sweep (b3ea911: Lamport, tournament, bakery, reactive default, react+g2 k4). Lock
cost only, as for SPLASH-2x. fluidanimate at 32 threads failed every run (40): it locks 132086
mutexes there, over the pool of 131072; `APPS_POOL` is now 262144. Lock acquisitions/s: 3.5M
fluidanimate, 0.3-0.5M streamcluster, 0.1-0.2M bodytrack, dedup, vips, 11k ferret. Most runs
take 0.13-1.6 s (fluidanimate 4-5 s, streamcluster 1.3-9 s), so cells within ~10% are noise.

**react+g2 against plain reactive (reactive's time / react+g2's; < 1 = g2 slower):**

| program | 4x4 2a | 4x4 P1 | 8x4 2a | 8x4 P1 | 16x2 2a | 16x2 P1 |
|---|---|---|---|---|---|---|
| fluidanimate | 1.01 | 0.99 | - | - | - | - |
| streamcluster | 0.90 | 0.99 | 0.99 | 1.06 | 0.57 | 0.57 |
| bodytrack | 0.98 | 1.00 | 0.90 | 0.98 | 0.30 | 0.24 |
| vips | 0.75 | 0.98 | 0.96 | 0.91 | 0.80 | 0.11 |
| dedup | 0.96 | 1.03 | 0.98 | 0.92 | 0.91 | 0.92 |
| ferret | 1.00 | 0.94 | 1.00 | 1.06 | 0.92 | 0.91 |

- **g2 does not pay in any program**, as in SPLASH-2x: at 4x4 and 8x4 it is within run-to-run
  noise of plain reactive (0.90-1.06, one 0.75), never clearly faster.
- **At 16x2 it loses badly**, consistently in both reps: bodytrack 3.3-4.2x (0.51-0.71 s vs
  0.14-0.18), streamcluster 1.75x (4.7-5.1 s vs 2.8), vips Phase 1 8-13x (1.7-2.4 s vs
  0.19-0.25). With g2, reactive at 16x2 spends 63% of its acquisitions in Lamport mode
  against 51% without (median over programs), which fits the suspicion from SPLASH-2x that
  retained acquisitions look uncontended to the reactive rule. But on the dev box (4x2,
  cached-flush, not CXL) g1 alone already slows the plain tournament (fluidanimate 0.53 vs 0.33
  s, streamcluster 0.15 vs 0.12, independent of `--retain-lease` 0 / 50 us / 1 ms), so g1's
  retention costs on its own too.
- **Plain reactive** is 0.81-1.20 of the best fixed lock (median about 0.96); the best fixed lock is
  the tournament (bodytrack, streamcluster), the bakery (dedup, fluidanimate at 4x4) or either
  (vips, ferret). Lamport collapses on streamcluster (7-33x of `--real`).
- **Locking cost:** fluidanimate 6x and streamcluster 2-3x of `--real` with the best lock; the
  others 0.8-1.5x.

Next: `tour+g1` and `tour+g2` (sweep variants added after this run, with the interposer now
accepting `--retain-*` / `--hot-*`) separate g1's cost from the reactive interaction.

## PARSEC: g1 and g2 separated (`apps`, 2026-12-06 02:12)

`results/cxl_20261206_0212/apps.csv`, commit 1b4ef65: fluidanimate, streamcluster, bodytrack,
vips, simlarge, 4x4, 8x4, 16x2, Phase 1 and 2a, 2 reps, cf + clwb, CXL node 2, no failures
(fluidanimate at 32 threads now runs, pool 262144). Variants: tournament, tournament + g1
(`--retain`), tournament + g2 (`--retain --hot 4`), reactive default, react+g2.

**Time without / time with (> 1 = g1 or g2 faster), 16x2:**

| program | tour:g1 2a | tour:g1 P1 | tour:g2 2a | tour:g2 P1 | react:g2 2a | react:g2 P1 |
|---|---|---|---|---|---|---|
| fluidanimate | 1.69 | 1.80 | 1.60 | 1.58 | 0.91 | 0.91 |
| streamcluster | 0.97 | 0.99 | 0.29 | 0.28 | 0.31 | 0.28 |
| bodytrack | 0.70 | 0.72 | 0.14 | 0.09 | 0.12 | 0.11 |
| vips | 0.64 | 0.47 | 0.50 | 0.04 | 0.66 | 0.06 |

- **The 16-node losses come from g2's hot subtree, not from g1 or from reactive.** Tournament
  + g1 is as fast as the tournament on streamcluster (2.7-2.8 s) and costs 1.4x on bodytrack;
  adding g2's hot slots makes it 3.4x (streamcluster 9.1-9.7 s) to 10x (bodytrack 1.1-1.4 s),
  the same as react+g2. Both reps agree in every cell. This rules out the two causes suspected
  from SPLASH-2x (the sweeper's drop latency, and retained acquisitions pushing reactive to
  Lamport): tournament + g2 has no reactive rule and loses as much. Not yet known what in g2
  does it (slot holders idle in barriers / condition waits keeping `hot_mode` set is a guess);
  the interposer's report has no g2 counters yet.
- **g1 pays where PARSEC has the pattern it targets:** fluidanimate (3.5M acquisitions/s over
  ~54-132k cell locks, each shared by neighbouring partitions) is 1.3-1.8x faster on the
  tournament with g1 at every size (16x2: 4.4-4.9 s vs 7.9). But reactive is already about as fast
  (3.5-3.9 s, within 5% of tournament + g1 at 4x4 and faster elsewhere; its Lamport and bakery modes suit these lightly shared locks), and
  react+g2 is 0.91-1.02 of it. g1 costs on vips (0.47-0.64 at 16x2, 0.67-0.93 at 8x4) and bodytrack at 16x2.
- **At 4x4 and 8x4** g2 on reactive is within noise (0.82-1.13), as before.

So, in applications: g1 helps the plain tournament on fluidanimate but nothing beyond what
reactive already gets; g2 helps nowhere and breaks at 16 nodes.

## PARSEC: reactive with g1 (`apps`, 2026-12-06 04:50)

`results/cxl_20261206_0450/apps.csv`, commit 172db3c, same setup as 02:12 (fluidanimate,
streamcluster, bodytrack, vips, simlarge, 4x4, 8x4, 16x2, Phase 1 and 2a, 2 reps, no failures).
Variants: tournament, tournament + g1, reactive, react+g1 (`--retain`, no hot slots), react+g2.
The repeated cells reproduce 02:12 (react+g2 at 16x2: streamcluster 9.1-9.4 s, bodytrack
1.2-1.7 s; tournament + g1 on fluidanimate 1.6-1.8x the tournament at 16x2).

**react+g1 against reactive (reactive's time / react+g1's):** fluidanimate 0.95-1.01,
streamcluster 0.96-1.10, bodytrack 0.75-1.02 (0.75-0.90 at 16x2 and 8x4), vips 0.83-1.07. g1
gains nothing on reactive and costs on bodytrack and vips, as it does on the tournament.

**Why g1 does not carry over on fluidanimate:** reactive never puts its locks in tournament
mode, where g1 acts. At 4x4 and 8x4, 99.4% of acquisitions are in the bakery (one switch per
lock: `+f8` makes the bakery the bottom mode at <= 8 nodes); at 16x2, 100% Lamport. Those modes
already give the 1.3-2.1x over the tournament that g1 gives (reactive 3.6-4.1 s, tournament + g1
3.6-4.9 s, tournament 5.2-7.8 s). Streamcluster runs 99.8-100% in tournament mode, and there g1
is neutral, as on the plain tournament (0.96-1.10).

**Conclusion for applications (SPLASH-2x and PARSEC):** neither g1 nor g2 improves on plain
reactive in any program; g2 breaks at 16 nodes, g1 makes bodytrack and vips up to 1.33x slower.

**Default changed (2026-12-06): plain reactive (`REACT_BEST`), not react+g2.** The sweep
summaries (`robust`, `kvrobust`, `skew`) now rate plain reactive against the best other variant
and against react+g2, which stays as a reference. g1 and g2 remain options for the
microbenchmark's few-contender pattern.

## The re-probe's margin (`kvprobe`, `domp1`, 2026-12-06 05:58 and 06:12)

`results/cxl_20261206_0558` and `results/cxl_20261206_0612` (`kvprobe`, `domp1`), commit a105c2a,
cf + clwb, CXL node 2, 2 reps each, no errors. Reactive default against `+e8`, `+e8:90` and (06:12)
`+e8:80`: with `:M` a probe is lost unless the probed mode's geometric-mean time is below M% of
the old mode's. `ncl_kv` now reports the probe counters.

**KV open loop (16x3, Zipf 0.99, 1024 locks): the probes lose, and the margin does not help.**

| ops/s | default | +e8 | +e8:90 | +e8:80 |
|---|---|---|---|---|
| lock p99 at 4M, us | 36-37 | 111-127 | 96-125 | 98 |
| lock p99 at 6M, us | 139-143 | 737-918 | 786-819 | 754 |
| probes / lost per run at 4M | 0 / 0 | 23-26 / 20 | 22-24 / 20-22 | 20 / 19 |
| mode switches per run at 4M | 32-36 | 80-88 | 84-90 | 77 |

The guess from 22:25 was wrong: the probes into the bakery do not win on the hot stripes;
19-22 of 20-27 per run are lost. Each one still costs: the hottest stripe carries 7.9% of the
operations (about 316k/s at 4M), a probe holds it in the bakery until the prober has made 16
acquisitions of its own (with 16 nodes, roughly 16 x 16 global ones, each with local handoffs),
and the `+l` switches that follow go up from 0-3 to 13-19 each way. In open loop the backlog
built up in that time shows in the p99. A margin only changes how a probe is judged, not how
long the lock spends in the probed mode.

**domp1: the margin does help there.** 16x3 at 200k background: 8-15 probes per run with
`:90` / `:80` against 32-60 with `+e8`, background p99 41-44 us against 55-61 (default 37-39).
16x3 at 100k keeps the gap closed (180-190k against the default's 110-115k, bakery 201k).

So `+e` stays out of the default: it fixes one lock with light background but costs 3-6x p99
near saturation in the KV store, and the margin does not change that. A probe would have to end
sooner in global terms (e.g. every node judging the probed mode on its first 16 acquisitions,
with a probe flag in the lock's `mode` line), or not start on heavily loaded locks; neither is
tried. Not model-checked.

## PARSEC and SPLASH-2x with keep (`apps`, 2026-12-06 07:22)

`results/cxl_20261206_0722` (`apps`), commit 2639459, cf + clwb, CXL node 2, 2a, simlarge, 2 reps,
384 runs, all exit 0. Reactive, the tournament and the flat bakery, each with and without `--keep`
(design §3.6: poll 5 us, lease 200 us).

**Keep's gain (time without / time with, > 1 = keep faster):**

| app | react 4x4 / 8x4 / 16x2 | tour | bakery |
|---|---|---|---|
| fluidanimate | 2.91 / 2.65 / 2.85 | 3.49-3.52 | 2.69-3.03 |
| barnes | 1.21 / 1.16 / 1.21 | 1.27-1.38 | 1.14-1.23 |
| radiosity | 1.10 / 1.12 / 1.05 | 0.93-1.11 | 1.44-2.34 |
| volrend | 1.07 / 0.98 / 0.97 | 1.10-1.12 | 0.99-1.07 |
| vips | 1.02 / 1.13 / 0.88 | 1.08-1.10 | 0.98-1.04 |
| bodytrack | 1.04 / 0.96 / 0.94 | 0.77-1.01 | 0.89-1.08 |
| streamcluster | 0.98 / 0.94 / 0.99 | 0.96-1.03 | 0.93-0.99 |
| raytrace | **0.65 / 0.61 / 0.68** | 0.67-0.87 | 1.11-1.18 |

- fluidanimate: global acquisitions 14-23M -> 2.2-3.6M per run (84-85% of acquisitions are
  kept hits). Reactive+keep is 1.9-2.3x real mutexes, against 5.0-6.6x before. 99% of the runs
  end by the lease (1.3% by a request), so a longer lease may save more.
- barnes: 1.07-1.10M -> 0.44-0.50M global acquisitions, 52% hits.
- streamcluster and bodytrack: no reuse to keep (hit fraction 0-0.3%); the backoff holds the
  loss to 0.94-0.99.
- **raytrace loses 1.5x**, although its global acquisitions fall from 174k to 49k (4x4). Its
  locks already hand off locally 82% of the time, and a hot shared lock serializes the nodes:
  ~27k request-revoked runs per run plus ~9k forced ones (the lock busy when the sweeper came)
  each make the requesting node wait for the keeper's sweeper (poll 5 us), and with the lock
  serial the wait adds directly to run time (~9 us per request-ended run, net). The runs average
  ~16 hits, so the backoff (< 8 hits) never engages. Not yet confirmed by a measurement of the
  wait itself.

The best variant per cell is now a `+keep` one in 17 of 24 cells (bakery+keep in 12).
reactive+keep against the best: 0.81-1.04 outside raytrace (0.68-0.81). Keep stays an option,
not the default, until the request wait is fixed. Not model-checked.

## Keep's poll and lease (`apps`, 2026-12-06 09:41 and 09:47)

`results/cxl_20261206_0941` (`--keep-poll 1`) and `results/cxl_20261206_0947` (`--keep-lease 1000`),
commit 53a26f0, cf + clwb, CXL node 2, 2a, simlarge, 2 reps, raytrace, fluidanimate and radiosity,
reactive with and without keep, 72 runs each, all exit 0. Run time after setup (`run_s`).

**Keep's gain (reactive's time / reactive+keep's, 4x4 / 8x4 / 16x2):**

| app | poll 5, lease 200 (07:22) | poll 1 | lease 1000 |
|---|---|---|---|
| raytrace | 0.65 / 0.61 / 0.68 | **1.10 / 1.11 / 1.04** | 0.67 / 0.66 / 0.70 |
| fluidanimate | 2.91 / 2.65 / 2.85 | 2.77 / 2.56 / 2.66 | 1.88 / 1.68 / 2.42 |
| radiosity | 1.10 / 1.12 / 1.05 | 1.24 / 1.18 / 1.21 | 1.17 / 1.20 / 1.18 |

- **A 1 us poll fixes raytrace** and helps radiosity; fluidanimate is within noise. The counters
  show how: with the faster poll, raytrace's kept hits fall from 55-57% of acquisitions (4-8 nodes) to 4-6%
  and its request-ended runs from ~27k to 1.5-3.3k per run. A request is now seen before many local
  acquisitions pile up, so the runs it ends are short (< 8 hits) and the backoff stops keeping
  that lock. At poll 5 the ~16 hits per run were largely acquisitions made while the requesting
  node waited for the sweeper: they kept the backoff from engaging and cost the requester.
  The sweeper's CPU use at a 1 us poll was not measured.
- **A 1 ms lease hurts fluidanimate** (hits 84% -> 57-64% at 4-8 nodes, global acquisitions
  2.2M -> 6.0M at 4x4): probably the kept set (256 locks per node) fills, so later runs on other
  locks cannot keep (`keep_full`, not in the apps CSV). The 200 us lease stays.

Not model-checked.

**Default changed (2026-12-06): `--keep-poll 1`.** The apps CSV now also has `keep_skips` and
`keep_full`. Sweeper CPU on the dev box (ncl_bench 4x2, 2 s, cf): poll 1 used ~1.9 core-seconds
more than poll 5 over the 4 sweepers, about 0.23 of a core each; not measured on CXL.

## All eight programs with the 1 us keep poll (`apps`, 2026-12-06 10:28)

`results/cxl_20261206_1028` (`apps`), commit 9dfd92a (`--keep-poll 1` default), cf + clwb, CXL
node 2, 2a, simlarge, 2 reps, 384 runs, all exit 0. Same cells as 07:22.

**Keep's gain on reactive (time without / with, 16x2 / 4x4 / 8x4), poll 5 (07:22) -> poll 1:**

| app | poll 5 | poll 1 |
|---|---|---|
| fluidanimate | 2.85 / 2.91 / 2.65 | 2.61 / 2.91 / 2.34 |
| barnes | 1.21 / 1.21 / 1.16 | 1.21 / 1.22 / 1.04 |
| radiosity | 1.05 / 1.10 / 1.12 | 1.05 / 1.29 / 1.18 |
| volrend | 0.97 / 1.07 / 0.98 | 1.11 / 1.26 / 1.00 |
| raytrace | 0.68 / 0.65 / 0.61 | **1.00 / 0.98 / 0.98** |
| bodytrack | 0.94 / 1.04 / 0.96 | 0.99 / 1.01 / 1.01 |
| streamcluster | 0.99 / 0.98 / 0.94 | 0.97 / 1.00 / 0.95 |
| vips | 0.88 / 1.02 / 1.13 | 1.04 / 1.30 / 0.92 |

- raytrace's loss is gone (09:41's 1.04-1.11 gain is not repeated: within noise of plain
  reactive). Its kept hits are 4-10% of acquisitions, against 24-57% at poll 5.
- No cell is below 0.92 (vips, ~0.15 s runs, noisy). reactive+keep is 0.86-1.12 of the best
  variant in every cell (lowest bodytrack 8x4, where plain reactive is 0.86 too), against
  0.31-1.05 for plain reactive: fluidanimate 1.9-2.9x real mutexes instead of 4.9-6.7x.
- Among the fixed locks, tour+keep is the best in 9 cells and bakery+keep in 9.
- `keep_full` is ~0 at the 200 us lease: the kept set of 256 does not fill. 09:47's guess for the
  1 ms lease (a full set) is untested.

Candidate: reactive+keep as the Phase 2a default. Keep was measured only in the applications so
far; the microbenchmark and the KV store (`robust`, `kvrobust`) have not run with it. Not
model-checked.

## Keep in the microbenchmark and the KV store (`keep`, `kvkeep`, 2026-12-07 07:58)

`results/cxl_20261207_0758` (`keep`, `kvkeep`), commit c798754 (keep poll 1 us), cf + clwb, CXL
node 2, 2a (`-K 64`), 2 reps, 684 + 414 runs, no errors.

**Microbenchmark, reactive+keep / reactive (closed loop):**

| part | min | median | max |
|---|---|---|---|
| locks (every node busy, L = 1-256, 4x3-32x2) | 0.93 | 0.96 | 0.99 |
| subsets (one ... far4), think 0 | 0.93 | 0.98 | 1.02 |
| subsets, think 2 us | 0.99 | 1.31 | 2.06 |

- Where nothing is kept (every node busy, L >= 4: hits <= 0.1%), keep costs 1-7%: the want
  store on every global acquisition and the 1 us sweepers.
- It pays where a node's local queue drains between acquisitions: one node at think 2 us
  1.90-2.06x, near2/near4 1.21-1.43x, far2 1.18-1.42x, far4 0.99-1.12x.
- 32x2 near2/near4 at think 2 us: reactive+keep is 0.47-0.60 of the flat bakery, but plain
  reactive is worse there (219-257k against 564-671k); keep gives it 1.31-1.43x.
- Open loop (16x3): lock p99 6-17% higher at L=1, 11-61% higher at L=256 (5.9 -> 9.5 us at
  500k, 28.7 -> 34.8 us at 6M).

**KV store, reactive+keep / reactive:** 0.91-1.01 where nothing is kept (uniform, Zipf, shared
stripes: hits <= 0.2%), 1.14-1.33 with key affinity 0.9 (hits 38-53%), the best variant in 6
of those 8 cells. Open loop (16x3, Zipf 0.99): op p99 +9-21% at 1-4M ops/s, +51% at 6M.

**Fairness: a bug.** Node min/max fell with keep: 0.14-0.16 at 32x2 L=1 (all three `+keep`
variants, 0.96 without), 0.39-0.79 in the think-2-us subsets, 0.41-0.81 in the KV store with
affinity (0.71-0.99 without). Cause: a release that departs because the local-handoff cap `-K`
is reached (a local waiter present) fell into the keep branch and kept the lock, and kept hits
did not count toward the cap, so a run ended only when the node's sweeper saw a request. Dev
box, tournament 16x1, one lock: node min/max 0.001, 99.9% kept hits. **Fixed** (after this
run): a release keeps only with no local waiter and under the cap, and a kept hit counts as a
local handoff, so a node's run is at most `-K` local acquisitions as without keep. Dev box
fairness is too noisy to confirm it (the plain tournament gives 0.52 at 4x2); fluidanimate 4x4
keeps its gain (1.46 -> 0.86 s). Throughput and fairness above need a rerun.

Keep stays an option: it costs 1-9% where nothing is kept, in the microbenchmark and the KV
store, and gains 1.1-2.9x where a node reuses a lock after its queue drained. Not model-checked.

## SPLASH-2x with keep (`apps`, 2026-12-07 08:18)

`results/cxl_20261207_0818` (`apps`, `APPS=splash`), commit c798754 (before the cap fix above),
cf + clwb, CXL node 2, 2a, simlarge, 2 reps, all nine SPLASH-2x programs, 432 runs, all exit 0.

**Keep's gain on reactive (time without / with, 16x2 / 4x4 / 8x4):**

| app | gain | kept hits |
|---|---|---|
| radiosity | 1.20 / 1.14 / 1.33 | 62-71% |
| barnes | 1.20 / 1.27 / 1.01 | 49-52% |
| fmm | 1.28 / 1.11 / 1.00 | 24-35% |
| volrend | 1.10 / 1.11 / 0.91 | 61-74% |
| raytrace | 0.99 / 0.93 / 0.97 | 4-12% |
| water_nsquared | 1.08 / 0.98 / 0.96 | 0.2-0.4% |
| ocean_cp, ocean_ncp | 0.95-1.00 | 0.1-0.3% |
| water_spatial | 0.73 / 0.86 / 0.97 | 2-5% |

- fmm, new in this sweep, gains like barnes (up to 1.28x).
- water_spatial makes only ~1-2k lock acquisitions per run (0.12-0.33 s), and its reps differ
  by up to 2x in every variant (4x4: 0.17 / 0.32 s for real mutexes too); its 0.73 at 16x2
  (0.12-0.13 s against 0.16-0.18 s) is ~40 ms, not lock cost: possibly the 16 sweepers
  sharing CPUs with a compute-bound program, not measured.
- reactive+keep against the best variant: 0.80-1.13 (lowest water_nsquared 16x2, where plain
  reactive is 0.74 and the plain bakery wins); plain reactive 0.74-1.48.

With 07:22 and 10:28 this covers all nine SPLASH-2x programs and four PARSEC ones: keep gains up
to 1.1-2.9x in five (fluidanimate, radiosity, barnes, fmm, volrend), is neutral on raytrace at
the 1 us poll, and costs up to 9% in the rest (water_spatial aside). Not model-checked.

## Keep after the cap fix (`keep`, `kvkeep`, 2026-12-07 09:57)

`results/cxl_20261207_0957`, commit 9d26ddd (keep under the local-handoff cap), otherwise as
07:58; 684 + 414 runs, no errors. Throughput is as at 07:58 (microbenchmark reactive+keep /
reactive: every node busy 0.89-0.99, one node at think 2 us 1.82-1.98x; KV 0.90-1.34).

**The fairness loss remains.** Node min/max with keep: 0.21 at 32x2 L=1 (all three `+keep`
variants; 0.97 without), 0.42-0.81 in the think-2-us subsets (1.00 without), 0.40-0.49 in the
KV store with affinity at L=64 (0.69-0.90 without). So the cap bypass was not the main cause.

Dev box (cf on DRAM, clflushopt), tournament, one lock, 3 reps, node min/max:

| | no keep | poll 1 us | poll 20 us | poll 0 (yield) |
|---|---|---|---|---|
| 8x1 | 0.94-0.96 | 0.96-0.98 | 0.99 | **0.48-0.53** |
| 4x2 | 0.13-0.40 | 0.27-0.59 | 0.95-0.98 | 0.17-0.41 |

(4x2 is unfair on this box even without keep.) With keep, a run ends when the keeper's
*sweeper* sees another node's request (or at the cap), so its length depends on how quickly
that node's sweeper runs. Sweepers are not pinned; where one competes with workers for a core
(always spinning at poll 0; 32 sweepers next to 64 pinned workers at 32x2 on CXL), nodes get
runs of different lengths, and node shares follow. Not yet confirmed on CXL.

Possible fix (not implemented): the holder reads the lock's `want` line when it is about to
keep and departs if another node asked since the run began, so a run ends at the first release
after a request regardless of sweeper timing; the sweeper is then needed only for kept locks
with no local activity (requests and the lease), and can poll more slowly. Cost: one line load
per kept release. Not model-checked.

**Follow-up (dev box, after 09:57): sweepers pinned by default.** Each node's sweeper now runs on
a free SMT sibling of one of its worker CPUs (`--keep-pin sibling`, default; else a CPU used by
no worker and no other sweeper). Dev box, tournament, one lock, 3 reps, node min/max (throughput):

| 8x1 | poll 1 us | poll 0 (never sleeps) |
|---|---|---|
| no keep | 0.95-0.96 (1.8M) | |
| keep, unpinned | 0.95-0.97 (7.3M) | 0.44-0.47 (6.0M) |
| keep, pinned | 0.98 (7.4M) | 0.98-0.99 (7.0M) |
| keep, pinned, holder check | 0.96-0.98 (1.7M) | 0.95-0.99 (1.6M) |

The holder check (`--keep-holder on`: the releasing holder reads `want` and departs on another
node's request) works as intended but removes keep's batching under contention: with every
node on the lock, every run ends at its first release (hits 0%), so throughput falls to the
no-keep rate. It is an option, off by default. Each pinned sweeper uses ~41% of its CPU at the
1 us poll (dev box). Needs a CXL rerun (`KEEP_EXT="--keep-pin@none --keep-holder@on"`).

## Pinned sweepers and the holder check on CXL (`keep`, `kvkeep`, 2026-12-07 19:43)

`results/cxl_20261207_1943`, commit 829b69f, `KEEP_EXT="--keep-pin@none --keep-holder@on"`:
reactive+keep with the defaults (sweeper pinned to a free SMT sibling, no holder check), unpinned
(`[nopin]`) and with the holder check (`[holder]`). 936 + 542 runs, no errors.

Think 2 us, one lock, active subsets (2 reps; throughput k acq/s / node min/max / keep hit
fraction; reactive without keep: 8 nodes 620-767k, 16 nodes 574-890k, 32 nodes 214-416k):

| nodes | pinned (default) | unpinned | holder check |
|---|---|---|---|
| 8 (far2) | 998 / 0.99 / 0.67 | 1033-1040 / 0.56 / 0.75 | 747-760 / 1.00 / 0 |
| 8 (near4) | 891-893 / 0.89 / 0.68 | 935-941 / 0.43-0.46 / 0.75 | 658-687 / 1.00 / 0 |
| 16 (near4) | 889-909 / 0.91-0.92 / 0.68 | 926-929 / 0.38-0.52 / 0.73 | 676-677 / 1.00 / 0 |
| 32 (far2) | 477-490 / 0.30-0.33 / 0.52 | 475-485 / 0.38-0.54 / 0.46 | 345-348 / 1.00 / 0 |
| 32 (near2) | 210-214 / 1.00 / 0.00 | 321-339 / 0.93-1.00 / 0.50 | 204-219 / 1.00 / 0 |
| 32 (near4) | 259 / 0.96-0.99 / 0.01 | 355-383 / 0.38-0.62 / 0.48 | 254-258 / 1.00 / 0 |
| one node, 8-32 | 766-1128 / 1.00 / 0.95-0.97 | 770-1135 / 1.00 / 0.95-0.97 | 652-819 / 1.00 / 0.92-0.97 |

- **Pinning works at 8 and 16 nodes:** node min/max 0.85-0.99 in the 2 us subsets (unpinned
  0.38-0.94), for 2-6% less throughput (runs end sooner, hits 0.67 instead of 0.75).
- **At 32x2 it does not.** far2/far4 stay at 0.28-0.33. In near2/near4 keep backs off entirely
  (hits <= 2%, throughput = reactive), where unpinned keep gives 1.5x. At 32x2 the 64 workers
  fill all 60 cores of socket 0 plus 4 siblings (CPU list 0-59, 120-179), so nodes 0, 1, 30
  and 31 have no free sibling and their sweepers run on other nodes' cores. Nodes 0 and 1 are
  in every subset.
- **The holder check costs too much.** Fairness is 1.00 everywhere, but every multi-node run ends
  at its first release (hits 0). With one active node, where no request ever comes, it still
  costs 25-31% (the `want` load on every kept release). It stays an option, off.

**Every node on one lock at 32x2: 0.30-0.37 with keep in every variant** (tournament+keep,
bakery+keep, reactive+keep, including the holder check with 0 hits; unpinned 0.18-0.21; without
keep 0.97-1.00). Keep almost never keeps there (hit fraction <= 0.0008), so run length is not the
cause; keep's presence is. Its fixed costs are one `want` store per global acquisition, and every
waiting node's sweeper re-writing `want` every 1 us. At L=1 that is up to 32 writers on one line,
~30M stores/s. The same cost shows where keep never keeps: every node busy, reactive+keep /
reactive 0.93-0.98 (median 0.95); KV store without affinity 0.88-0.96.

KV store: as at 09:57. Zipf with affinity 0.9 gains 1.14-1.34x, with node min/max 0.43-0.47 at
L=64 (0.70-0.90 without keep). Pinned and unpinned differ by <= 2%. The holder check gives up
5-10% of the gain for 0.52-0.57.

Open loop: keep adds 6-16% to the lock's p99 at one lock and 11-56% at 256 locks (where nothing
is kept: the same fixed cost), and 57% to the KV store's op p99 at 6M ops/s (225 vs 143 us).

**Follow-up (dev box, after 19:43): requests only to a keeper.** Each lock gets a `keeper` line
(written only by the global holder: its node while the run keeps, cleared with a fence before
the run's global release). A global acquisition no longer writes `want`; a waiting node's
sweeper reads the keeper line each poll and writes `want` only while another node keeps. Not
model-checked. Dev box (cf on DRAM, clflushopt), tournament 8x1, 2 reps, keep / no keep:

| | before | after |
|---|---|---|
| L=1, every node | 3.9-4.1x, fairness 0.92-0.99 | 3.8-4.0x, 0.99 |
| L=256, every node | 0.90 | 0.93 |
| think 2 us, nodes 0 / 0,4 / 0-3 | 1.49-1.52 / 0.95-0.99 / 0.95-1.00 | 1.49-1.52 / 0.95-1.01 / 0.99-1.03 |

Requests still reach keepers (want revokes per acquisition unchanged; lease revokes <= 0.0002).
DRAM absorbs the `want` stores far more cheaply than the CXL device, so the CXL gain should
be larger. Also new: `--keep-pin cpus:LIST` (node n's sweeper on LIST[n mod len]) to check
whether the 32x2 fairness loss is placement: sweepers on socket 1, where every core is free.
Needs a CXL rerun (`KEEP_EXT="--keep-pin@cpus:60-119"`).

## Requests only to a keeper; sweepers on socket 1 (`keep`, `kvkeep`, 2026-12-07 21:16)

`results/cxl_20261207_2116`, commit 2bcdcf5 (keeper line: waiting nodes write `want` only while
another node keeps), `KEEP_EXT="--keep-pin@cpus:60-119"` (`[cpus]`: node n's sweeper on CPU
60+n, socket 1, a core of its own). 810 + 478 runs, no errors. Plain reactive is within 5% of
19:43 in every cell (median 1.00).

**Every node on one lock at 32x2: fairness is back.** Node min/max with keep 0.91-0.93
(tournament, bakery, reactive; 19:43: 0.30-0.37), 0.98 with sweepers on socket 1, 0.95-0.97
without keep. The loss came from the `want` stores: up to 32 writers on one line every
microsecond.

**Small groups at 32x2 (think 2 us) are placement.** Default / socket 1: far4 0.30 / 0.69, near4
0.31 / 0.82, far2 0.69 / 1.00, near2 0.82 / 1.00. At 8x3 and 16x3, socket 1 is not better
(e.g. 8x3 far4 0.96 / 0.58): a sweeper on the other socket reaches its node's lines and the
device over UPI. Socket 1 also costs throughput (every node busy 0.92 of reactive against 0.95;
KV 0.92-0.94 against 0.96-0.97), so it is not a configuration to use, only a diagnosis: with 32
emulated nodes on one 60-core socket, some sweepers share other nodes' cores. On separate hosts
that cannot happen.

**Keep's fixed cost did not move.** reactive+keep / reactive, 19:43 -> 21:16, median: every node
busy 0.955 -> 0.955; KV 16x3 0.955 -> 0.97, 32x2 0.95 -> 0.965. So the `want` stores were not the
main cost. Dev box (cf on DRAM, tournament 4x1, 256 locks, workers on cores 0-3): keep / no keep
0.92 with the sweeper on a worker's SMT sibling, 0.99 on a core of its own (`cpus:4-7`) or
unpinned, 0.95 with `--keep-poll 20` on the sibling. The cost is the sweeper sharing its
worker's core: a `nanosleep` every microsecond (a syscall and a timer interrupt).

Costs of the change:
- **Open-loop p99 at 256 locks, low load:** 12.8 us at 500k acq/s (19:43: 9.2; no keep 5.9);
  equal to 19:43 from 2M up. A request now takes two sweeper polls (the waiter's sees the keeper,
  then the keeper's sees the request) instead of one.
- **KV with affinity:** gains 1.23-1.27x at 16x3 (19:43: 1.25-1.34x), 1.07-1.18x at 32x2
  (1.14-1.18x), probably for the same reason. Gains with one node active are unchanged
  (median 1.43x).

**Follow-up (dev box, after 21:16): `--keep-wait pause`.** The sweeper spins on `pause` until its
next poll instead of calling `nanosleep`. Dev box, tournament 4x1, 2 reps, keep / no keep:

| | sleep (default) | pause |
|---|---|---|
| 256 locks | 0.92-0.95 | 0.95-0.98 |
| 1 lock | 3.9-4.5x | 4.0-4.5x |
| one node, think 2 us | 1.42-1.46x | 1.42-1.47x |

Runs end sooner with pause at one lock (revokes on request 0.012 per acquisition, sleep 0.0016),
since the poll is exact, with the same throughput and fairness. A sweeper waiting on pause
uses its whole hardware thread. Needs a CXL rerun (`KEEP_EXT="--keep-wait@pause"`).

## The sweeper waiting on pause (`keep`, `kvkeep`, 2026-12-07 23:00)

`KEEP_EXT="--keep-wait@pause"`: reactive+keep with the default `nanosleep` wait (column "sleep")
and with the pause spin, same build (72823d3), cached-flush on CXL node 2. Sleep reproduces 21:16.

| reactive+keep / reactive, median | sleep | pause |
|---|---|---|
| every node busy (locks 1-256) | 0.96 | 0.97 |
| one node active, think 2 us | 1.39 | 1.39 |
| near2 / near4 (think 0 and 2 us) | 1.10 / 1.11 | 1.01 / 1.00 |
| far2 / far4 | 1.04 / 0.97 | 0.98 / 1.00 |
| KV 16x3 / 32x2 | 0.96 / 0.96 | 0.97 / 0.92 |

**Pause turns keep off where nodes take turns.** In the small groups at think 2 us, pause's hit
fraction is 0.000-0.001 (sleep 0.24-0.72), and throughput, fairness (1.00) and p99 equal plain
reactive's. The difference is the poll period, not the wait: pause polls every 1 us, while
`nanosleep(1 us)` returns after about 3.3 us (dev box, 1 us timer slack). A request takes two
polls, so with pause a run ends after fewer than 8 hits, and the backoff (§3.6) stops keeping. With
sleep the runs reach about 23 hits (0.67 hits / 0.029 revokes per acquisition), which is where
keep's gains in these cells come from, along with their unfairness at 32x2 (0.27-0.71, sweeper
placement, 21:16).

**Pause costs the KV store with affinity at 1024 locks.** 16x3: 12.1-13.2 k ops/s against sleep's
13.8-15.2 (react 11.1-12.0); 32x2: 11.6-12.6 against 15.1-16.3, below plain reactive (14.2-15.3).
Reps agree within 3%. The hit fraction falls only from 0.50 to 0.46. Most likely cause: every poll
loads the `want` lines of the node's kept locks and the `keeper` lines of the locks it waits for,
and a 1 us poll triples that read traffic to the device. With 64 locks, fewer locks are kept per
node and pause equals sleep.

**Where pause helps.** Every node busy: 0.97 against 0.96 (dev box: 0.95-0.98 against 0.92-0.95).
Open-loop p99 at 256 locks: 8.7 us at 500k acq/s (sleep 12.8, no keep 5.9), 8.7 against 10.8 at 1M.
Every node on one lock at 32x2: fairness 0.83 against 0.95.

Verdict: sleep stays the default. Pause with a 1 us poll is a faster poll, and that both removes
keep's batching under contention and adds device reads. Comparing the waits fairly needs equal
poll periods: `KEEP_EXT="--keep-wait@pause@--keep-poll@3"` (not run).

## Our condition variables against LiTL's (`apps`, 2026-12-08 03:51)

`APPS=splash APPS_ALGS="react react+litl" APPS_MODES=local`: all nine SPLASH-2x programs,
simlarge, 2 reps, cached-flush on CXL node 2, build 7004566. "react" waits with our condition
variables (design §3.7: per-node wakeup counts on the device, one poller per node); "react+litl"
uses LiTL's scheme (the kernel's condition variable behind a real aux mutex, correct only within
one host). Times are run time after setup.

| ours / LiTL's, run time | 4x4 | 8x4 | 16x2 |
|---|---|---|---|
| geometric mean, 9 programs | 1.02 | 0.99 | 1.01 |
| ocean_cp / ocean_ncp | 1.02 / 1.01 | 1.03 / 1.02 | 1.03 / 1.05 |
| volrend | 1.02 | 0.99 | 0.98 |

**No measurable cost.** The programs that wait most are ocean (21k waits, 680 signals per run at
32 threads) and volrend (46k waits, 1500 signals); their reps agree within 2-5%, and ours is
within 5% of LiTL's, ocean 1-5% slower. The larger ratios are rep noise: radiosity 1.11 at 4x4
and 16x2 (ours 3.06 and 3.94 s against 2.92 and 3.36; 3.95 and 4.92 against 3.94 and 4.03),
water_spatial 0.88 at 8x4 (one LiTL rep at 0.156 s against 0.129). In ocean and volrend, a wait
takes 6-11 device polls (ocean 8x4: 127k polls for 21k waits), and 50-75% of waits sleep on the
node-local futex while another waiter of the node polls.

Verdict: ours stays the default (`--cond ncl`). Unlike LiTL's, it is correct across hosts and
costs no more here.

## Our barriers against the real ones on bodytrack (`apps`, 2026-12-08 04:16)

`APPS="bodytrack canneal" APPS_ALGS="react react+realbar" APPS_MODES=local`: simlarge, 2 reps,
cached-flush on CXL node 2, build 29eea0f. canneal did not run: it was not in the packed PARSEC
tree (`parsec.tgz` holds the six programs of `APPS_PARSEC`); `canneal.tgz` packs it, measured in
04:24 below. Times are run time after setup.

| bodytrack, run time (s) | 4x4 | 8x4 | 16x2 |
|---|---|---|---|
| real pthread mutexes and barriers | 0.224-0.230 | 0.190 | 0.186-0.194 |
| reactive, real barriers | 0.215-0.232 | 0.182-0.187 | 0.201-0.206 |
| reactive, our barriers | 0.208-0.228 | 0.187-0.188 | 0.203-0.204 |

**No measurable cost.** Ours against the real barriers: 0.97 / 1.02 / 1.00 (medians), within
the reps' spread. bodytrack waits 4.4k (16 threads) or 8.7k (32 threads) times per run, about
270 episodes, with 6-8 device polls per wait; 50-75% of waits sleep on the node-local futex.
Ours stays the default (`--barrier ncl`); unlike the real one, it works across hosts.

canneal (`APPS=canneal`, 2026-12-08 04:24, same setup): 128 barrier episodes per run and almost no
locking (one acquisition per thread), so it measures the barrier alone.

| canneal, run time (s) | 4x4 | 8x4 | 16x2 |
|---|---|---|---|
| real pthread mutexes and barriers | 1.800 (3.980) | 1.764-1.789 | 1.752-1.773 |
| reactive, real barriers | 1.775-1.813 | 1.767 | 1.710-1.765 |
| reactive, our barriers | 1.708 (3.908) | 1.658-1.714 | 1.766-1.769 |

Ours against the real barriers: 0.96 / 0.95 / 1.02. The 4x4 first rep was disturbed for every
variant that ran in it (real mutexes 3.98 s, ours 3.91 s; in parentheses); the second rep agrees
with 8x4. Each wait takes 4-10 device polls. Barriers cost nothing measurable on either program.

## Lazy node-local lock state and mutexes mapped at init (`regress`, `apps`, 2026-12-08 20:31 / 20:41 / 21:07)

Build 8823eac (1bd4e66: a node's state of a lock set up at its first use; the interposer maps
mutexes at `pthread_mutex_init`, fluidanimate with `--map-at wrap`), cached-flush with clwb on
CXL node 2, 2 reps.

**Lazy lock state: no cost.** `regress` runs every cell with the new binaries and with
faefa8e's, alternating per cell. Microbenchmark (8x3, 16x3, 32x2 x L = 1, 16, 256 x Phase 1 / 2a
x Lamport, tournament, reactive, flat bakery; 72 cells): new/ref geomean 1.001; reactive,
tournament and bakery cells 0.957-1.038, Lamport 0.94-1.09 (its 32x2 L=256 reps differ by 21%);
fairness unchanged. KV (16x3, workload A, 2a; 8 cells): geomean 0.994; uniform keys at 64 locks
with `--algmap top:16` was lower in both reps (0.986, 0.973), within two reps' noise but not
ruled out.

**Mapping at init against first lock (`APPS_ALGS="react react+maplock"`, 2a, all 15
programs).** No run failed. Run time of reactive with init mapping over reactive with
first-lock mapping, medians, geomean 1.012 / 1.024 / 1.039 (4x4 / 8x4 / 16x2), within noise: two
reps of programs whose times swing by 30-50% between reps (vips 0.11-0.26 s; radiosity's real
mutexes 1.88 and 2.90 s at 16x2; dedup, fmm up to 30%), and `react` always ran just before
`react+maplock`. radiosity at 16x2 (4.50, 4.88 s against 3.90, 4.00 s; same acquisitions, mode
mix and switches) was noise: rerun alone (`APPS=radiosity APPS_NT=16x2 REPS=6`, 21:07), init
mapping 3.958 s and first-lock 3.973 s (medians; ratio 0.996), 3.88-3.99 against 3.94-4.02 s
without the first rep, which was disturbed for every variant (init 4.71 s, real mutexes 3.05
s against 1.82-1.93). The one consistent effect is fluidanimate (wrap), whose reps agree
within 0.1%: 1.04 at 8x4 and 1.05 at 16x2 (+0.15-0.19 s), the cost of mapping its 6.9M
`pthread_mutex_init` calls inside its run (~25 ns each; dev box ~40 ns).

## Four hosts sharing one device: device checks (`ncl_hosts.sh map`, `check`, 2026-12-09)

g1-g4 (2 x 86-core Xeon 6787P each, no SMT), `/dev/dax0.0` (512 GB devdax), clwb, on the first
6 GB only (`--len 0x180000000`): beyond that the hosts do not see the same memory at the same
offsets (`docs/cxl_host.md` "Several hosts"). `ncl_xhost` (`bench/xhost.c`), one process per host.

- **share:** 16 spots x 4 hosts, every host sees every other host's 4 KB pattern: PASS.
- **Store buffering across hosts (store, clwb, mfence, clflushopt, mfence, load, as cached-flush
  does): no forbidden outcome in 1M rounds** (8.7 us per round), on all six pairs. Without the
  fences (`--weak`, 200k rounds) every pair shows it: 1.9k-35k rounds where both hosts missed
  each other's store, so the test races enough to catch it. The overlap is uneven: in 1M fenced
  rounds the two hosts saw each other's store in 58% (0-2) and 49% (1-3) of rounds, but only
  3-8% for the other pairs, where one host is mostly later. So x86's mfence after clwb waits until the
  write is visible to the other hosts, as design.md §1 assumes (Open until now). This is a test
  on this platform, not a proof.
- **Round trip of a cross-host write (pingpong, 100k):** host 0 to host 1 median 2.57 us (p99
  4.08), to hosts 2 and 3 3.87-3.90 us (p99 3.94-4.12); one-way about 1.3-1.9 us. Each poll is
  clflushopt + mfence + load and each write clwb + mfence. The SC26 study on a similar 4-host
  C5022 platform (Du et al., "Quantifying the Cost of Software-Managed Synchronization on
  Multi-Host CXL Memory") measured 0.94 us one-way with clwb; not
  yet known why g1-g2 is faster than g1 to g3/g4.

**First lock run across the hosts (`ncl_stress`, 2026-12-09):** reactive, cached-flush + clwb,
8 nodes x 4 threads (2 nodes per host), 4 locks, 1M iterations per thread: 32M acquisitions,
no mutex violation, no checksum error (PASS; 99.9% in tournament mode). The negative controls
fail as they must on real non-coherent memory: `--skip-inv` and `--skip-wb` (200k iterations)
end with counter_sum 1.6M of 6.4M and 2.0M / 3.7M checksum errors. The counter sum is exactly a
quarter: each host saw only its own increments (coherent within a host, nothing across hosts
without explicit maintenance).

## The microbenchmark on four hosts against one (`robust`, 2026-12-09 04:56 and 05:31)

`results/cxl_20261209_0456` (4 hosts, `NCL_HOSTS`, nodes split in blocks) and
`results/cxl_20261209_0531` (the same cells with every node on g1), both on g1-g4's `/dev/dax0.0`
(first 6 GB), cf + clwb, socket 0, 2 reps, build f1dae8c; compared with the single-host CXL server's
`results/cxl_20261205_1856` (direct-attached expander, node 2). Throughput medians.

**The pooled device is slower; crossing hosts adds little.** One host on the pool against the old
server: 0.52-0.54 with one active node, 0.56-0.60 with 2-4 contenders, 0.54-0.75 with every node
busy: about 1.9x the cost per lock access, from the device path alone (switch, pooled modules).
Four hosts against one host on the same device: 1.00 for one active node and near2 / near4, 1.04-1.10
for far2 / far4.

**With every node busy, the algorithms split** (4 hosts / 1 host, 16-32 nodes):

- The tournament (and tour+g2, react in tournament mode): 0.79-0.85 at 16x3 / 32x2 with 4-256 locks:
  crossing hosts costs ~20% for the serial round trips; at 4x3 / 8x3 1.00-1.09.
- The flat bakery and Lamport gain: bakery 1.05-1.41, Lamport 1.3-3.1 at 16-32 nodes. Both read
  O(N) lines per acquisition (the bakery's batch, Lamport's slow-path scan). Not the module's
  bandwidth: the region (first 6 GB) sits in one 128 GB module, whose bandwidth the SC26 study
  measured as the same from one host or several. Possibly a per-host limit on misses in flight to
  CXL memory; not measured.
- Unexplained: with 4-8 nodes and one lock, Phase 1 is 1.1-1.6x faster across hosts for every variant.

**Reactive's policy was tuned on the other device.** On the pool (one host or four) the flat bakery
is the best fixed lock in more cells: 32x2 with 16-64 locks (one host: 5.8M against reactive's 4.1M;
four hosts: 5.9M against 3.3M), 16x3 with 256 locks (8.1M / 8.5M against 6.9M / 5.7M for Lamport and
reactive). The default uses the bakery mode only up to 16 nodes and leaves 16x3 L=256 in Lamport mode.
Reactive against the best other variant (4 hosts): median 0.96-0.97 with every node busy, minimum
0.56 (32x2, 64 locks); few contenders at 32x2 0.35-0.55 against react+g2, as on the old server
(0.41-0.56).

## The pooled device's access costs (`ncl_memconc --dev /dev/dax0.0`, g1, 2026-12-09)

g1 alone, cached-flush + clwb, socket 0, region in `dax0.0`'s first 6 GB (one 128 GB CZ120 module
behind the XConn switch). Aggregate Mops/s, against the old single-host server's expander
("Device concurrency" above):

| op | T=1 | T=8 | T=16 | T=32 | T=60 | old server |
|---|---|---|---|---|---|---|
| cf `load` (clflushopt, mfence, load) | 1.29 | 11.0 | 21.9 | 43.5 | 86.8 | (uc load 2.6 at T=1, 384 ns) |
| `wb64` / cf `store` (full line + clwb) | 1.19 / 1.23 | 9.4 / 10.5 | 18.8 / 21.1 | 37.7 / 41.8 | 91 / 101 | 2.4 at T=1, 153-174 at T=60 |
| cf `dekker` (store, fence, load other line) | 0.58 | 4.3 | 8.6 | 16.8 | 41.0 | |
| cf `shload` (one line, every thread) | 1.46 | 2.96 | 2.84 | 3.93 | 4.22 | cf 2.0 / 2.8 |
| `rdbatch` (64 lines in flight) | 28 | 215 | 313 | 401 | **411** (26 GB/s) | 40 / 307 / **374** / 275 / 263 |
| `wbbatch` | 34 | 305 | 368 | 369 | **370** (24 GB/s) | 69 / **411** / 252 / 176 / 200 |

- **One access costs about twice as much:** a cf load 776 ns and a full-line store + clwb
  813-840 ns at T=1, against about 400 ns on the old expander; a Dekker step (store, fence, load
  another line) 1.7 us. This is the ~0.52-0.6 throughput ratio of the `robust` comparison.
- **Peak bandwidth is the same, but it holds under many threads:** reads 26 GB/s and writes 24 GB/s
  (one module on a x8 link), flat from T=32 to 60, where the old expander fell by a third
  (263M lines/s read, 176-200M write). At 32 nodes the flat bakery (one batch of N line reads per
  acquisition) was limited by that drop on the old server; here it is not, which fits the
  bakery winning more cells on the pool.
- Same-line loads are still served one at a time (1.5-4.2M/s), so waiters keep polling their own
  lines.

## Keep on four hosts (`keep`, 2026-12-09 06:06)

`results/cxl_20261209_0606`: four hosts, `dax0.0`, cf + clwb, 2a, 2 reps, build f1dae8c. Reactive +
keep against reactive: **one active node with 2 us think 2.2-3.2x** (52-97% kept hits; single host
1.9-2.1x), every node busy 0.85-1.04 (median 0.95: nothing kept, as on one host). **But with 2-4
active nodes and 2 us think keep does not engage: 0-3% kept hits (single host 65-70%), 0.83-1.00**,
also in near2, whose two nodes are on the same host. Want and lease revokes are ~0, so runs are not
ended by requests; the backoff, a full kept set or idle runs are the remaining causes, which the
CSV did not report. `ncl_bench` now reports `keep_keeps`, `keep_skips`, `keep_full`, `keep_forced`
and `keep_idle` per acquisition; cause open.

**Cause: keep's backoff** (`keepdiag`, 2026-12-09, reactive 2a, 16x3, one lock, think 2 us, each
cell on four hosts and on g1 alone, both on the pool). With two active nodes (near2 0,1; far2
0,8) kept hits are 3-10% and backoff skips 0.28-0.32 per acquisition, i.e. nearly every global
release; the kept set never fills (`keep_full` 0) and no run is idle. Runs end on the other
node's request after 6.9-7.3 hits, just under the threshold of 8, so the backoff keeps doubling.
Four hosts and g1 alone look the same: the cause is the device's cost per access, not crossing
hosts. One active node: 90-92% hits, runs of 108-132 hits ended by the lease. `--keep-min-hits K`
(default 8, 0 = never back off) makes the threshold a parameter; not measured yet.

## Pool map changed: all 512 GB shared (2026-12-10)

After the switch's pool map was changed, `scripts/ncl_hosts.sh map` finds every 2 MB of
`dax0.0` at the same offset on all four hosts, and `check` passes over the whole device (sb: no
forbidden outcome in 1M rounds on any of the 6 pairs; `--weak` 1.1k-46k per 200k);
`ncl_stress` across the hosts (reactive 2a, 8x4, 6.4M acquisitions) passes without
`NCL_DEVICE_LIMIT`. Round trips with the lines in the device's last 64 MB (module 20): g1-g2
3.88 us, g1-g3 / g1-g4 2.36 us (in GB 0-5, module 5, 2026-12-09: 2.57 / ~3.9 us; cause not
measured). Earlier results ran in GB 0-5, which was shared then too.

## The KV store across four hosts: correctness (2026-12-10)

`ncl_kv` (YCSB A, 2a, `-K 64`, 16x3 over g1-g4: 4 nodes per host, 64 locks, reactive, cf +
clwb, 3 s): every read and the final state are verified against the updates.

| run | read errors | bad final records | versions / updates | result |
|---|---|---|---|---|
| precise ranges (default) | 0 | 0 | 5.75M / 5.75M | PASS |
| `--keep` | 0 | 0 | 5.53M / 5.53M | PASS |
| `--full` | 0 | 0 | 1.33M / 1.33M | PASS |
| `-F 0.9` (key affinity) | 0 | 0 | 9.33M / 9.33M | PASS |
| `--debug skip-inv` | 42.6k | 0 | 1.76M / 6.59M | FAIL (expected) |
| `--debug skip-wb` | 29.1k | 2159 | 2.34M / 5.86M | FAIL (expected) |

The data layer's writeback and invalidate are what keep the records consistent across hosts on
real non-coherent memory: without either, the hosts read stale records and lose updates. Not
model-checked.

## The KV store on four hosts against one (`kvkeep`, 2026-12-10 22:06 / 22:45)

`results/cxl_20261210_2206_4h` (g1-g4, `NCL_HOSTS`: 4 / 8 nodes per host at 16x3 / 32x2) and
`results/cxl_20261210_2245_g1` (every node on g1); both with the region on the pool (`dax0.0`,
module 5), cf + clwb, 2a (`-K 64`), 2 reps, medians; kvrobust's cells (workloads A, B; uniform,
Zipf 0.99, Zipf + affinity 0.9, the same with pairs of adjacent nodes sharing a partition; L =
64, 1024; 16x3, 32x2) and open loop at 16x3. (A first g1 sweep, 22:16, inherited `NCL_HOSTS`
and ran on four hosts: discarded.) One four-host run failed (exit 1 and only the launcher's
"node process ... exited with status 1" on stderr; the sweep's first cell: Lamport map, uniform
keys, L=64, 16x3, no keep; 10 reruns of the cell pass the KV check). A KV check failure in CSV mode
looks exactly like that (node 0 exits 1 while the other hosts' launchers are still running), so it
may have been one; the sweep now logs a failed run's stdout, and `ncl_kv` reports each failed
check on stderr.

**Four hosts / g1 alone, closed loop (192 cells): geomean 0.95, median 0.86.**

| variant | geomean | range |
|---|---|---|
| flat bakery | 1.00 | 0.88-1.09 |
| bakery + keep | 1.02 | 0.81-1.21 |
| reactive | 0.81 | 0.77-1.09 |
| 16-hottest map | 0.81 | 0.77-1.29 |
| reactive + keep | 0.91 | 0.75-2.82 |
| Lamport map | 1.18 | 0.77-2.38 |

- **The bakery does not care where its nodes are; the tournament loses ~19% across hosts**
  (reactive and the 16-hottest map run mostly on it), as in the microbenchmark (0.79-0.85).
- **Lamport gains under Zipf across hosts (2.2-2.4x at 32x2, 1.9x at 16x3 Zipf 1024)**: it
  collapses on one host (0.41-0.47M at 32x2) more than on four (0.96-1.05M), as in the
  microbenchmark (1.3-3.1x); cause not measured.
- **Fairness (node min/max) drops across hosts:** median 0.85 against 0.95.
- **Open loop (16x3, Zipf 1024):** four hosts saturate lower (reactive 4.5M against 5.6M;
  16-hottest map 4.3M / 5.4M); at 4M the four-host p99 is already 3 ms (reactive; g1 92 us).
- **Keep with key affinity:** reactive+keep / reactive 1.09-1.36 on four hosts, 1.19-1.25 on
  g1 at 1024 locks but 0.31-0.93 at 64 locks (32x2 B: 2.89M against 8.14M on four hosts).
  Hypothesis for 32x2: g1 has no SMT, so 64 workers leave 22 free CPUs for 32 sweepers and 10
  run unpinned among spinning workers (`keep_sweeper_cpu`); 16x3 has CPUs enough (0.92-0.93),
  so not the whole story. Not measured.

**Best variant on four hosts (M ops/s):** the flat bakery at 16x3 for uniform keys and
affinity (9.2-9.8M at L=1024, reactive 6.3-6.6M) and at 32x2 with 64 locks; reactive under
Zipf without affinity (the bakery 0.65 of it); at 32x2 L=1024 the Lamport map with uniform keys
or pairs (8.4-8.8M); bakery+keep with affinity at L=1024 (13.4-14.6M at 16x3, 11.0-11.5M at
32x2). Reactive is 0.50-0.57 of the best at 32x2 L=64 (uniform, pairs) and 0.68 at 16x3 L=1024
uniform: its policy (tuned on the single-host device) does not fit the pool.

## Reactive's rule on the pool (`poolreact`, `kvpoolreact`, 2026-12-10 23:09)

`results/cxl_20261210_2309_4h`: g1-g4 (`NCL_HOSTS`), region on the pool, cf + clwb, 2 reps,
medians, 672 + 388 runs, no failures. Rules on `12:4:64+t128:75+b16` + suffix (`+l110`
throughout). References: Lamport, the tournament, the flat bakery (microbenchmark: robust's locks
cells 8x3 / 16x3 / 32x2 x L = 1-256 x Phase 1 / 2a, and one / near2 / far4 at 16x3 / 32x2, think 0
/ 2 us, 2a, one lock); the Lamport map, the 16-hottest map, the bakery (KV: kvrobust's keys x L =
64 / 1024, 16x3 / 32x2, workload A, 2a).

| suffix | microbenchmark: / best reference, geomean (min) | cells < 0.9 | KV: / best reference | cells < 0.9 | / default (micro, KV) |
|---|---|---|---|---|---|
| `+k16+f8` (default) | 0.89 (0.29) | 10 / 42 | 0.83 (0.50) | 7 / 16 | 1, 1 |
| `+k32+f8` | 0.96 (0.66) | 3 / 42 | 0.94 (0.68) | 4 / 16 | 1.07, 1.13 |
| `+k16+f16` | 0.91 (0.29) | 6 / 42 | 0.91 (0.50) | 3 / 16 | 1.02, 1.10 |
| **`+k32+f16`** | **0.97 (0.90)** | **0** | **1.03 (0.93)** | **0** | **1.09, 1.24** |
| `+k32+f16+e8` | 0.97 (0.91) | 0 | 1.02 (0.95) | 0 | 1.09, 1.24 |

- **Both changes are needed.** `+k32` (the bakery mode at 32 nodes) fixes 32x2: near2 at 2 us
  think (default 0.29 of the best), 64 locks every node busy (0.55), KV 64 locks (0.50-0.57).
  `+f16` (the bakery, not Lamport, as the bottom mode up to 16 nodes) fixes 16x3: L=256 (0.66)
  and the KV store at uniform keys and affinity (0.68-0.70). Together no cell is below 0.90
  (microbenchmark: far4 / one at 16x3) or 0.93 (KV); against the default 0.93-3.18 per cell.
- Lamport stays the bottom mode at 32 nodes, where the Lamport map wins 32x2 uniform L=1024
  (8.35M; `+k32+f16` 0.99).
- **`+e8` adds nothing here** (within noise of `+k32+f16`).
- Fairness (node min/max) median 0.92-0.93 for every rule (bakery 0.94, tournament 0.90).
- KV open loop (16x3, Zipf, L=1024): at 4M ops/s p50 / p99 31 / 320 us against the default's 43 /
  754 us; 1-2M about equal.
- Keep with key affinity: `+k32+f16+keep` reaches 0.92-0.97 of the best (bakery + keep at L=1024,
  13.3M at 16x3); without keep these rules stay at 0.69-0.78 there.

Measured only on the pool across four hosts. The default's `+k16` came from the single-host
expander, where the flat bakery hit the device's read bandwidth at 32 nodes; `+k32+f16` was not
run there. Not model-checked.

## Keep's backoff threshold on four hosts (`keep`, `kvkeep`, 2026-12-10 23:55)

`results/cxl_20261210_2355_4h`: g1-g4, pool, cf + clwb, 2a (`-K 64`), 2 reps, medians, 616 +
542 runs, no failures; `ROB_NT="16x3 32x2"`, `KEEP_EXT="--keep-min-hits@0 --keep-min-hits@4"`.
Reactive ran with the earlier rule `+k16+l110+f8` (the hosts' sweep script predated the
default change); K = 8 is the default threshold.

**reactive + keep / reactive, geomean (range):**

| cells | K = 8 | K = 4 | K = 0 (never back off) |
|---|---|---|---|
| every node busy, L = 1-256 | 0.98 (0.92-1.10) | 0.97 (0.92-1.10) | **0.29 (0.12-0.99)** |
| subsets, think 0 | 0.98-1.05 | 0.97-1.04 | 0.94-1.04 |
| one node, think 2 us | 3.00 (2.84-3.16) | 2.66 (2.24-3.14) | 2.89 (2.67-3.12) |
| near2 / near4, think 2 us | 2.25 / 2.24 | 2.27 / 2.30 | 2.29 / 2.33 |
| far2 / far4, think 2 us | 1.80 / 1.35 | 2.21 / 1.41 | 2.21 / 1.39 |
| KV, key affinity 0.9 | 1.22 (1.08-1.37) | 1.24 (1.10-1.47) | 0.48 (0.37-0.62) |
| KV, other keys | 0.93 (0.81-0.99) | 0.92 (0.79-0.99) | 0.23 (0.11-0.42) |

- **The backoff is essential.** Without it (K = 0) keep holds locks other nodes want: every
  node busy at L >= 4 drops to 0.12-0.31, KV to 0.11-0.62, open-loop L=256 saturates below 2M.
- **K = 4 against 8: within noise.** It is ahead with two far nodes at 16x3 (1.56 against 1.11)
  and in node fairness in the 2-us subsets (16x3 near2 / near4 / far4: 0.85-0.96 against
  0.20-0.72) and KV affinity (0.66-0.80 against 0.49-0.75), but the single-node cell, which the
  threshold cannot affect (no requests), differs by as much between runs (2.24 against 2.84).
  The default stays 8.
- In this run, keep engages with 2-4 active nodes at 2 us (hits 0.15-0.88 at K = 8, unlike
  `keepdiag`'s 0.03-0.10 at 16x3, which had no critical section and 2 s runs).
- Keep where nothing is kept: 0.81-0.99 in KV, 0.92-1.10 in the microbenchmark. KV open loop
  (16x3, Zipf, L=1024) at 4M ops/s: op p99 60 ms with keep against 0.64 ms without.

## Keep on the new rule (`keep`, `kvkeep`, 2026-12-11 00:38)

`results/cxl_20261211_0038_4h`: g1-g4, pool, cf + clwb, 2a, reactive `+k32+l110+f16`, 2 reps,
medians, `ROB_NT="16x3 32x2"`; 444 + 413 runs.

- reactive + keep / reactive: microbenchmark every node busy 0.98 (0.92-1.09); subsets at
  think 0 1.03 (0.97-1.12), at think 2 us 1.62 (1.00-3.17; hits 0.03-0.97); KV with key
  affinity 1.14 (0.96-1.45), other keys 0.92 (0.79-0.98).
- Against the best variant per cell (KV): plain reactive 0.98 (0.89-1.00) where nothing is
  kept, reactive + keep 0.96 (0.93-1.00) with affinity (plain reactive 0.84 there).
- Keep costs fairness in some subsets (16x3 far4 at 2 us: node min/max 0.84 -> 0.23; 32x2
  near4 at think 0: 0.55 -> 0.12) and open-loop tails (KV 16x3 Zipf L=1024 at 4M ops/s: op p99
  41 ms against 0.29 ms; microbenchmark L=256: p99 +5-130%).

**One KV check failure, not reproduced.** reactive + keep, 32x2, workload A, Zipf 0.99, L=1024:
`errors = 1` in 3.8M operations (the sweep's CSV row in `errors.log`; which kind of error is not
in the CSV). Not reproduced: 20 runs each (3 s) with keep, without keep and with keep on the old
rule; 30 runs of 10 s with keep; `ncl_stress` reactive + keep, 32x2, L = 1 / 16 / 1024, 3 x 12.8M
acquisitions each (no mutual-exclusion, counter or checksum error); on emu (dev box) 6 KV runs
at 32x2 and 8 stress runs. Rate below ~1 in 400 runs of this length; cause unknown (lock, data
layer, or an outside write to the device). The 22:06 sweep's unexplained exit (Lamport map, no
keep) may have been a second such failure, so keep is not established as the cause. `ncl_kv`
now prints every failed check on stderr (`BAD read|final`: key, stripe, node, stored key and
version, first bad word, and whether the value is an older version, i.e. stale, or none, i.e.
torn or foreign; and the version-sum difference for lost updates), which the sweep keeps in
`errors.log`. Keep is not model-checked.

## SPLASH-2x as copies across four hosts (`appshosts`, 2026-12-11 02:27)

`results/cxl_20261211_0227_apps4h`: build 7eba89a, simlarge, 2a, cf + clwb, region in `dax0.0`,
2 reps, medians of the slowest copy's `run_s`. `4x8` / `8x4` = nodes x threads per node over all
copies (one / two nodes per host; 8 threads per copy). hosts = one copy per host (g1-g4);
g1copies = the same four copies on g1, each on CPUs of its own; g1 = one 32-thread program on g1.
All SPLASH-2x runs exit 0, `nondet_locks` 0, copies within 3% of each other (median). PARSEC:
next section.

**Lock cost (ours / real mutexes in the same placement), geomean over the 9 programs:**

| | hosts | g1copies | g1 (one program) |
|---|---|---|---|
| reactive, 4x8 | 1.95 (0.99-5.35) | 1.92 (0.95-6.08) | 1.28 (0.92-1.74) |
| reactive + keep, 4x8 | 1.77 | 1.78 | 1.22 |
| reactive, 8x4 | 2.02 (0.98-5.87) | 2.00 (1.00-6.36) | 1.43 (1.01-2.40) |
| reactive + keep, 8x4 | 1.92 | 1.94 | 1.40 |

- **Crossing hosts adds almost nothing to the lock cost:** hosts against g1copies 1.95 / 1.92
  and 2.02 / 2.00. Per program the most is barnes (2.68 / 2.21 at 4x8) and fmm (1.92 / 1.70);
  raytrace and volrend are lower across hosts.
- **The copies overstate the cost of programs with hot locks:** radiosity 5.2-6.0x and raytrace
  5.3-6.4x as copies against 1.5-2.4x as one program: four copies each doing the whole problem
  put four times the traffic on the same few locks (radiosity's task queues, raytrace's ray
  counter). Programs whose locks are cold (ocean, water) cost ~1.0x everywhere.
- Real mutexes alone run 0.58-0.65x as long on four hosts as four copies on g1 for ocean_cp /
  ocean_ncp (memory bandwidth shared on one host), ~1.0x otherwise.
- One program on g1 with the pool: 1.28x (4x8) / 1.43x (8x4); keep 1.22x / 1.40x (barnes 1.50 /
  1.60, radiosity 1.26 / 1.63 with keep).

## PARSEC as copies across four hosts (`appshosts`, 2026-12-11 03:13)

`results/cxl_20261211_0313_apps4h`: same setup as the SPLASH-2x run above (build 7eba89a,
simlarge, 2a, cf + clwb, `dax0.0`, 2 reps, medians of the slowest copy's `run_s`), PARSEC
`fluidanimate` (`--map-at wrap`), streamcluster, dedup (with `dedup-chunk-lock-stripes`),
bodytrack, vips, ferret; 8 threads per copy.

**Lock cost (ours / real mutexes in the same placement):**

| | hosts R / +keep | g1copies R / +keep | g1 R / +keep |
|---|---|---|---|
| bodytrack 4x8 / 8x4 | 1.00 / 2.97, 1.06 / 5.28 | 1.07 / 3.01, 1.06 / 6.09 | 0.95 / 1.98, 0.97 / 3.20 |
| dedup | 1.64 / 1.77, 1.65 / 1.88 | (3.90 / 5.54, 13.9 / timeout) | 1.15 / 1.06, 1.28 / 1.49 |
| ferret | 0.99 / 1.07, 0.99 / 2.51 | (11.8 / 11.9, timeout / timeout) | 1.42 / 2.13, 1.78 / 3.72 |
| fluidanimate | 17.9 / 27.3, 18.6 / 29.5 | 14.1 / 27.9, 13.8 / 29.6 | 6.33 / 4.51, 6.25 / 3.80 |
| streamcluster | 6.53 / 9.96, 4.64 / 61.6 | 6.60 / 9.83, 5.23 / 67.0 | 2.46 / 3.41, 2.15 / 3.15 |
| vips | 1.07 / 16.7, 1.05 / 20.3 | (5.56 / 31.3, 4.89 / 40.8) | 1.11 / 4.90, 1.02 / 5.95 |
| **geomean, 6 programs** | 2.42 / 5.42, 2.32 / 9.85 | not comparable | 1.73 / 2.64, 1.77 / 3.29 |

- **g1copies is not a valid control for dedup, ferret and vips:** the copies' CPU lists hold
  T + 1 CPUs (`NCL_COPY_CPUS`, sized for the program's worker threads), but these pipeline
  programs start more threads than their thread argument (8: dedup 27, ferret 35, vips 11), so
  each copy runs 11-35 threads on 9-10 CPUs; real mutexes are 1.4-1.5x slower there than on
  four hosts (dedup, ferret), and our spinning locks collapse (4-14x, five 600 s timeouts).
  Four copies of ferret (140 threads) do not fit on g1's 60 socket-0 cores in any case.
  The timeouts were starvation, not lost locks (lock-state dumps, SIGUSR1): the interposer
  pins thread k to CPU k mod 10, so threads 7, 17 and 27 of a copy shared one CPU; thread 17
  waited in lock 1's tournament, whose waits never yielded, while threads 7 and 27, each
  handed a lock (1 and 3) by their node's submutex, never ran: every other thread of the four
  copies waited behind those two locks. Since 2026-12-11 every global wait yields once fully
  backed off (`ncl_backoff`: every 8th poll after 16 at the cap, `--backoff-yield N`), and the
  same case (ferret 8x4, react) takes 4.5-4.8 s on g1 (kernel 6.15; 8.0-8.2 s with the
  interposer's `--pin workers`: only the first N*T threads pinned). The g1copies numbers above
  predate it; the rerun with the yield (09:19, next section) has no timeouts.

**Yield interval** (`results/cxl_20261211_0734_yieldn`, g1, one lock, `-B 16`, 2 reps;
throughput relative to never yielding, node fairness):

| | every poll | every 8th | every 32nd | every 128th |
|---|---|---|---|---|
| tournament / reactive, 32x2, Phase 1 | 0.78-0.79 | 1.00 | 1.00 | 1.00 |
| tournament / reactive, 32x2, 2a | 0.70-0.73, fairness 0.10-0.12 | 0.98-1.01, 0.95-0.99 | 0.99 (reactive: one rep stayed in bakery mode) | 1.00-1.02 |
| bakery, Phase 1 (16x3 / 32x2) | 0.82 / 0.87 | 0.96 / 0.97 | 0.99 | 1.00 |
| other cells (16x3, bakery 2a) | 0.96-1.01 | 0.98-1.03 | 0.98-1.03 | 0.98-1.03 |
| four ferret copies, 8x4 | 4.5-4.8 s | 4.5-4.8 s | 4.8-4.9 s | stalled (120 s) |

Every 8th is the default, switching to every poll for the rest of a wait once a yield took
>= 10 us (another thread ran, so the CPU is shared): with a fixed every 8th, six concurrent
emulated bakery stress runs on the dev box (96 threads on 20 CPUs) took > 300 s against 50 s
yielding on every poll, since a FCFS lock waits for one particular, descheduled thread at
every handoff; the switch brings it back to 50 s (ferret copies on the dev box 6.1-6.5 s,
the same as every poll). On g1 the adaptive rule matches the fixed one
(`results/cxl_20261211_0908_yielda`: one lock, 32x2 Phase 1 tournament / reactive 1.00, 2a
tournament 0.99 with fairness 0.98, bakery 0.95-0.98; reactive 2a 32x2 0.87 from one rep that
stayed in bakery mode, the other 0.99; ferret copies 4.4-4.8 s). Every poll was the bakery's rule before 2026-12-11 (only the bakery
yielded): its Phase 1 numbers at 16-32 busy nodes from before then are 13-18% low.
- **Crossing hosts,** where the control is valid: bodytrack 1.00 / 1.07 and streamcluster 6.53 /
  6.60 (4x8) the same; fluidanimate 17.9 against 14.1 (1.27x, 1.35x at 8x4), the most of all 15
  programs (barnes 1.21x was the most in SPLASH-2x). fluidanimate's per-cell locks are each taken
  by every copy (one node per copy), so nearly every acquisition is a cross-node one.
- **The copies inflate fluidanimate and streamcluster** (17.9x / 6.5x against 6.3x / 2.5x as one
  program on g1), as they inflated radiosity and raytrace: four copies put four times the
  traffic on the same locks and barriers.
- **Keep across copies is harmful:** vips 16.7-20.3x, streamcluster 61.6x at 8x4, bodytrack
  3.0-5.3x, against 1.0-6.5x without keep; on g1 keep also costs vips (4.9-6.0x) and bodytrack
  (2.0-3.2x). Keep stays off for applications (measured with keep's sweepers on the programs' extra threads' CPUs; with that fixed keep wins across hosts: "Keep with the fix" below).
- The programs that hold few hot locks (bodytrack, ferret, vips) cost 0.99-1.07x across four
  hosts without keep; dedup 1.64x (1.15-1.28x as one program).

**All 15 programs** (9 SPLASH-2x + 6 PARSEC, geomean of the medians above), reactive:
four hosts 2.13x (4x8) / 2.14x (8x4), one program on g1 1.44x / 1.56x; with keep 2.77x / 3.69x
and 1.66x / 1.97x. Without the oversubscribed three, hosts against g1copies is 2.44 / 2.39 (4x8)
and 2.46 / 2.40 (8x4): crossing hosts costs ~2% overall, and the copies' shared traffic, not the
hosts, makes most of the difference to one program.

## All 15 programs again, with the adaptive yield (`appshosts`, 2026-12-11 09:19)

`results/cxl_20261211_0919_apps4h`: build e1075ae (global waits yield, above), otherwise as the
02:27 / 03:13 runs (simlarge, 2a, cf + clwb, `dax0.0`, 2 reps, medians of the slowest copy's
`run_s`). All 15 programs in one run; all 1620 rows exit 0, no timeouts (five at 03:13);
`nondet_locks` 0 except vips (1, as at 03:13); copies within 3.5% of each other (median).

**Lock cost (ours / real mutexes in the same placement), geomean:**

| | hosts R / +keep | g1copies R / +keep | g1 R / +keep |
|---|---|---|---|
| 9 SPLASH-2x, 4x8 | 1.94 / 1.78 | 1.91 / 1.79 | 1.31 / 1.25 |
| 9 SPLASH-2x, 8x4 | 2.04 / 1.93 | 2.01 / 1.97 | 1.39 / 1.35 |
| 6 PARSEC, 4x8 | 2.41 / 3.87 | (4.35 / 6.40) | 1.75 / 2.27 |
| 6 PARSEC, 8x4 | 2.33 / 6.48 | (4.26 / 9.85) | 1.64 / 2.59 |
| all 15, 4x8 | **2.12** / 2.43 | (2.66 / 2.98) | **1.47** / 1.59 |
| all 15, 8x4 | **2.15** / 3.13 | (2.71 / 3.75) | **1.48** / 1.75 |
| 12 (without dedup, ferret, vips), 4x8 | 2.44 / 2.56 | 2.36 / 2.60 | 1.53 / 1.55 |
| 12, 8x4 | 2.49 / 3.30 | 2.42 / 3.41 | 1.56 / 1.69 |

- **The yield costs the applications nothing:** without keep every program is within the
  run-to-run noise of 02:27 / 03:13 (all 15: hosts 2.12 / 2.15 against 2.13 / 2.14; g1 1.47 /
  1.48 against 1.44 / 1.56, raytrace 8x4 1.67 against 2.40 the largest change).
- **Keep got much cheaper, but still loses:** vips 4.45x / 8.38x on four hosts (16.7 / 20.3 at
  03:13, with far less spread between reps), streamcluster 8x4 35.6x (61.6), ferret 8x4 1.12x
  (2.51), bodytrack 2.6-4.4x (3.0-5.3), g1 vips 2.4-3.2x (4.9-6.0); keep's counters (hit
  fraction, revokes) are unchanged, so the waits, not keep's decisions, cost the time. Keep
  stays off for applications: all 15 with keep 2.43 / 3.13 against 2.12 / 2.15 without. The
  cause was CPU placement (next paragraph).

**Why the yield helped keep: sweepers on the programs' extra threads' CPUs**
(`results/cxl_20261211_1018_keepy`, `results/cxl_20261212_0415_keepcpu`). On g1, one program,
2 reps: never yielding against the default (every 8th poll) costs vips with keep 7.4x / 29.6x
against 2.5x / 2.8x, ferret 4.2x / 17.7x against 1.8x / 1.7x; an 8x longer backoff cap without
yields (`-B 8192`) does not recover it (vips 10.3x / 27.9x, a ferret timeout), so the yields
help by giving up a shared CPU, not by polling less. The interposer's new report fields
(`yields`, `yield_shared_waits`, `yield_shared_cpus`, `keep_sweeper_cpus`) show where: the
keep sweepers found no SMT sibling (g1-g4 as configured: sweepers on CPUs 32-35 at 4x8, 32-39
at 8x4; on the hosts' copies CPU 8, 8-9), so they took the first CPUs after the workers in
list order, which are exactly where the interposer pins a program's threads beyond the N*T
workers (vips 3, bodytrack 2, streamcluster 33 at 32 workers). With keep the waits found their
CPU shared 28-91 times in vips and bodytrack (2-10 without keep), and 2215-4224 times in
streamcluster (19-25 without); streamcluster's four copies with keep at 8x4 took 48 s against
5.6 s without. Fixed: those threads are now pinned to CPUs no sweeper uses (interposer), and
sweepers without a free sibling take CPUs from the end of the list. Keep's application numbers
above (and at 03:13) are measured with this collision.

**Keep with the fix** (`results/cxl_20261213_{2322,2326,2331,2339}_keepfix`: the six PARSEC
programs, hosts and g1, 2 reps, sweepers on the list's last CPUs; all 360 rows exit 0). Lock
cost (ours / real), react / react + keep:

| | hosts 4x8 | hosts 8x4 | g1 4x8 | g1 8x4 |
|---|---|---|---|---|
| bodytrack | 1.01 / 1.11 | 1.05 / 1.18 | 0.89 / 2.38 | 1.00 / 5.22 |
| dedup | 1.63 / 1.75 | 1.65 / 2.16 | 1.17 / 1.12 | 1.15 / 1.46 |
| ferret | 0.97 / 0.98 | 0.96 / 1.00 | 1.55 / 1.92 | 1.51 / 2.65 |
| fluidanimate | 16.6 / **6.98** | 17.4 / **5.82** | 6.27 / **3.51** | 6.34 / **3.15** |
| streamcluster | 6.13 / 6.22 | 4.45 / 4.51 | 1.87 / 2.02 | 1.43 / 1.58 |
| vips | 1.06 / 1.08 | 1.03 / 1.07 | 1.01 / 1.89 | 0.96 / 3.87 |
| geomean, 6 | 2.36 / **2.11** | 2.26 / **2.04** | 1.64 / 2.02 | 1.57 / 2.70 |

- **Across four hosts keep no longer costs anything, and it wins on fluidanimate:** keep / no
  keep 0.90 (geomean) against 1.61 / 2.78 before the fix; vips 1.01-1.04 (4.2-8.0 before),
  bodytrack 1.10-1.13 (2.6-4.1), streamcluster 8x4 1.01 (7.6); fluidanimate 0.34-0.42 (hit
  fraction 0.74-0.84: each copy's cells come back to it).
- **SPLASH-2x rerun with the fix** (`results/cxl_20261213_2353_splashkeep`, 9 programs, hosts
  and g1, 2 reps, all 540 rows exit 0): unchanged, as expected (their threads are exactly the
  workers, so nothing shared a sweeper's CPU: 0-12 waits found their CPU shared). Keep / no keep
  0.93 / 0.95 on four hosts (barnes 0.65-0.71, volrend 0.76-0.90; raytrace 8x4 1.17 the only
  loss), 0.94 / 0.95 on g1. **All 15 programs, this build:** four hosts 2.06 / 2.10 without
  keep, **1.88 / 1.96 with keep**; one program on g1 1.45 / 1.45 without, 1.52 / 1.76 with
  (bodytrack, vips, ferret).
- **One program on g1 keep still loses** on bodytrack (2.7x / 5.2x of no keep), vips (1.9x /
  4.0x) and ferret (1.2x / 1.8x), and wins on fluidanimate (0.50-0.56); all 15: 1.43 / 1.46
  without, 1.52 / 1.78 with (with the SPLASH-2x rerun: 1.45 / 1.45 and 1.52 / 1.76). Not CPU sharing any more (5-45 waits found their CPU shared, as
  without keep; ferret 700-1750 in both, its 131 threads oversubscribe the CPUs): bodytrack's
  and streamcluster's keeps rarely hit (0.001-0.03), so a keep mostly delays the next node.
- Without keep nothing changed (hosts 2.36 / 2.26 against 2.41 / 2.33 at 09:19): the fix only
  moves CPUs that keep's sweepers would use.

**Keep for one program on g1: what does not help** (react + keep / react, 2 reps each):
- `--keep-min-hits` 0 / 8 / 32 / 128 (`results/cxl_20261214_0013_minhits`): bodytrack 2.6-3.2x
  (4x8) / 5.2-6.7x (8x4), vips 1.7x / 3.4-3.6x, ferret 1.4-1.6x / 1.7-1.8x at every value;
  higher values take the winners' gain away (barnes 0.86-0.91 at 8, 0.97-0.99 at 128; radiosity
  0.76-0.77 at 8, 0.92 at 128), 0 (no backoff) is worse everywhere. 8 stays.
- `--keep-poll` 1 / 4 / 16 us (`results/cxl_20261214_0038_keeppoll`): the same (vips 8x4 2.69
  at 16 us, barnes 0.96 there). On the dev box a 10 us poll cut bodytrack's keep cost from 25%
  to 9% (sweepers on the workers' SMT siblings); g1 has no SMT.
- The losers' cost is not in kept runs: bodytrack keeps ~240 runs in ~34k acquisitions, and
  with no backoff ~3800 at about the same cost.
- `--wait-stats` (`results/cxl_20261214_0158_waitstats`): with keep, bodytrack's and vips'
  global lock waits are unchanged (bodytrack 4x8 0.094 / 0.105 s summed over threads, longest
  208 / 189 us), barrier time too, but time blocked in cond waits grows 2.9 -> 12.5 s (4x8) /
  29.3 s (8x4), vips 8x4 0.43 -> 2.19 s: the work the waiters wait for arrives later, from a
  cause not yet measured (cond signals are published at once). The cost grows with the nodes
  per host (bodytrack 2.6x with 4 nodes, 5.3x with 8; across hosts, 1-2 nodes per host,
  1.1-1.2x). In the winners keep cuts the global waits (fluidanimate 66 -> 16-23 s, radiosity
  29 -> 17 s). Open; per-thread busy times (`w_busy_ms`) next.
- **g1copies completes now** (dedup 8x4 2.08x, was 13.9x; ferret 7.2x, was 11.8x or a
  timeout), but is still not a control for dedup, ferret and vips: real mutexes there are
  1.1-1.4x slower than on four hosts (ferret 0.55 against 0.39 s), the CPUs are oversubscribed.
- **Crossing hosts** (hosts / g1copies, per program, without keep): 1.00 +- 0.02 for ocean,
  water and bodytrack; fluidanimate 1.38-1.40, barnes 1.23-1.37, fmm 1.14 cost more across
  hosts; raytrace 0.81-0.90, volrend 0.89-0.94, streamcluster 0.91-0.96, radiosity 0.96-0.97 cost
  less (not examined; one guess: on g1 all four copies' traffic shares one host's link to the
  device).
  Over the 12: 2.44 / 2.36 (4x8) and 2.49 / 2.42 (8x4), i.e. crossing hosts costs ~3%.
