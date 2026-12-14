# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Status

`design.md` is the authoritative spec. It marks decisions as **Decided** (do not
change without reason), **Open** (must be settled before/while implementing), and
Future Work (out of scope for now).

Implemented so far (Phase 1 scaffold, C11 + CMake):
- `include/ncl/mem.h`, `src/mem.c`: memory-access layer. Optional injected device latency.
  Backends:
  - `uc`: the only backend with **really uncached** hot metadata. It comes from
    `kmod/ncl_uc.ko` and is verified at startup via the live PTE and load timing (see
    `kmod/README.md`). Data is cached and uses clflushopt.
  - `cached-flush`: metadata is ordinary cached memory with a flush around every access.
    NOT uncached. On the dev box it is a cost stand-in. On the CXL host it is the
    **recommended configuration**: there, 8-byte (partial) writes to CXL memory are capped at
    ~9M/s in total, and every hot-metadata write is a full line on cf (design.md §2,
    `docs/cxl_results.md` "Device concurrency"). It relies on §1's no-clean-writebacks
    assumption.
  - `emu`: software non-coherence. Each node's data view is private, and writeback and
    invalidate copy whole lines to and from the device. Metadata is physically WB but
    behaves as uncached, except the split layout's scan region (cached, private views):
    a store there writes back the node's whole line, including stale copies of words
    other nodes wrote, as hardware does (`--emu-word-wb`: the stored word only).
    `ncl_stress` checks the 2b announce invariant (`stale_announce`); `--grant-delay` and
    `--debug-no-grant-wait` show it catches the two-writer announce-line hazard
    (design.md §5) with `--debug-grant-line` (the old layout: grant in the announce line),
    and `--emu-wb-tear NS` (stored word first, rest of the line later: a torn line write)
    that the old layout loses grants. Use it to check correctness.
  - Multi-line metadata reads (scans, server poll) go through `ncl_uc_load_many` /
    `ncl_uc_scan_first`: batched on cached-flush (all flushes, one mfence, parallel loads;
    scans probe the first, hinted slot alone, then batch the rest; the `-Q batch|serial`
    alternatives were removed after measurement), serial with early exit elsewhere. Loads within a batch are
    unordered. 2b and the (c) chain issue the release's data writeback without a fence
    and rely on their fence before the handoff store (`-O on|off`). Notes and uc vs
    cached-flush measurements: `docs/backends.md`.
  - Metadata layout (`-U uniform|split`, `cfg.meta_split`): metadata lives in two regions,
    `meta` (single words: owner, grant slots, x/y, flag/turn, door/race, `succ[]`) and `scan`
    (the scanned, single-writer arrays: Lamport `b[]`, `present[]`, `announce[]`, server
    queue rings). Uniform gives both the backend's type. Split (uc, emu only) makes `scan`
    cached with explicit invalidate/writeback and batched reads. The `ncl_uc_*` calls pick
    the access pattern from the line's address. On emu the split scan region has per-node
    private views, and `--skip-meta-wb` / `--skip-meta-inv` must make stress FAIL (hybrid:
    mutex violations; server: hang caught by `--timeout`).
  - `coherent`: baseline.
- `include/ncl/submutex.h`: MCS submutex with local-waiter detection.
- `include/ncl/base.h`, `src/base.c`: Lamport (a), tournament (b), hybrid (d) per design §4d
  (race/door/present splitter, Aspnes reset), plus splitter and top-lock primitives shared
  with (e).
- `-a ak`: Anderson & Kim's bounded fast path (Distrib. Comput. 2001, Fig. 4) with our
  tournament and top Peterson lock as slow path and ENTRY 2. It reopens the fast path with O(1)
  accesses instead of the hybrid's `present[]` scan. Default `-F fair` = our fairness
  variant (the fast winner reopens only if no slow waiter is at the top lock; every slow
  releaser resets). `-F always` = as published (unfair). `-F` applies to ak only. Not
  model-checked; `docs/hybrid.md`.
- `-a aksrv`: (e) with AK's fast path; the home server runs AK's reset when its queue drains,
  while holding the top SLOW side. Not model-checked; `docs/hybrid.md`.
- `-a bakery` (design §4g, g3/g5/g6): flat bakery over all N with the choosing flag merged
  into the ticket (`slot[i]` = choosing bit 63 + ticket, one scan-region line each, single
  writer), ~4 rounds at any N on cf, FCFS. Waiters poll only their predecessor until its
  slot changes, then re-read the remaining blockers in one batch; spin then `sched_yield()`
  (FCFS convoys under oversubscription). `--debug-bakery 1|2` with `--bakery-delay` must
  FAIL. `--bakery-arity K` (g5b): a tree of K-way bakery nodes instead (fewer lines read per
  acquisition; the flat bakery hits the CXL device's read bandwidth at 16-32 nodes),
  released root to leaf (`--debug-bakery 4` = leaf first, must FAIL). Wait rule: classic
  (g3): once a blocker was seen not choosing after our ticket was visible, wait on its
  ticket only (`--debug-bakery 8` must FAIL; the spec's strict rule, `--bakery-wait strict`,
  was removed after measurement: never better).
  CSV columns `bakery_arity`, `bakery_wait` (always `classic`); sweep phases `bakery`, `kvbakery`, `bktree`,
  `kvbktree`, `bkhost` (multi-host questions: open loop below the
  device's read-bandwidth cap at 16-32 nodes; flat vs tree under injected latency `-L`). Not model-checked.
  Biased tournaments g7, g8 are not implemented.
- `-a tournament --retain --hot K` (design §4g g2, not model-checked): hot-slot subtree H
  (K slots) under a new root R, with g1 in the cold tree C. Cold nodes climb R only while
  `hot_mode` is set (read in C-top's entry-check batch); a node claims a slot (holding the
  lock) after 4 short reuse gaps, where g1's learned cap shows contenders meeting low
  (sticky) or it met a hot node at R; slots are freed only by their owner (cold share: R's
  turn and cold flag; lease piggybacked on global releases under `ncl_sub_trylock`;
  detach), with admission backoff and a crowd mark. `--hot-window`, `--hot-lease`, `--hot-admit cap|always`;
  `--debug-hot 1|2|4|8|16` must FAIL (ctests `hot_detects_*`). Sweep phases `g2bound`,
  `g2bypass` (`--hot-probe`: the bypass's cost alone), `g2`, `g2grp` (`ncl_bench --groups
  G[:adj|far|rand|ring]`: every lock has a fixed group of G contender nodes, all groups run
  at once; CSV column `groups`), `kvg2` (KV store). With
  per-lock algorithms (`--algmap`, `--mix-algs`), g1/g2 run on the tournament locks.
- `-a tournament --retain` (design §4g g1, not model-checked): prefix retention. A global
  release keeps the levels below the lowest one with a waiter (`kept_levels`, node-local); the
  next acquisition starts above them. Waiters on kept levels are found by the acquire check (default;
  `--retain-check release|none` for tests; both together were measured not to pay and removed) and a per-node sweeper thread (`--retain-poll`,
  `--retain-lease`, `--retain-max`), which drops only after try-locking the lock's submutex
  (the submutex is the lease; `ncl_sub_trylock`). The sweeper is required for liveness
  (cross-lock deadlock without it). Learned keep height, `--retain-probe` (default 16; 0 =
  keep depth-1 levels at every release): a waiter on level w caps the lock's kept levels at
  w-1, probed upward with exponential backoff; cap 0 skips the release check. Without it,
  many locks without reuse collapse (waiters wait for sweepers). Phase 1 and 2a, needs the submutex. `--debug-retain 1|2` and `--retain-poll off`
  must FAIL. `ncl_bench --active LIST`: only those nodes acquire (CSV column `active`; idle
  nodes back off in the detach barrier and are left out of the CPU-sharing check); sweep
  phases `g1bound` (go/no-go, measured: go) and `g1`; CSV columns `retain`, `ret_*_per_acq`. Phase 2b is deprioritized
  (no measured advantage): evaluate new locks in Phase 1 and 2a.
- `-a pthread`: reference baseline, a process-shared `pthread_mutex_t` (futex, i.e. coherent
  cross-node atomics) in the lock's metadata line. `-b coherent` and Phase 1 only (rejected
  elsewhere: on uc it would be x86 bus locks, meaningless for CXL); `-m` gives every thread
  direct access to the mutex.
- NUMA/CXL hosts (`docs/cxl_host.md`): `--mem-node N` binds the shared regions to node N
  with `mbind` and checks every page with `move_pages` (uc: the kmod's `nid=N` pool, checked
  per page). `--cpus LIST` (`src/cpus.c`) sets the CPUs for pinned threads; the default is
  the process affinity, so `numactl --cpunodebind` works. A warning is printed when pinned
  threads share CPUs or span NUMA nodes. `--wb clwb` uses clwb for writebacks; invalidates
  stay clflushopt. `NCL_MAX_NODES` is 64.
- Shared device across hosts (`docs/cxl_host.md` "Several hosts"): a devdax character device
  as the region file (`NCL_DEVICE=/dev/daxX.Y scripts/ncl_run.sh ...`, interposer `--dev
  PATH`; `src/mem.c`): regions rounded up to the device's alignment, the creator zeroes and
  writes back what it uses, no NUMA binding (`--mem-node`, if given, must be the device's
  target node), not with uc. A shared range onlined as system RAM (NUMA node) on several
  hosts is not shared (each kernel allocates its own pages) and is unsafe. `NCL_RUN_ID`
  (fresh per launch) is in the fingerprint, so nodes never attach to a previous run's state
  left in the device. Several hosts (target: g1-g4 sharing `/dev/dax0.0`): `NCL_HOSTS` = the
  other hosts' ssh destinations; `scripts/ncl_hosts.sh connect|sync|run|xhost|check`
  (one ssh connection per host, password once); `ncl_run.sh` with `NCL_HOSTS` splits the
  nodes into blocks per host (host 0 creates and runs node 0; the others via ssh,
  `NCL_NODE_RANGE`; a failure anywhere stops all). `ncl_xhost` (`bench/xhost.c`): device
  shared at the same offsets (`share`), cross-host store buffering (`sb`, `--weak` =
  positive control), round trip (`pingpong`); run `check` before any lock result. ctests
  `multihost_fake_*` fake the hosts on one (`scripts/fake_ssh.sh`). Run on g1-g4
  (stress, microbenchmark; `docs/cxl_results.md`); the interposer still runs all nodes in one
  process, so applications do not span hosts.
  On g1-g4 all 512 GB of `dax0.0` is the same memory on all four since 2026-12-10 (`ncl_hosts.sh
  map`, `ncl_xhost mark|find`; before, only the first 6 GB: `NCL_DEVICE_LIMIT=0x180000000`).
- `src/server.c`: lock servers (c) and fast-path server (e), Phase 1 (fixed home =
  hash % N). Message and reply bit layouts are in `src/server.h`. Nodes must call
  `ncl_node_detach()` (an all-nodes barrier) before servers stop. (d) and (e) are **not
  model-checked**, including two fixes added after measurement: the fast winner reopens only
  if no other node is present (strict scan of `present[]`; required for SAFETY: the splitter
  reset is check-then-act, and any cheaper reopen rule races a slow releaser's stale `door =
  OPEN`; (e)'s server holds a `present[N]` marker during its reset; `ncl_stress --reset-delay`
  widens the window and `--debug-unsafe-reopen` shows the race); the (e) server yields the SLOW side to a waiting fast winner. See
  design.md §4d/§4e. Implementation notes and measurements: `docs/hybrid.md`.
- Waits that depend on another thread (submutex handoff, server grants) spin and then
  `sched_yield()`, so oversubscribed runs make progress. The global algorithms' waits
  (`ncl_backoff`) yield on every 8th poll after 16 at the backoff cap, and on every poll once
  a yield took >= 10 us (another thread ran: the CPU is shared) (`--backoff-yield N`, 0 =
  never; `ncl_bench`, `ncl_kv`, `ncl_stress`, interposer): without yields, four ferret copies
  (35 threads pinned on 10 CPUs each) stalled for minutes on g1, a tournament waiter keeping
  the CPU of the threads that had been handed the locks it waited for (2026-12-11); every
  128th poll still stalls, every poll costs one-lock 32x2 cells 21-30% on g1
  (`results/cxl_20261211_0734_yieldn`), and a fixed every 8th made six concurrent emulated
  bakery stress runs (96 threads, 20 CPUs) > 6x slower (FCFS: every handoff waits for one
  descheduled thread), hence the switch on a shared CPU (on g1 the same as the fixed
  rule, `results/cxl_20261211_0908_yielda`).
- `include/ncl/lock.h`, `src/lock.c`: two-level lock. Modes: Phase 1, Phase 2a local handoff,
  and Phase 2b `NCL_MODE_HANDOFF` (`-M handoff`): gate + owner field per design §3.3 for
  (a)/(b)/(d). Defaults: announce before the gate (`-G before`; §3.5 alternative `inside`, the
  spec baseline) and adaptive `pick_waiter` (`-X adaptive`; `scan` = spec). For (c),
  `-M handoff` is a holder-to-waiter chain instead: the server publishes each request's
  predecessor in a per-lock `succ[]` ring, and the holder passes the lock by writing the
  successor's grant slot (REL to the server only when it finds none; hint bit in the grant,
  `-X scan` = always read; window `-R`, default 4N). (e) is rejected. Gate waiters
  poll a grant line of their own (`grant[P]`, meta region; `--wait own`, default) instead of the shared
  `owner` (`--wait owner`; a hot spot on CXL, `docs/cxl_results.md`), re-reading `owner`
  after 16, 32, 64, ... polls. `--ho grant,clear,skip|all|none` (default all that apply) shortens the
  handoff path: grant-only handoff with `owner` FREE/HELD, announce cleared at release,
  owner read before the gate (the gate is entered only to take a FREE lock). Not
  model-checked; notes and
  measurements in `docs/handoff.md`. Includes the no-submutex ablation and full or precise data
  writeback.
- `tests/stress.c`; `bench/microbench.c`: closed loop (default) or open loop (`-r RATE`, `-A
  poisson|uniform|onoff:PERIOD_US:FRAC`). Open-loop latency is measured from the scheduled
  time, so there is no coordinated omission. Throughput counts completions in the measured
  window, and arrivals that never started are reported as `unserved` (= saturated).
  `bench/hist.h` is a log-linear histogram (<=6.25% overestimate). `-C`/`-H` give CSV, and
  `scripts/sweep_load.sh` sweeps offered load. Skewed and phased access (design §6.2): one
  active node at a time is dominant; `--skew F` (open loop: it issues F of `-r`, the others
  share the rest) or `--bg-rate R` (closed loop: it runs closed loop, the others send Poisson
  traffic at R in total); `--phase US[:next|far|rand]` moves the role every US us. CSV
  columns `skew`, `bg_rate`, `phase`, `dom_frac`, `dom_lock_*`, `bg_lock_*`,
  `dom_phase_bins` (dominant completions per eighth of a phase: adaptation after a move);
  sweep phase `skew`.
- `include/ncl/cond.h`, `src/cond.c` (design §3.7, not model-checked): condition variables
  for NCL locks. Per cond var one scan-region line per node (`cfg.nconds`), a monotonic
  single-writer count of the node's wakeups; a wait snapshots the sum holding the lock,
  releases, blocks until the sum grows, reacquires; signal = broadcast. One poller per node
  and cond var, the rest sleep on a node-local futex. `ncl_stress --cond ring|pc`;
  `--debug-cond 1|2` and emu `-U split --skip-meta-inv|wb` must FAIL (ctests `cond_detects_*`,
  `emu_split_cond_detects_*`).
- `include/ncl/barrier.h`, `src/barrier.c` (design §3.8, not model-checked): barriers. Per
  barrier two scan-region lines per node (`cfg.nbarriers`; even/odd episodes), word = episode
  << 32 | the node's arrivals; arrival reads all lines for the current episode (nodes may skip
  episodes), waits until the episode's arrivals reach the count; one poller per node.
  `ncl_stress --barrier all|alt`; `--debug-barrier 1|2|4` and emu `-U split
  --skip-meta-inv|wb` must FAIL (ctests `barrier_detects_*`, `emu_split_barrier_detects_*`).
- Phase 2a local handoff: `NCL_MODE_LOCAL` (`-M local`, cap `-K`), for all variants; see
  `docs/local_handoff.md`. `--keep` (design §3.6, 2a only, not with g1/g2 or the servers): a
  release without a local waiter keeps the global lock; a per-node sweeper releases it when
  another node's fresh value appears in the lock's `want` line or after the lease. Requests go
  only to a keeper: the holder names its node in the lock's `keeper` line while the run keeps
  (cleared, with a fence, before the global release), and a waiting node's sweeper writes
  `want` every poll only while it reads another node there (announcing at every acquisition
  cost 2-12% where nothing was kept, CXL 2026-12-07 19:43)
  (`--keep-poll` 1 us, `--keep-lease` 200 us; 5 us cost raytrace 1.5x); each node's sweeper
  is pinned to a free SMT sibling of one of its worker CPUs (`--keep-pin sibling|none|cpus:LIST`,
  `cpus:` = node n's sweeper on LIST[n mod len], a placement test; without a free sibling
  (g1-g4: none) a CPU no worker uses, from the end of the list, and the interposer pins a
  program's threads beyond the N*T workers to CPUs no sweeper uses (they collided before
  2026-12-12: keep's application numbers until then are inflated; report `keep_sweeper_cpus`,
  and `yields`, `yield_shared_waits`, `yield_shared_cpus`: waits that found their CPU shared;
  interposer `--wait-stats`, measurement only: time waiting for the submutex and the global
  lock per acquisition (`ncl_thread.wait_stats`, `w_sub`, `w_glob`, `w_kept`: the node's
  sweeper requested the lock from a keeper during the wait), waits over 100 us / 1 ms, the
  longest, time blocked in our cond waits and barriers, time in releases, holding locks and
  in signals, the main thread's own (`w0_*`), and per thread busy / lifetime (`w_busy_ms`);
  report fields `w_*`); `--keep-wait sleep|pause`: the sweeper waits between polls with nanosleep (default) or a pause spin, which costs its SMT sibling less (dev box 256 locks: keep/no keep 0.92-0.95 vs 0.95-0.98; CXL 2026-12-07 23:00: pause really polls every 1 us while nanosleep(1 us) lasts ~3 us, so pause turns keep off in small groups (runs < 8 hits) and costs KV affinity at 1024 locks 12-24%; sleep stays the default); unpinned,
  runs ended when a node's sweeper happened to run: CXL node fairness 0.21 at 32x2; at 32x2
  the workers fill socket 0's cores, so some sweepers share other nodes' cores);
  `--keep-holder on` (off by default) also ends a run when the releasing holder sees a request
  (removes keep's batching under contention); backoff per lock and node after runs ended by a
  request with < 8 hits (`--keep-min-hits K`, 0 = never; the `keep` CSV column adds `/minhitsK` when not 8). `--debug-keep 1|2` must FAIL (ctests `keep_detects_*`). Interposer
  report `keep_*`; `--reuse-stats` (interposer, measurement only) reports how often the
  previous holder was the same node. CSV columns (`ncl_bench`, `ncl_kv`) `keep`, `keep_hit_frac`,
  `keep_want_revokes_per_acq`, `keep_lease_revokes_per_acq`; sweep phases `keep` (robust's
  locks, subsets and open parts, 2a) and `kvkeep` (kvrobust's cells), extra react+keep option
  sets `KEEP_EXT`; CSV column `keep_holder_ends_per_acq`. Not model-checked. `ncl_bench` reports per-node fairness (min/max completions) and
  takes `-B` for the base algorithms' spin backoff cap and `-Y next|sibling` for (c)/(e)
  server placement (sibling = SMT sibling of the node's worker; use it when servers must share
  cores, e.g. N=8 on this 10-core host). Always report fairness with
  throughput: Lamport's throughput at the default backoff comes with severe starvation.
- `bench/memconc.c` (`ncl_memconc`): aggregate throughput of T threads issuing one access
  pattern (uc/cf load, store, Dekker step, same-line load, full-line writeback, 8- vs
  64-byte movnti), to locate the uc ceiling on CXL; `docs/backends.md`, sweep phase `conc`.
- `-a reactive` (design §4f): per-lock switch between Lamport and the tournament on the
  rate of cross-node contention (`--react U:D[:W]`: up when >= U of the node's
  last 16 global acquisitions met another node, down when <= D of the last 64, after >= W
  acquisitions in tournament mode; a cost-weighted up rule (`cU:D`) and a retry-rate
  trigger (`+rA:T`) were measured and removed: neither fixed the 32x2 cells, which
  oscillate because the down rule sends them back to Lamport); suffix `+b[K]`: down-switch backoff, a node doubles its tournament
  dwell when a Lamport epoch ends in a switch up within K x W of its acquisitions (fixes
  the oscillating cells, as does a fixed dwell of 256; 32x2 L=64 does not oscillate: Lamport
  looks uncontended there but its rare retries cost ~100 us each); suffix `+tA:F`: latency
  trigger, up when the mean Lamport slow time (first retry or slow path to success, timed
  only when contended) over A acquisitions is >= F% of the lock's tournament acquisition
  time (EWMA kept in tournament mode; CSV columns `react_lam_slow_ns`, `react_tour_ns`);
  suffix `+k[N]`: the flat bakery as a third mode on locks with <= N participants (16),
  ladder Lamport <-> bakery <-> tournament, `mode` read in the bakery's admitting batch (design
  §4f); with `+k`: `+l[F]` switches bakery <-> tournament on the geometric mean
  acquisition time (>= F% of the other mode's, 110), `+f[N]` makes the bakery the bottom
  mode on locks with <= N participants (8); `+e[G]` (with +l, not in the default yet): after G +l windows
  that kept the mode, re-probe the other mode with its time forgotten, lost if its first 16
  acquisitions or the full window after them switch back; the gap is per lock (exponent in
  word 1 of the `mode` line, written by the holder; x2 per lost probe, up to 1024, /2 per
  won one; `+eG:M`: while judged, a probe is lost unless the probed mode's time is below M% of the old
  mode's (default: the +l threshold F; sweep phase `kvprobe`, open-loop KV, `REPROBE_EXT`); per-node gaps made 16 nodes probe
  8-12% of the time, robust 2026-12-05); without it a lock that left the bakery on a bad burst
  never measures it again (CXL domp1 2026-12-03 23:47, sweep phase `domp1`, CSV columns
  `react_l_reprobes`, `react_l_lost`, also in `ncl_kv`); ctests `stress_reactive_bak*`, sweep phases
  `react3`, `kvreact3` (base `REACT3_BASE`, without the bakery mode), CSV columns
  `react_tour_frac`, `react_bak_frac`, KV `bakery_acq_frac`; sweep phases `reactup`,
  `kvreactup`; default `12:4:64+t128:75+b16+k32+l110+f16` in the library and in sweeps
  (`REACT_BEST`, since 2026-12-10): on the pooled four-host device (sweep phases `poolreact`,
  `kvpoolreact`, `POOL_RX`) no cell below 0.90 (microbench) / 0.93 (KV) of the best of Lamport,
  the tournament and the flat bakery (Lamport / 16-hottest map / bakery in KV), against 0.29 /
  0.50 for the earlier `+k16+l110+f8`; the bakery mode up to 32 participants and the bakery
  as the bottom mode up to 16. Not run on the single-host expander, where `+k16+l110+f8` was
  tuned (2026-12-03; the flat bakery hit that device's read bandwidth at 32 nodes). Lamport's `y`
  holds INVALID while the tournament is active, so a Lamport fast-path acquisition needs no
  `mode` read; a slow-path success re-reads `mode`, and a tournament acquisition reads it
  in the root's entry check, ordered after the root's flag and turn (`ncl_fence_ll`;
  one batched round trip on cached-flush). Phase 1, 2a
  and 2b. Not model-checked. Sweep phase `kvreact`. `-a reactive --retain [--hot K]`
  (Phase 1 / 2a): the tournament mode is g1's tournament (with g2's hot subtree); `mode` is
  read in the entry check of the acquisition's last level (C's top or R), a stale acquisition
  releases everything at once, and a node drops its kept levels before any Lamport attempt
  (else deadlock: its sweeper cannot take the submutex). `--debug-react 64` (mode read before
  the climb) must FAIL. In sweeps `g2grp` and `kvg2`. It was the candidate default (k4); plain reactive is the
  default since 2026-12-06 (no SPLASH-2x or PARSEC program gains from g1/g2, and g2 loses at 16 nodes);
  react+g2 stays a reference in sweep phases `robust`, `kvrobust`, `apps`. Not model-checked.
- Lock metadata stride rule (`src/lock.c`, design §2.1): a per-lock line count (meta or scan
  region) that is a multiple of 8 gets 2 more lines; strides that are multiples of 512 B cost
  4-6% on the CXL host. `cfg.raw_layout` / `ncl_kv --raw-layout` turns it off.
- `include/ncl/data.h`, `src/data.c`: data maintenance layer (design §2.1), separate from the
  lock algorithms. A lock only reports "arrived" vs "local handoff" after acquiring and
  "departing" (with its fence before the handoff store) at release; the layer holds each
  lock's data context (registered range, run's dirty and fetched ranges) and the
  conservative and precise policies. Tracking is per lock, so data must stay bound to one
  lock; node-wide tracking for data moving between locks is future work.
- `bench/kv.c` (`ncl_kv`, `docs/kv.md`): YCSB-style KV store. Records striped over L locks
  in the data region, static node-local key index, workloads A/B/C/F, uniform or scrambled
  Zipfian keys, key-to-node affinity (`-F`), per-lock algorithm map (`--algmap top:H`: H
  hottest stripes on the tournament, the rest Lamport; library: `cfg.alg_per_lock`,
  `ncl_lock_set_alg`), precise data maintenance (`cfg.precise_data`,
  `ncl_acquire_ranges`: only the named ranges are invalidated; release hints mandatory)
  or `--full`. g1/g2 via `--retain`, `--hot K`; shared stripes `--share G[:adj|far|rand]`
  (affinity to the partition of a group of G nodes). Every read and the final state are verified; `--debug ...` knobs must FAIL
  on emu (ctests `kv_*`). Sweep phase `kv`.
- Applications over several hosts (not run on the hosts yet): `scripts/ncl_app_hosts.sh APP SIZE
  THREADS WORKDIR OPTS` runs one copy of the program per host (`NCL_HOSTS`), all sharing their
  locks in `NCL_DEVICE`: host 0 runs `--create` under `/bin/true`, then every copy runs with
  `--host k/NH` (nodes k*N/NH..., `-n` = nodes over all copies) and attaches (fingerprint:
  options without per-copy ones, plus `NCL_RUN_ID`), meets the others at a start barrier and
  waits for them at exit (`ncl_node_detach`: kept locks released). Mutexes map in init order
  (the same lock for the same mutex in every copy; mismatched numbers could deadlock across
  copies); static ones (first seen at their lock) by hash of module name and offset into the
  last 4096 locks (`static_locks`, `static_collisions`), other first-lock mutexes in timing
  order (`nondet_locks`, should be 0); pthread barriers per copy (a shared one would give one
  serial thread for all copies: bodytrack's `AckCmd` relies on it). Lock cost only, as on one
  host. One CSV row per copy (column `copy`); the run's time is the slowest copy's. dedup needs
  `dedup-chunk-lock-stripes` (below). ctest `ip_copies`. Copies on one host (a control):
  `NCL_SSH=scripts/fake_ssh.sh`, `NCL_COPY_CPUS` (copy k's `--cpus`, else all copies pin
  from the same CPUs), `NCL_COPY_WORK=1` (a work directory per copy). Sweep phase `appshosts`
  (`APPSH_NT` nodes x threads over all copies, `APPSH_ALGS`, `APPSH_MODES`, `APPSH_WHERE` =
  hosts / g1copies / g1: the copies across hosts, the same copies on this host, one program
  on this host; CSV columns `where`, `copy`). The copies each do the whole problem, so the
  shared locks see several times one program's lock traffic: crossing hosts = hosts vs
  g1copies. Inputs per copy in g1copies: ~1.4 GB at simlarge (dedup 193 MB each).
- `interpose/ncl_interpose.c` -> `build/libncl_interpose.so` (design §6.1): LD_PRELOAD
  pthread interposition, LiTL-style, for unmodified programs (SPLASH-2x / PARSEC).
  `NCL_OPTS="-a ALG -b cached-flush|uc -M phase1|local -n N -t T ..."` (g1/g2 tuning `--retain-*`, `--hot-*` as in `ncl_bench`); all N nodes live
  in the one process (`ncl_node_attach` once per node, `ncl_thread_init_node`; not emu, not
  the servers), threads mapped to nodes in creation order, block (`-t T` per node) or
  `--map rr`, pinned round-robin on `--cpus` unless `--nopin` (`--pin workers`: only the
  first N*T threads, the rest float on the list; slower on g1, 8.0 vs 4.5 s for ferret copies;
  report `floating`). SIGUSR1 prints every thread's state (lock awaited, queued or acquiring
  globally, its submutex queue node) and each awaited lock's node-local and shared state
  (`ncl_lock_debug`, `ncl_base_debug`). Normal/adaptive mutexes map by address to locks
  (pool `-l`); recursive/errorcheck/robust/pshared stay real. Each held lock needs its own
  submutex queue node (`ncl_acquire_q`). trylock fails only on the node's submutex
  (`ncl_try_acquire_q`; then waits for other nodes). Cond vars: ours (`--cond ncl`, default,
  pool `--conds` 1024, design §3.7); `--cond litl`: LiTL's aux-mutex scheme (sleep in the
  kernel; correct only within one host; sweep variant `react+litl`). SPLASH-2x barriers are
  mutex + cond var; `pthread_barrier_*` (bodytrack, canneal) are ours (`--barrier ncl`,
  default, pool `--barriers` 256, mapped at `pthread_barrier_init`; `--barrier real`). **Lock cost only:** lock state follows the non-coherent rules,
  program data is coherent and not maintained. `NCL_IP_EXE=name` keeps it inactive in
  other executables (run scripts). Report on stderr (`--stats FILE`). Test program
  `ncl_ip_test`, ctests `ip_*`. `--real`: real mutexes with the same thread placement (the
  baseline); the report has `setup_s` and `run_s` (time after setup: compare that).
  Mutexes are mapped at `pthread_mutex_init` (`--map-at init`, default: lock numbers follow
  the init order, so copies of a program on two hosts agree; static initialisers at their
  first lock), or at their first lock (`--map-at lock`: thread-timing order; the pool needs
  only the mutexes locked: fluidanimate initialises 3.0-6.9M and locks 54k-132k), or at
  init wrapped around the pool (`--map-at wrap`: lock = init number mod `-l`; deterministic
  with a normal pool, but mutexes `-l` inits apart share a lock: only for programs that never
  hold two mutexes at once; a thread locking a lock it already holds aborts; report
  `wrap_shared`; sweep `APPS_WRAP`, default fluidanimate). Measured (dev box, ASLR off, two
  runs): init and wrap give every locked mutex the same lock in both runs except dedup
  (81%: it inits per-chunk mutexes in worker threads); first-lock mapping 0-7% for dedup,
  radiosity, water_nsquared. Mapping at init costs ~40 ns per `pthread_mutex_init` (inside
  the program's run time: fluidanimate +5-8%); the table is prefaulted at setup. The
  library sets up a node's state of a lock at the node's first use (zero-filled mapping),
  so a large pool costs node memory only for the locks used. Report `mutex_inits`,
  `mutexes` (mapped), `mutexes_locked`; `--map-dump FILE` (address and lock per locked
  mutex, for comparing runs). `scripts/ncl_app.sh APP SIZE THREADS WORKDIR
  OPTS|plain` runs one SPLASH-2x program or PARSEC package (arguments from its
  `parsec/SIZE.runconf`) and prints a CSV row; sweep phase `apps` (`APPS`, `APPS_SIZE`,
  `APPS_NT`, `APPS_POOL`, `APPS_ALGS` with `tour+g1` / `tour+g2` / `react+g1` for g1 / g2 alone, `APPS_MODES`). PARSEC 3.0 (with SPLASH-2x, sim and native inputs) is in
  /scratch/simon/CXL/parsec (env `PARSEC`, default `../parsec/parsec-3.0` next to the repo);
  apply `scripts/parsec_patches/*.patch` (`patch -p1` in parsec-3.0; for GCC 9 / current
  glibc: fmm `gets`, fmm's tree-merge race (`fmm-remove-race`: `RemoveBoxFromGrid` removed a
  box another thread had turned into a parent, orphaning its children: rare hangs in
  `SetColleagues`, more frequent with slower locks), ferret `HUGE`, canneal's missing return, bodytrack/facesim C++98, x264
  `-no-pie`, OpenSSL docs; and for runs over several hosts, `dedup-chunk-lock-stripes`: a
  chunk's state is guarded by one of 1021 mutexes chosen by its SHA1 and initialised at
  startup, instead of a mutex per chunk initialised by whichever thread found it first, so
  mutexes map to the same locks in every run (two runs: 100% of 37.9k locked mutexes, against
  44% unpatched; output byte-identical), changing the program: rerun dedup's single-host
  numbers with it), then `bin/parsecmgmt -a build -p splash2x.APP|parsec.APP -c
  gcc-pthreads`. facesim and x264 still crash without the library; PARSEC's raytrace needs
  the X11 headers for Mesa. `scripts/parsec_pack.sh SIZE OUT.tar.gz splash|parsec|APP...`
  packs only the binaries, inputs and runconfs (simlarge: splash 7 MB, parsec 147 MB) for
  hosts without room for the tree; `APPS=splash` (or `parsec`) runs one group.
- Not yet implemented: home migration/NACK (2c), partial-write stress test (§5).

Emulated nodes are separate processes, launched by `scripts/ncl_run.sh` (no fork; preparing
for nodes on separate hosts). They share only a file (`/dev/shm/ncl.*`, the "device")
mapped at a fixed VA (`MAP_FIXED_NOREPLACE`) and, for `-b uc`, the driver (the launcher holds
its single open file and passes it as `NCL_UC_FD`). Every process gets the same command line
plus a role (`bench/harness.h`): `--query` (plan: node count, timeout), `--shm F --init`
(create and set up the region, write it back, exit), `--shm F --node I`. The creator stores a
fingerprint of the command line, and attaching nodes check it. Nodes meet at a start barrier
in the region (no shared clock), publish result blobs in reserved data-region slots, and node
0 reports. Running a binary without a role prints a pointer to the launcher.
Process-private memory is node-local memory.

## Build & test

```
cmake -S . -B build && cmake --build build -j   # -DNCL_STATS=OFF: counters compiled out (docs/backends.md)
cd build && ctest -j4                              # stress matrix + emu negative tests (via the launcher); uc skipped w/o driver
../scripts/ncl_run.sh ./ncl_stress -a hybrid -b emu -n 8 -t 2 -i 200000  # single stress run
../scripts/ncl_run.sh ./ncl_bench -a lamport -b uc -n 8 -s 2 -c 200      # closed loop
../scripts/ncl_run.sh ./ncl_bench -a lamport -b uc -n 8 -c 200 -r 500k   # open loop, Poisson
scripts/sweep_load.sh -b uc -n 8 -c 200 > sweep.csv     # latency vs offered load
```
Build and load the kernel module with `cd kmod && make && sudo insmod ncl_uc.ko`; the `uc`
ctests are skipped when it isn't loaded. Never fake uncached memory without saying so: if
the driver is unavailable, say which backend was used.
Under `emu`, `--skip-wb` and `--skip-inv` must make the stress test FAIL. ctest checks
this, to confirm the emulator really models missing cache maintenance.
Negative tests whose detection is probabilistic (`hot_detects_*`, `kv_emu_detects_no-dirty-wb`,
`reactive_bak_emu_detects_*`)
run through `scripts/ncl_detect.sh 5` (`NCL_DETECT`): detected if any of up to 5 attempts
fails. One attempt missed about half the time under `ctest -j4` load.

## What this project is

A family of mutual-exclusion locks for multi-node systems whose shared memory is
**cache-coherent within a node but NOT hardware-coherent across nodes** (target:
up to ~16 nodes sharing a CXL memory device, N kept as a parameter). Plus a phased
plan to evaluate them. Real CXL hardware is not required — an emulated NUMA setup
with explicit flushes / uncached remote memory (optionally with injected latency)
is acceptable.

## Non-negotiable invariants (the whole point of the design)

These constraints are what make the code correct on non-coherent memory. Violating
them silently reintroduces the bugs the design exists to avoid:

- **No cross-node atomics.** Cross-node algorithms use only plain loads and stores.
  Node-local coordination may use ordinary (coherent) atomics.
- **One aligned 8-byte store per message/state update.** Never rely on 64-byte line
  writes being atomic at the device. Anything a reader must observe consistently
  (payload + sequence/request ID) must fit in one 8-byte word.
- **Explicit cache management for cross-node visibility.** Writeback (`clwb` /
  `clflushopt` + `sfence`) before another node reads; invalidate before reading
  what another node wrote — unless the mapping is uncached.
- **Explicit fences** wherever uncached and cached accesses mix, and between a store
  and a later load whose order matters (Dekker/Peterson/Lamport patterns). Do not
  rely on memory-type ordering alone — keep fences even where x86 makes them
  redundant, for portability and model checking. Exception (user-approved
  2026-11-19): x86's load-load ordering may be relied on, through `ncl_fence_ll()`
  (`include/ncl/mem.h`), which is only a compiler barrier on x86 and an acquire fence
  elsewhere; always write it where the order matters. Likewise (user-approved 2026-12-02: a fence not
  needed on x86 is added only conditionally) `ncl_fence_acq()`: earlier loads before later
  loads and stores, a compiler barrier on x86 (TSO) and an acquire fence elsewhere. Use it
  only where every shared access since the last full fence was a load: the end of a lock
  acquisition (decided by a load), a scan before a store. Store -> load order and pending
  writebacks (release, Dekker) keep `ncl_fence()`.
- **Cached multi-writer variables each get their own cache line** (a writeback
  writes the whole line and can clobber a neighbor). Applies to read-mostly metadata
  like the lock-to-home map.
- **Compact cross-node messages use small indices, not pointers** (an 8-byte pointer
  can't share an 8-byte word with other fields). Servers bounds-check any
  index/offset before writing on a message's behalf.

## Platform assumptions from CXL 3.1 (design §1, §2 rule 3)

The spec is in `CXL-3.1-Specification.pdf` (untracked, not for git). The cached regions are
correct only if no caching agent issues *clean writebacks* of prefetched lines ("No Clean
Writebacks" bit, spec §2.4.4); "own cache line" means the host's writeback granularity
(may exceed 64 B). CXL.mem orders nothing across addresses (§3.3.11), so store-fence-load
patterns rely on the host's fence waiting until the write is visible to every host
(assumed: x86 promises it only within one host, and CXL separates "locally observed" from
"observed throughout the system"; design §1, Open: a cross-host store-buffering litmus test).
Multi-copy atomicity beyond that is not needed. Untorn aligned 8-byte words
are guaranteed by x86 and the CXL link but only *assumed* at the device. Partial writes
(`MemWrPtl`, byte enables) exist, but their atomicity is unspecified: packing single-writer
lines is low risk; multi-writer lines need verification on the target device. Measured on
the CXL host, partial writes (UC 8-byte stores, 8-byte movnti) are served at ~9M/s in total
while full-line writes scale to 150-180M/s, so packing does not pay there and hot metadata
should be cached with full-line writeback (design.md §2).

## Memory regions (design §2)

Keep the memory-access layer abstract so the backend (uncached mapping vs. explicit
flush vs. emulator) can change. Four kinds of state:

- **Hot metadata (uncached in the reference design; cached with full-line writeback on the measured CXL device, design §2):** owner fields, base-algorithm variables (Peterson
  `flag`/`turn`; Lamport `x`/`y`/`b[]`), announcement flags, queue slots, grant slots.
- **Read-mostly metadata (cached, staleness-detected):** lock-to-home map (refreshed
  on NACK via version number), static config.
- **Data (cached):** the data the locks protect. Written back when the global lock
  leaves a node, invalidated when it arrives. Two modes: conservative full
  writeback/invalidate, and precise caller-supplied ranges for both directions
  (`cfg.precise_data`: read/write set at acquire, dirty hints at release; used by the KV store).
- **Node-local (ordinary coherent memory):** submutexes, per-acquisition path info,
  local tail counters, handoff counts.

Address spaces: support both (1) same virtual address on all nodes (preferred;
`MAP_FIXED_NOREPLACE` reserved early, fail loudly if it collides) and (2) per-node
mapping where anything stored in shared memory referring to shared memory is an offset.

## Lock architecture (design §3)

Two-level hierarchy. Each global lock has a **node-local submutex** per node
(MCS-style or ticket, using coherent atomics, with local-waiter detection). A thread
takes its node's submutex first, so at most one thread per node contends globally and
the global algorithm always has exactly N participants indexed by node ID.

- **Local handoff (cohort passing):** on release, if the submutex has a waiter and the
  consecutive-local-handoff count is under a cap, pass both the submutex and global
  ownership locally without touching global state. Fence before handoff.
- **Thread-obliviousness is required:** global ownership belongs to the *node*, not the
  thread. Per-acquisition state needed at release (e.g. which path a hybrid took) lives
  **with the lock in node-local memory, never in thread-local storage.**
- **Cross-node handoff = gate + owner field:** the base algorithm is a short *gate* that
  protects a single uncached 8-byte **owner field** (`FREE` or a node ID). The base
  algorithm is NOT held across the critical section. Handoff is one 8-byte store to
  `owner`; waiters poll `owner` directly (no separate handoff flag). See the pseudocode
  in §3.3.

**Phase 1 mode (build/runtime option):** no gate, no owner field — the base algorithm
*is* held across the critical section (`acquire = base_lock`, `release = base_unlock`).

## Global algorithms (design §4)

Four variants over N node-indexed participants:
- **(a) Lamport's fast mutex** — ~2 serialized store-fence-load round trips uncontended;
  O(N) slow path; not starvation-free.
- **(b) Tournament of Peterson locks** — binary tree, ~log₂N round trips; starvation-free.
- **(d) Hybrid** — Lamport fast path, tournament fallback; records the path taken in
  node-local state. Fast-path reset rule is **Open** — specify and model-check first.
- **(c) Lock servers** — each lock has a home node with a background server thread.
  MPSC node-to-server queues (atomic FAA on a node-local tail to reserve a slot, publish
  via per-slot sequence number; capacity ≥ 2× locks-homed-here). Replies written directly
  to a request-named grant slot (index, bounds-checked; reply carries request ID so stale
  replies are ignored). Supports home migration (only while held, version-bumped;
  stale requests get NACK-with-new-home).

## Correctness & evaluation (design §5–6)

- **Model checking** (GenMC, or TLA+ modeling writeback/invalidation) for base algorithms
  under the memory rules, the gate+owner+announce protocol, hybrid reset, and the
  lock-server queues/migration.
- **Runtime stress:** each lock guards a counter + checksum, inject random delays, check
  invariants after millions of acquisitions. Run per phase.
- **Workloads:** SPLASH/PARSEC via LiTL-style pthread interposition
  (https://github.com/multicore-locks/litl), a YCSB-driven KV store (modifiable → precise
  dirty-range hints), and a parameterized microbenchmark (closed- and open-loop).
- **Phases:** Phase 1 (base, no handoff) → ablation (no submutex) → Phase 2a (local
  handoff) → 2b (local + cross-node) → 2c ((c) migration). Implement and evaluate in
  this order.

## Working in this repo

- When adding code, build structure around the invariants above and keep the memory-access
  layer (map/writeback/invalidate/fence) behind an abstraction so the backend can swap.
- Resolve the **Open** items in `design.md` explicitly (and model-check where the spec
  says to) rather than picking a default silently.
- Keep Phase 1 vs handoff, and uncached vs cached-with-flush backends, selectable at
  build or runtime — the evaluation depends on comparing them.
