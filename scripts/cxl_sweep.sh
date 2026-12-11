#!/usr/bin/env bash
# Evaluation sweep for a NUMA host with a CXL memory node (docs/cxl_host.md).
#
# Usage: scripts/cxl_sweep.sh [PHASE...]        (default: preflight p1 2a 2b base open)
#
# Defaults cover what still wins somewhere on CXL (docs/cxl_results.md): cf only,
# algorithms tournament, Lamport and the server (ALGS), and in 2b the server chain
# (GATE_ALGS). Hybrid, AK, fastsrv and aksrv lost to one of those three in every
# measured regime, and gate-based 2b never beat Phase 1 tournament; setting ALGS and
# GATE_ALGS to the full lists (ALL_VARIANTS, ALL_GATE_ALGS below) brings them back.
# Phases abl, own and ho answered their questions (results/cxl_2026111*); they stay
# for reruns but are not in the default.
#   preflight  check placement (CPUs, mem node, uc pool node) and stop on mismatch
#   p1         Phase 1, closed loop, ALGS, main configs, all (N,T)
#   abl        Phase 1 ablation: uc uniform + clflushopt (the dev-box default), N=8,16 (done)
#   2a         Phase 2a local handoff (-M local), T=3
#   2b         Phase 2b cross-node handoff (-M handoff, defaults --wait own, --ho all), GATE_ALGS
#   base       coherent baselines: tournament and pthread (+ no-submutex) on CXL and DRAM
#   open       open loop (Poisson) at N=16, T=1, offered load scaled to CXL capacity
#   locks      Phase 1 with L locks chosen uniformly per acquisition (-l), ALGS, N=16,32
#   ho         2b shorter handoff path (--ho none | grant,clear | all = grant,clear,skip), gate algorithms,
#              with Phase 1 tournament and the server chain as references, L=1 and 256 (done)
#   own        2b waiters: shared owner word vs own announce line (--wait), gate algorithms (done)
#   dram       main uc configs with metadata on DRAM: RELOAD THE DRIVER WITH nid=0 FIRST
#   mt         multi-threaded nodes (the deployment case): 2a / 2b / server chain vs Phase 1,
#              tournament and Lamport, at T>1. Four parts, tagged in the config column:
#              cap (local-handoff cap -K, 16x3, L=1), locks (L = 1..256, 16x3), open (open
#              loop, 16x3, L=1 and 256) and nt (threads per node: MT_NT, L=1 and 256)
#   kv         KV store (ncl_kv, docs/kv.md) at KV_NT (16x3), cf, 2a: per-lock algorithm map
#              (top:H hottest stripes on the tournament, rest Lamport; H=0 all Lamport, H=L
#              all tournament) vs the server chain; key skew x node affinity; precise vs
#              full data maintenance; open loop. Parts tagged in the config column.
#   kvreact    KV store with the reactive lock (-a reactive, --react REACT_THR) against the
#              fixed maps (all Lamport, 16 hottest on the tournament, all tournament) and the
#              server chain: Zipf 0.99, uniform, Zipf 0.99 + affinity 0.9; L=64, 1024; open loop
#   kviso      reactive lock: mechanism vs policy. The reactive lock pinned to the oracle map
#              (--algmap top:16 --react off) vs the fixed map and reactive 12:4:64; pinned
#              all-tournament / all-Lamport vs the fixed ones (per-path overhead). KV, Zipf
#              0.99 and uniform, L=1024 (+ L=64 Zipf), closed loop and open loop 1-6M
#   kvbase     KV store: coherent baselines vs the non-coherent locks, all on MEMNODE.
#              Coherent: pthread mutex per stripe (-m: no submutex; and with it), tournament
#              and reactive (2a); cf: reactive 12:4:64 and the 16-hottest map (2a). Zipf 0.99
#              L=1024 and 64, uniform L=1024; open loop up to KVBASE_RATES
#   klayout    KV, 16x3 cf: why the reactive lock's Lamport path costs ~6% on CXL. Uniform
#              L=1024: fixed Lamport (45-line blocks, padded to 46 and 48, plain 2-line), reactive
#              pinned to Lamport with [mode][x][y] vs [x][y][mode] blocks; Zipf L=1024:
#              16-hottest map vs reactive 12:4:64 in both layouts (closed, open 6M)
#   kstride    KV, uniform keys, L=1024, 16x3 cf 2a: throughput vs the stride between lock
#              metadata blocks (lines per lock x 64 B), via --pad-lines: fixed per-lock layout
#              (45 lines +0..6, 56, 64), reactive pinned to Lamport xy-first (48 +0..3, 64),
#              plain Lamport (2 lines padded to 3, 8, 16, 17, 32, 48, 49, 64)
#   kfix       KV, L=1024, 16x3 cf 2a: the stride rule (default) vs --raw-layout. Uniform:
#              fixed Lamport (45 meta lines: only the scan stride changes, 16 -> 18 lines),
#              plain Lamport, reactive pinned to Lamport (48 -> 50); Zipf: 16-hottest map,
#              reactive 12:4:64; open loop 6M for the map and the reactive lock
#   conc       ncl_memconc: aggregate throughput of T threads issuing one access pattern
#              (uc load/store/fence/Dekker, same-line load, full-line clwb, 8- vs 64-byte
#              movnti) on uc (pool on MEMNODE), cf on MEMNODE and cf on CPUNODE (DRAM)
#   open2b     open loop at N=16, T=1: 2b (--ho all and none, -X adaptive vs scan) vs
#              Phase 1 and the server chain, L=1 and 256; plus closed-loop L=256 rows
#              for the cost of -X scan when uncontended
#   bakery     flat merged bakery (-a bakery, design §4g g5/g6) vs tournament, Lamport and
#              reactive (REACT_BEST). Parts in the config column: nt (BAKERY_NT, L=1 and 256,
#              Phase 1 and 2a), locks (MT_MAIN, L=4,16,64, 2a), open (MT_MAIN, 2a, L=1 at
#              MT_RATES1 and L=256 at MT_RATES256), t1 (BAKERY_T1_NT, Phase 1: per-acquisition
#              cost, worst case) and poll_pred / poll_all (predecessor polling vs re-reading
#              every blocker, --bakery-poll)
#   kvbakery   KV store at KV_NT, 2a: -a bakery vs the fixed maps (all Lamport, 16 hottest on
#              the tournament, all tournament), reactive (REACT_BEST) and the server chain;
#              Zipf 0.99 (L=64, 1024), uniform, Zipf 0.99 + affinity 0.9; open loop at KV_RATES
#   bktree     k-ary bakery tree (--bakery-arity BKTREE_K; 0 = flat) vs the tournament and
#              Lamport, Phase 1 and 2a only. Parts: nt (BAKERY_NT, L=1 and 256), t1
#              (BAKERY_T1_NT, Phase 1), locks (MT_MAIN, L=4,16,64, 2a), open (MT_MAIN, 2a,
#              L=1 at MT_RATES1, L=256 at MT_RATES256). Arities >= N are skipped (= flat).
#              CSV column bakery_arity.
#   kvbktree   KV store at KV_NT, 2a: bakery at each BKTREE_K vs the Lamport map, the 16-hottest
#              map and reactive (REACT_BEST); uniform, Zipf 0.99, Zipf 0.99 + affinity 0.9, L=1024
#   react3     the bakery as reactive's third mode (--react ...+k[+l][+f]): reactive (REACT3_BASE)
#              without and with each suffix in REACT3_KS, and react+g2 (ROB_K slots) without
#              and with each in REACT3_G2_KS, against Lamport, the tournament and the flat
#              bakery; REACT3_NT x ROB_LOCKS, Phase 1 and 2a. CSV columns react_tour_frac,
#              react_bak_frac.
#   kvreact3   the same in the KV store (2a, REACT3_KV_NT, ROB_KV_KEYS, L = 64 and 1024,
#              workload A) against the Lamport map, the 16-hottest map and the flat bakery;
#              CSV column bakery_acq_frac
#   poolreact  reactive's rule on the pooled multi-host device (g1-g4; run with NCL_HOSTS): the
#              default (REACT_BEST) against the suffixes in POOL_RX on POOL_RX_BASE, with
#              Lamport, the tournament and the flat bakery as references. Parts: locks
#              (POOL_RX_NT x ROB_LOCKS, Phase 1 and 2a) and sub (one / near2 / far4 at
#              POOL_RX_SUB_NT, think 0 and 2 us, 2a, one lock). CSV column react names the rule.
#   kvpoolreact  the same in the KV store (2a, POOL_RX_KV_NT, ROB_KV_KEYS, L = 64 and 1024,
#              workload A) against the Lamport map, the 16-hottest map, the flat bakery and
#              bakery + keep; reactive + keep for each suffix in POOL_RX_KEEP; open loop at
#              KV_NT, Zipf 0.99, L = 1024, POOL_RX_RATES
#   bkhost     flat bakery vs bakery trees for multi-host targets (2a, -K 64), with the
#              tournament and Lamport (and reactive in part open) as references. Part open
#              (BKH_OPEN_NT x BKH_OPEN_LOCKS, Poisson at BKH_RATES, below the flat bakery's
#              read-bandwidth cap): does its lock latency stay flat in N when the device is
#              not saturated? Trees at BKH_OPEN_K. Part lat (closed loop, BKH_LAT_NT x
#              BKH_LAT_LOCKS): injected device latency -L at each BKH_LAT ns (charged once
#              per access or batch) for slower fabrics (switch hop); trees at BKH_LAT_K.
#              Arities >= N are skipped. CSV columns bakery_arity, dev_lat_ns.
#   g1bound    go/no-go for prefix retention (design §4g g1): only a subset of the N nodes
#              acquires (ncl_bench --active), tournament with Lamport and reactive
#              (REACT_BEST) as references, Phase 1 and 2a, L=1, think time G1_THINK ns, at
#              G1_NT. Sets (config column): one {0}, near2 {0,1}, far2 {0,N/2}, near4 {0-3},
#              far4 {0,N/4,N/2,3N/4}. Bounds = the tournament over just the levels g1 would
#              still climb: bound1 (-n 2, node 0 alone: root only), bound2 (-n 2), bound4
#              (-n 4). g1's ceiling: one -> bound1, far2 -> bound2, far4 -> bound4; near2
#              and near4 meet at the leaves, where g1 retains nothing.
#   g1         prefix retention (-a tournament --retain, design §4g g1) at the g1bound
#              subsets (one, far2, far4, near2) against the plain tournament, reactive
#              (REACT_BEST) and the bounds, now on the same CPUs as the subset they bound
#              (--cpus: the bound's node k runs where the subset's k-th node runs). Variants
#              G1_VARIANTS (retain = defaults: acquire check, learned keep height;
#              retain_always = keep at every
#              release; retain_acq = explicit acquire check), Phase 1
#              and 2a, L=1, think G1_THINK, at G1_NT. Part all (think 0): every node active,
#              L = 1, 16, 256: what retention costs when contended or spread over many locks.
#              CSV columns retain, ret_*_per_acq.
#   g2bound    go/no-go for the hot-slot subtree (design §4g g2). At G2_NT, Phase 1 and 2a,
#              L=1, think G1_THINK: references at the g1 subsets (one, near2, far2, near4,
#              far4) for the tournament, reactive (REACT_BEST) and g1 (--retain); every node
#              on the tournament (all). Bounds (config tag@N, N = the subset's node count):
#              tournaments over just the levels a g2 path climbs, cold side idle, on the
#              CPUs of the subset they model: hot1_k2 (-n 4 --active 0; one), hot2_k2 (-n 4
#              --active 0,1; near2), hot2_k4 (-n 8 --active 0,2: placed, meet at H's top;
#              near2), hot4_k4 (-n 8 --active 0-3; near4). Cold-path cost (one extra level):
#              cold1 (-n 2N --active 0; vs one), coldall (-n 2N --active 0..N-1; vs all).
#   g2         hot-slot subtree (-a tournament --retain --hot K, design §4g g2) at G2_NT,
#              Phase 1 and 2a, L=1, think G1_THINK, at the subsets one, near2, far2, near4,
#              far4: tournament, reactive (REACT_BEST), g1 (--retain) and g1+g2 for each K in
#              G2_SLOTS; part all (think 0): every node at L = 1, 16, 256 (tournament, g1,
#              g1+g2). CSV columns hot, hot_path_frac, hot_r_frac, hot_*_per_acq.
#   kvg2       KV store (ncl_kv) with g1 and g2 at KVG2_NT, cf, 2a, L=1024, workload A: the
#              Lamport map (top:0), the 16-hottest tournament map, reactive (REACT_BEST), all
#              tournament, all g1 (--retain), all g1+g2 per G2_SLOTS, and the 16-hottest map
#              on g1 and on g1+g2 (rest Lamport), reactive with g1 / g1+g2 in its
#              tournament mode. Keys (KVG2_KEYS): uniform, Zipf 0.99, Zipf
#              0.99 + affinity 0.9 per node, and shared stripes (--share G:adj|far|rand:
#              affinity 0.9 to the partition of the node's group of G). CSV columns share,
#              retain, hot, ret_*_per_tacq, hot_*.
#   g2grp      contender groups (ncl_bench --groups): every node busy, each lock contended
#              by a fixed group of G nodes, all groups at once, G2GRP_LPG locks per group, at
#              G2GRP_NT, Phase 1 and 2a, think G2GRP_THINK. Groups (G2GRP_GROUPS): G:adj
#              (siblings), G:far (spread), G:ring (overlapping windows, each node in G),
#              all = one group of N. Lamport, reactive (REACT_BEST), tournament, g1
#              (--retain) and g1+g2 per G2_SLOTS, and reactive with g1 / g1+g2 in its
#              tournament mode (-a reactive --retain [--hot K]). CSV column groups.
#   robust     robustness of the default, plain reactive (REACT_BEST), against Lamport, the
#              tournament, the flat bakery, the bakery tree K2, tournament + g2 and react+g2
#              (-a reactive --retain --hot ROB_K, the earlier candidate: no application gains
#              from it and it loses at 16 nodes, cxl_results 2026-12-06). Parts: locks (ROB_NT x
#              ROB_LOCKS, Phase 1 and 2a), t1 (ROB_T1_NT, Phase 1, L=1 and 256), the g1/g2
#              subsets one / near2 / far2 / near4 / far4 (ROB_NT with N >= 8, think
#              ROB_THINK, Phase 1 and 2a), open (MT_MAIN, 2a, L=1 and 256 at MT_RATES1 /
#              MT_RATES256)
#   skew       skewed and phased access (design §6.2; ncl_bench --bg-rate, --skew, --phase):
#              one dominant node runs closed loop, the other nodes send Poisson background
#              traffic. Variants: Lamport, the tournament, the flat bakery, reactive
#              (REACT_BEST), tournament + g2 and react+g2 (ROB_K slots). Parts: dom (static
#              dominant node, background SKEW_BG in total, L = 1 and 16, Phase 1 and 2a, at
#              SKEW_NT), phase (the dominant node moves every SKEW_PHASES us to the next or a
#              far node, background SKEW_PHASE_BG, L=1, Phase 1 and 2a), open (MT_MAIN, 2a,
#              L=1, open loop at SKEW_RATES with the dominant node issuing SKEW_F of it,
#              static or moving every 1 ms to a far node). CSV columns skew, bg_rate, phase,
#              dom_frac, dom_lock_*, bg_lock_*, dom_phase_bins
#   domp1      skew's gap in Phase 1 (2026-12-03 20:59): one lock, a dominant node (closed
#              loop) and background traffic DOMP1_BG, at DOMP1_NT, DOMP1_SECS s per run: the
#              flat bakery, the tournament, reactive (REACT_BEST), with each re-probe
#              variant in REPROBE_EXT, and with the bakery mode up to 32 nodes (+k32+e8). CSV columns react_t_ns,
#              react_bak_ns, react_l_evals, react_l_to_bak, react_l_to_tour, react_probe_up,
#              react_l_reprobes. First run 2026-12-03 23:47 (without +e): locks stuck in
#              the tournament on a stale bakery time; +e added for that
#   kvprobe    the re-probe's tail in the KV store's open loop (2026-12-05 22:25: +e8 tripled
#              the p99 near saturation): KV_NT, Zipf 0.99, L=1024, 2a, KV_RATES, reactive
#              (REACT_BEST) and with each REPROBE_EXT (+eG[:M]: M = the probe's margin). CSV
#              columns react_l_reprobes, react_l_lost, react_l_to_bak, react_l_to_tour
#   appshosts  the programs (APPS) across hosts (NCL_HOSTS, NCL_DEVICE): one copy per host
#              sharing their locks (scripts/ncl_app_hosts.sh, interposer --host), at APPSH_NT
#              (nodes x threads per node over ALL copies; N a multiple of the copies), with
#              real mutexes (--real) and APPSH_ALGS in APPSH_MODES. Each case runs three ways
#              (APPSH_WHERE): hosts (the copies on their hosts), g1copies (the same copies on
#              this host, each on CPUs of its own: the control for crossing hosts) and g1 (one
#              program with all N*T threads on this host, region on the device). Column
#              where; one row per copy (column copy). The copies do the whole problem each, so
#              they put several times one program's lock traffic on the shared locks: compare
#              hosts with g1copies for the cost of crossing hosts.
#   apps       SPLASH-2x programs (APPS, input APPS_SIZE) through the pthread interposition
#              library (scripts/ncl_app.sh; all nodes in one process, block thread map),
#              at APPS_NT: real pthread mutexes unpinned (plain) and with our thread
#              placement (--real), then APPS_ALGS (default: Lamport, the tournament, the
#              flat bakery, reactive (REACT_BEST), tour+g2 and react+g2 with ROB_K slots;
#              also tour+g1, react+g1: g1's retention alone; react+keep, tour+keep,
#              bakery+keep: keeping the global lock between local runs, design §3.6, 2a only:
#              with APPS_MODES including phase1 their phase1 rows are skipped; react+litl:
#              reactive with LiTL's condition variables, the kernel's, instead of ours;
#              react+realbar: reactive with the real pthread barriers, for bodytrack and
#              canneal; react+maplock: reactive with mutexes mapped at their first lock,
#              the mapping before 2026-12-08, instead of at pthread_mutex_init) in
#              APPS_MODES (default Phase 1 and 2a).
#              Lock cost only: the
#              programs' data stays in coherent memory on the CPU node; lock state on
#              MEMNODE. Needs PARSEC (default ../parsec/parsec-3.0 next to the repo) with the
#              programs built (gcc-pthreads, scripts/parsec_patches applied) and their
#              inputs (SPLASH-2x programs and PARSEC packages); scripts/parsec_pack.sh packs
#              just those. APPS=splash or APPS=parsec runs one group. Hung runs: after
#              APP_TIMEOUT s (600) the library prints a thread dump into the kept log
#              (apps_work/APP.SIZE.T/fail.*.log); APPS_OPTS=--check adds the mutual-exclusion
#              check. CSV columns from scripts/ncl_app.sh -H; compare run_s (time after the
#              library's setup).
#   keep       keep (design §3.6, --keep, 2a only) in the microbenchmark: reactive, the
#              tournament and the flat bakery with and without keep, Lamport as a reference;
#              robust's parts locks, subsets (one ... far4) and open, 2a only. CSV columns keep,
#              keep_hit_frac, keep_want_revokes_per_acq, keep_lease_revokes_per_acq
#   kvkeep     keep in the KV store: kvrobust's cells for the Lamport map, the 16-hottest map,
#              the bakery and reactive, the last two also with keep; open loop at KV_NT.
#              keep and kvkeep also run reactive + keep with each option set in KEEP_EXT
#              (@ = space), e.g. "--keep-pin@none --keep-holder@on" (summary label
#              react+keep[nopin], react+keep[holder])
#   regress    the same microbenchmark and KV cells with the binaries under test (BENCH, KV;
#              config suffix :new) and reference binaries (BENCH_REF, KV_REF, required, e.g.
#              a worktree of the previous commit; suffix :ref), alternating per cell (order
#              swapped every rep): robust's locks part at REG_NT ("8x3 16x3 32x2") x
#              REG_LOCKS ("1 16 256") x Phase 1 / 2a x Lamport, tournament, reactive, flat
#              bakery; KV 2a at REG_KV_NT ("16x3"), workload A, uniform and zipf 0.99, L = 64
#              and 1024, --algmap top:16 and reactive.
#   kvrobust   KV store, 2a, at ROB_KV_NT: workloads A and B x ROB_KV_KEYS x L = 64, 1024,
#              for the Lamport map, the 16-hottest map, reactive (the default), the bakery,
#              the 16-hottest map on g1+g2 and react+g2; open loop at KV_NT (Zipf 0.99, L=1024, KV_RATES)
#   reactup    reactive's switch rules at each RUP_THR (default: 12:4:64 with the down-switch
#              backoff +b16, alone and with the latency trigger +tA:F; the cost rule, the
#              rate trigger and the backoff were measured 2026-12-01 22:18 / 22:48 / 23:43),
#              with Lamport and the tournament; robust's locks cells. CSV columns react,
#              react_switches, react_lam_slow_ns, react_tour_ns
#   kvreactup  the same in the KV store (2a, ROB_KV_NT, ROB_KV_KEYS, L = 64 and 1024, workload
#              A) with the Lamport map and the 16-hottest map as references
#   g2bypass   cost of g2's root bypass (design §4g g2 (a)): the tournament with --hot-probe
#              (one more line, hot_mode, never set, read in the root's entry-check batch) vs
#              the plain tournament, back to back, at G2_NT, Phase 1 and 2a, think
#              G2BYPASS_THINK: every node at L = 1, 16, 256, and the subsets one, far2.
#              CSV column hot_probe.
#
# One CSV per phase in $OUT (default results/cxl_<date>/), each row prefixed by
# rep and config name; failures and warnings go to $OUT/errors.log. Runs are
# sequential (one uc experiment at a time) and repetitions are interleaved.
#
# env: OUT, BENCH, REPS (2), SECS (1), WARMUP (0.2), CS (200), BACKOFF (16),
#      ALGS ("tournament lamport server"), GATE_ALGS ("server"; -M handoff),
#      OPEN_ALGS (= ALGS),
#      NCL_HOSTS, NCL_DEVICE (and NCL_DEVICE_LIMIT): run every cell over several hosts
#      sharing a devdax device (scripts/ncl_run.sh; MEMNODE = the device's target node;
#      only cached-flush configurations: uc is refused on a dax device),
#      MEMNODE (2: CXL), CPUNODE (0: the socket the device hangs off),
#      NT ("4x1 8x1 16x1 32x1 4x3 8x3 16x3"), OWN_NT ("4x1 8x1 16x1 32x1 16x3"),
#      CFGS ("cf_clwb"; add uc_split_clwb for uc),
#      LOCKS ("1 4 16 64 256"), LOCKS_NT ("16x1 32x1"),
#      HO_NT ("4x1 16x1 32x1 16x3"), HO_LOCKS ("1 256"), HO_OPTS ("none grant,clear all"), RUN_TIMEOUT (120 s per run), WB (clwb),
#      MT_MAIN ("16x3"), MT_CAPS ("8 16 64 256"), MT_LOCKS ("1 4 16 64 256"), MT_NT ("4x3 16x2 16x3 16x4 32x2"),
#      MT_RATES1 / MT_RATES256 (mt open loop at L=1 / 256),
#      KVBASE_RATES ("2000k 6000k 10000k 15000k 20000k"), REACT_THR ("12:4 6:4:256 4:4:256 4:2:1024"), KV (build/ncl_kv), KV_NT ("16x3"), KV_RATES ("1000k 2000k 4000k 6000k 8000k"),
#      CONC_T ("1 2 4 8 16 24 32 48 60"), CONC_SECS (1), MEMCONC (build/ncl_memconc),
#      RATES1 / RATES256 (open2b offered loads at L=1 / L=256), OPEN2B_N (16),
#      BAKERY_NT ("4x3 8x3 16x2 16x3 32x2"), BAKERY_T1_NT ("16x1 32x1"),
#      BAKERY_POLL_NT ("16x3 32x2"), REACT_BEST ("12:4:64+t128:75+b16+k32+l110+f16"), REACT3_BASE ("12:4:64+t128:75+b16"), BKTREE_K ("0 2 4 8"),
#      BKWAIT_K ("0 2 4"), BKH_OPEN_NT ("16x3 32x2"), BKH_OPEN_LOCKS ("64 256"),
#      BKH_RATES ("500k 1000k 2000k 3000k"), BKH_OPEN_K ("0 4 8"), BKH_LAT_NT ("4x3 4x8 16x3"),
#      BKH_LAT_LOCKS ("1 16 256"), BKH_LAT ("0 250 500 1000"), BKH_LAT_K ("0 2 4"), REACT3_KS ("+k +k+l +k+f +k+l+f"),
#      REACT3_G2_KS ("+k+l+f"), REACT3_NT, REACT3_KV_NT ("4x3 8x3 16x3"),
#      G1_NT ("16x1 16x3 32x2"), G1_THINK ("0 2000 10000"),
#      G1_VARIANTS ("retain retain_always")
set -uo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
BENCH=${BENCH:-$ROOT/build/ncl_bench}
LAUNCH=$ROOT/scripts/ncl_run.sh # one process per node (ncl_bench, ncl_kv)
OUT=${OUT:-$ROOT/results/cxl_$(date +%Y%m%d_%H%M)}
REPS=${REPS:-2}
SECS=${SECS:-1}
WARMUP=${WARMUP:-0.2}
CS=${CS:-200}
BACKOFF=${BACKOFF:-16}
MEMNODE=${MEMNODE:-2}
CPUNODE=${CPUNODE:-0}
# Nodes run several threads (T>1) in the deployment; T=1 makes every handoff
# cross-node and is a worst case only (NT="... 16x1" to include it).
NT=${NT:-"4x3 8x3 16x2 16x3 32x2"}
OWN_NT=${OWN_NT:-"4x1 8x1 16x1 32x1 16x3"} # phase own
LOCKS=${LOCKS:-"1 4 16 64 256"}             # phase locks
LOCKS_NT=${LOCKS_NT:-"16x3 32x2"}
HO_NT=${HO_NT:-"4x1 16x1 32x1 16x3"}         # phase ho
HO_LOCKS=${HO_LOCKS:-"1 256"}
HO_OPTS=${HO_OPTS:-"none grant,clear all"}
RUN_TIMEOUT=${RUN_TIMEOUT:-120}
CONC_T=${CONC_T:-"1 2 4 8 16 24 32 48 60"} # phase conc
CONC_SECS=${CONC_SECS:-1}
MEMCONC=${MEMCONC:-$ROOT/build/ncl_memconc}
RATES1=${RATES1:-"25k 50k 100k 200k 300k 400k 450k"}             # phase open2b, L=1
RATES256=${RATES256:-"250k 500k 1000k 1500k 2000k 2500k 3000k"} # phase open2b, L=256
OPEN2B_N=${OPEN2B_N:-16} # open2b is the T=1 (worst-case) study; mt covers T>1
OPEN_T=${OPEN_T:-3}       # phase open: threads per node
BAKERY_NT=${BAKERY_NT:-"4x3 8x3 16x2 16x3 32x2"} # phase bakery, part nt
BAKERY_T1_NT=${BAKERY_T1_NT:-"16x1 32x1"}       # phase bakery, part t1
BAKERY_POLL_NT=${BAKERY_POLL_NT:-"16x3 32x2"}   # phase bakery, parts poll_pred / poll_all
REACT_BEST=${REACT_BEST:-12:4:64+t128:75+b16+k32+l110+f16}                # reactive threshold in bakery / kvbakery
BKTREE_K=${BKTREE_K:-"0 2 4 8"}                  # phases bktree / kvbktree: bakery arities (0 = flat)
REACT3_BASE=${REACT3_BASE:-12:4:64+t128:75+b16}   # phases react3 / kvreact3: reactive without the bakery mode
REACT3_KS=${REACT3_KS:-"+k +k+l +k+f +k+l+f"}    # phases react3 / kvreact3: bakery-mode suffixes
REACT3_G2_KS=${REACT3_G2_KS:-"+k+l+f"}           # the same, with g2
# Phases poolreact / kvpoolreact (pooled device, 2026-12-10 kvkeep: the bakery is best at
# 16 nodes even at L=1024 and at 32 nodes with 64 locks, where +k16 keeps it out):
# +k32 lets 32 nodes use the bakery mode, +f16 makes it the bottom mode up to 16 nodes,
# +e8 re-probes the other mode. The first entry is the default's suffix.
POOL_RX_BASE=${POOL_RX_BASE:-12:4:64+t128:75+b16}
POOL_RX=${POOL_RX:-"+k16+l110+f8 +k32+l110+f8 +k16+l110+f16 +k32+l110+f16 +k32+l110+f16+e8"}
POOL_RX_KEEP=${POOL_RX_KEEP:-"+k16+l110+f8 +k32+l110+f16"}
POOL_RX_NT=${POOL_RX_NT:-"8x3 16x3 32x2"}
POOL_RX_SUB_NT=${POOL_RX_SUB_NT:-"16x3 32x2"}
POOL_RX_KV_NT=${POOL_RX_KV_NT:-"16x3 32x2"}
POOL_RX_RATES=${POOL_RX_RATES:-"1000k 2000k 4000k"}
REACT3_NT=${REACT3_NT:-"4x3 8x3 16x3"}           # phase react3 (+k is off above 16 nodes)
REACT3_KV_NT=${REACT3_KV_NT:-"4x3 8x3 16x3"}     # phase kvreact3
BKH_OPEN_NT=${BKH_OPEN_NT:-"16x3 32x2"}           # phase bkhost, part open
BKH_OPEN_LOCKS=${BKH_OPEN_LOCKS:-"64 256"}
BKH_RATES=${BKH_RATES:-"500k 1000k 2000k 3000k"}  # 32x2 flat: 3M/s x 62 lines = 186M line reads/s
BKH_OPEN_K=${BKH_OPEN_K:-"0 4 8"}
BKH_LAT_NT=${BKH_LAT_NT:-"4x3 4x8 16x3"}           # phase bkhost, part lat (4 nodes: C5022-sized)
BKH_LAT_LOCKS=${BKH_LAT_LOCKS:-"1 16 256"}
BKH_LAT=${BKH_LAT:-"0 250 500 1000"}               # injected ns per device access
BKH_LAT_K=${BKH_LAT_K:-"0 2 4"}
G1_NT=${G1_NT:-"16x1 16x3 32x2"}                 # phase g1bound
G1_THINK=${G1_THINK:-"0 2000 10000"}             # phases g1bound, g1: closed-loop think time, ns
G2_NT=${G2_NT:-"16x1 16x3 32x2"}                 # phases g2bound, g2bypass
G2BYPASS_THINK=${G2BYPASS_THINK:-"0 2000"}       # phase g2bypass
G2_SLOTS=${G2_SLOTS:-"2 4"}                      # phases g2, kvg2: hot slots K
KVG2_NT=${KVG2_NT:-"16x3 32x2"}                  # phase kvg2
ROB_K=${ROB_K:-4}                                # phases robust, kvrobust: react+g2's hot slots
ROB_NT=${ROB_NT:-"4x3 8x3 16x3 32x2"}            # phase robust, parts locks / sub
ROB_LOCKS=${ROB_LOCKS:-"1 4 16 64 256"}          # phase robust, part locks
ROB_T1_NT=${ROB_T1_NT:-"16x1 32x1"}              # phase robust, part t1 (Phase 1)
ROB_THINK=${ROB_THINK:-"0 2000"}                 # phase robust, part sub
ROB_KV_NT=${ROB_KV_NT:-"16x3 32x2"}              # phase kvrobust
KEEP_EXT=${KEEP_EXT:-}                           # phases keep, kvkeep: extra react+keep option sets
DOMP1_NT=${DOMP1_NT:-"16x3 32x2"}                # phase domp1
DOMP1_BG=${DOMP1_BG:-"0 30k 100k 200k"}          # phase domp1: background req/s in total
DOMP1_SECS=${DOMP1_SECS:-2}                      # phase domp1: seconds per run
REPROBE_EXT=${REPROBE_EXT:-"+e8 +e8:90"}         # phases domp1, kvprobe: re-probe suffixes,
REPROBE_BASE=${REPROBE_BASE:-12:4:64+t128:75+b16+k16+l110} # inserted between this and +f8
# SPLASH-2x, then the PARSEC programs that take locks (dev box, simlarge 4x2: fluidanimate
# 6M acquisitions/s, streamcluster 0.6M/s plus trylock barrier spins, dedup, bodytrack,
# vips 0.1-0.2M/s, ferret 8k/s; blackscholes, canneal, swaptions ~none; facesim and x264
# crash with GCC 9 without the library; PARSEC's raytrace (not SPLASH-2x's) needs the X11
# headers for Mesa).
# APPS: program names, or the groups "splash" and "parsec" (default: both).
APPS_SPLASH="barnes fmm ocean_cp ocean_ncp radiosity raytrace volrend water_nsquared water_spatial"
APPS_PARSEC="fluidanimate streamcluster dedup bodytrack vips ferret"
APPS=${APPS:-"splash parsec"}
APPS=${APPS//splash/$APPS_SPLASH}
APPS=${APPS//parsec/$APPS_PARSEC}
APPS_SIZE=${APPS_SIZE:-simlarge}                 # phase apps: PARSEC input size
APPS_NT=${APPS_NT:-"4x4 8x4 16x2"}               # phase apps: nodes x threads per node
APPS_ALGS=${APPS_ALGS:-"lamport tour bakery react tour+g2 react+g2"} # phase apps: lock variants
APPS_MODES=${APPS_MODES:-"phase1 local"}         # phase apps: -M modes for our locks
APPSH_NT=${APPSH_NT:-"4x8 8x4"}                  # phase appshosts: nodes x threads/node, all copies
APPSH_ALGS=${APPSH_ALGS:-"react react+keep"}     # phase appshosts: lock variants (as APPS_ALGS)
APPSH_MODES=${APPSH_MODES:-local}                # phase appshosts: -M modes
APPSH_WHERE=${APPSH_WHERE:-"hosts g1copies g1"}  # phase appshosts: where each case runs
APPS_OPTS=${APPS_OPTS:-}                         # phase apps: extra library options for our locks
                                                 # (e.g. --check: abort on a mutual-exclusion violation)
APPS_POOL=${APPS_POOL:-262144}                   # phase apps: max mutexes (library -l; mapped
                                                 # at pthread_mutex_init: simlarge dedup inits
                                                 # 144600)
APPS_WRAP=${APPS_WRAP:-fluidanimate}             # phase apps: programs mapped with --map-at
                                                 # wrap (init number mod pool): fluidanimate
                                                 # inits 3.03M mutexes at 8 threads, 4.33M at
                                                 # 16, 6.93M at 32 (locks 54k-132k, never two
                                                 # at once); an exact pool would need inits x
                                                 # lock size (reactive 5.5 KB at 16 nodes)
SKEW_NT=${SKEW_NT:-"16x3 32x2"}                  # phase skew, parts dom / phase
SKEW_BG=${SKEW_BG:-"0 100k 400k"}                # phase skew, part dom: background req/s in total
SKEW_PHASES=${SKEW_PHASES:-"100 1000 10000 100000"} # phase skew, part phase: phase length, us
SKEW_PHASE_BG=${SKEW_PHASE_BG:-100k}             # phase skew, part phase: background req/s
SKEW_RATES=${SKEW_RATES:-"500k 1000k"}           # phase skew, part open: offered req/s
SKEW_F=${SKEW_F:-"0.5 0.9"}                      # phase skew, part open: dominant share
# phases reactup, kvreactup: the bit-count rule alone, with a fixed long dwell, and with
# the down-switch backoff (+b[K]: double a node's dwell when a Lamport epoch ends in a
# switch up within K x 64 of its acquisitions), alone and with the rate trigger
RUP_THR=${RUP_THR:-"12:4:64+b16 12:4:64+t64:75+b16 12:4:64+t128:75+b16 12:4:64+t128:100+b16 12:4:64+t256:100+b16"}
ROB_KV_KEYS=${ROB_KV_KEYS:-"-d@uniform -z@0.99 -z@0.99@-F@0.9 -z@0.99@-F@0.9@--share@2:adj"}
G2GRP_NT=${G2GRP_NT:-"16x3 32x2"}                # phase g2grp
G2GRP_GROUPS=${G2GRP_GROUPS:-"1:adj 2:adj 2:far 2:ring 4:adj 4:far 8:adj all"} # phase g2grp
G2GRP_LPG=${G2GRP_LPG:-1}                        # phase g2grp: locks per group
G2GRP_THINK=${G2GRP_THINK:-"0 2000"}             # phase g2grp: closed-loop think time, ns
# phase kvg2: key distributions (@ = space)
KVG2_KEYS=${KVG2_KEYS:-"-d@uniform -z@0.99 -z@0.99@-F@0.9 -z@0.99@-F@0.9@--share@2:adj -z@0.99@-F@0.9@--share@2:far -z@0.99@-F@0.9@--share@2:rand -z@0.99@-F@0.9@--share@4:adj"}
G1_VARIANTS=${G1_VARIANTS:-"retain retain_always"} # phase g1: retention variants (g1_variant)
KV=${KV:-$ROOT/build/ncl_kv}
KV_NT=${KV_NT:-16x3}
# U:D[:W]: up when >= U of the last 16 contended; down when <= D of the last 64, after
# >= W acquisitions on the tournament (default 64)
KVBASE_RATES=${KVBASE_RATES:-"2000k 6000k 10000k 15000k 20000k"}
REACT_THR=${REACT_THR:-"12:4 6:4:256 4:4:256 4:2:1024"}
KV_RATES=${KV_RATES:-"1000k 2000k 4000k 6000k 8000k"}
MT_MAIN=${MT_MAIN:-16x3} # mt parts cap, locks, open
MT_CAPS=${MT_CAPS:-"8 16 64 256"}
MT_LOCKS=${MT_LOCKS:-"1 4 16 64 256"}
MT_NT=${MT_NT:-"4x3 16x2 16x3 16x4 32x2"}
MT_RATES1=${MT_RATES1:-"100k 250k 500k 750k 1000k 1250k"}
MT_RATES256=${MT_RATES256:-"500k 1000k 2000k 3000k 4000k 5000k 6000k"}
WB=${WB:-clwb} # writeback instruction of the main configs (clflushopt for hosts without clwb)

NUMA=(numactl --cpunodebind="$CPUNODE" --membind="$CPUNODE")
COMMON=(-s "$SECS" -W "$WARMUP" -c "$CS" -B "$BACKOFF" -C)
ALL_VARIANTS="tournament hybrid ak server fastsrv aksrv lamport"
ALL_GATE_ALGS="lamport tournament hybrid ak server" # -M handoff (server = chain)
ALL_ALGS=${ALGS:-"tournament lamport server"}
GATE_ALGS=${GATE_ALGS:-"server"}
OPEN_ALGS=${OPEN_ALGS:-$ALL_ALGS}

# Main configurations: name -> ncl_bench options.
declare -A CFG=(
  [uc_split_clwb]="-b uc -U split --wb $WB --mem-node $MEMNODE"
  [cf_clwb]="-b cached-flush --wb $WB --mem-node $MEMNODE"
)
# Default cf only: uc (really uncached) was slower in every phase of the 2026-11-12/13
# sweeps and hits an aggregate ceiling at low contention (docs/cxl_results.md, "Many
# locks"). CFGS="uc_split_clwb cf_clwb" brings uc back; phase dram is uc regardless.
MAIN_CFGS=${CFGS:-cf_clwb}
for c in $MAIN_CFGS; do [ -n "${CFG[$c]+x}" ] || { echo "cxl_sweep: unknown config $c" >&2; exit 1; }; done

mkdir -p "$OUT"
ERR=$OUT/errors.log
die() { echo "cxl_sweep: $*" | tee -a "$ERR" >&2; exit 1; }

# One run: append "rep,cfg,<csv row>" to $1. Aborts the sweep on a placement
# warning (threads spanning NUMA nodes or sharing CPUs): the data would be wrong.
run() {
  local csv=$1 rep=$2 cfg=$3; shift 3
  local o e
  e=$(mktemp)
  o=$(timeout "$RUN_TIMEOUT" "${NUMA[@]}" "$LAUNCH" "${RUNBIN:-$BENCH}" "$@" 2>"$e")
  local rc=$?
  if grep -q WARNING "$e"; then
    cat "$e" >>"$ERR"
    rm -f "$e"
    die "placement warning in: $* (see $ERR)"
  fi
  if [ $rc -ne 0 ] || [ -z "$o" ]; then
    # stdout too: a KV check failure is only in its CSV row (errors column)
    { echo "FAILED rc=$rc: $*"; cat "$e"; [ -z "$o" ] || echo "stdout: $o"; } >>"$ERR"
  else
    echo "$rep,$cfg,$o" >>"$csv"
  fi
  rm -f "$e"
}

header() { [ -s "$1" ] || echo "rep,config,$("$BENCH" -H)" >"$1"; }

preflight() {
  command -v numactl >/dev/null || die "numactl not installed"
  [ -x "$BENCH" ] || die "$BENCH not built"
  local want o
  want=$(cat /sys/devices/system/node/node"$CPUNODE"/cpulist)
  if [ -n "${NCL_HOSTS:-}" ]; then
    # Several hosts on a shared devdax device (ncl_run.sh NCL_HOSTS, NCL_DEVICE): no uc
    # there; check the region is the device and the hosts take part.
    [ -n "${NCL_DEVICE:-}" ] || die "NCL_HOSTS needs NCL_DEVICE"
    local nh=$(($(wc -w <<<"$NCL_HOSTS") + 1))
    o=$("${NUMA[@]}" "$LAUNCH" "$BENCH" -a tournament -b cached-flush --wb "$WB" --mem-node "$MEMNODE" \
        -n "$nh" -s 0.5 -W 0.1 2>&1) || die "multi-host preflight run failed: $o"
    echo "$o" | grep -E '^(mem|cpus):'
    echo "$o" | grep -q "mem_node=$MEMNODE(devdax)" || die "region is not on the dax device (node $MEMNODE)"
    echo "preflight OK ($nh hosts, $NCL_DEVICE) -> $OUT"
    return
  fi
  o=$("${NUMA[@]}" "$LAUNCH" "$BENCH" -a tournament -b uc --mem-node "$MEMNODE" -n 2 -s 0.5 -W 0.1 2>&1) ||
    die "uc preflight run failed: $o"
  echo "$o" | grep -E '^(mem|cpus):'
  echo "$o" | grep -q "^cpus: $want\$" || die "pinned CPUs are not node $CPUNODE's ($want)"
  echo "$o" | grep -q "mem_node=$MEMNODE(bound)" || die "shared regions not bound to node $MEMNODE"
  echo "$o" | grep -q "meta_memtype=UC" || die "uc metadata is not UC"
  if [ "${EXPECT_POOL:-$MEMNODE}" != any ]; then
    echo "$o" | grep -q "uc_pool_node=${EXPECT_POOL:-$MEMNODE}" ||
      die "uc pool is not on node ${EXPECT_POOL:-$MEMNODE} (insmod ncl_uc.ko nid=...)"
  fi
  echo "preflight OK -> $OUT"
}

nt_split() { N=${1%x*}; T=${1#*x}; }

p1() {
  local csv=$OUT/p1.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in $NT; do nt_split "$nt"
    for a in $ALL_ALGS; do for c in $MAIN_CFGS; do
      # cached-flush has no split layout; server placement: dedicated cores (-Y next)
      run "$csv" "$rep" "$c" -a "$a" -n "$N" -t "$T" ${CFG[$c]} "${COMMON[@]}"
    done; done
  done; done
}

abl() {
  local csv=$OUT/abl.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in 8x1 16x1; do nt_split "$nt"
    for a in $ALL_ALGS; do
      run "$csv" "$rep" uc_uniform_clflushopt -a "$a" -n "$N" -t "$T" -b uc -U uniform \
        --wb clflushopt --mem-node "$MEMNODE" "${COMMON[@]}"
      run "$csv" "$rep" uc_split_clflushopt -a "$a" -n "$N" -t "$T" -b uc -U split \
        --wb clflushopt --mem-node "$MEMNODE" "${COMMON[@]}"
    done
  done; done
}

p2a() {
  local csv=$OUT/2a.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in $NT; do nt_split "$nt"
    [ "$T" -gt 1 ] || continue
    for a in $ALL_ALGS; do for c in $MAIN_CFGS; do
      run "$csv" "$rep" "$c" -a "$a" -n "$N" -t "$T" -M local -K 64 ${CFG[$c]} "${COMMON[@]}"
    done; done
  done; done
}

p2b() {
  local csv=$OUT/2b.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in $NT; do nt_split "$nt"
    for a in $GATE_ALGS; do for c in $MAIN_CFGS; do
      run "$csv" "$rep" "$c" -a "$a" -n "$N" -t "$T" -M handoff ${CFG[$c]} "${COMMON[@]}"
    done; done
  done; done
}

base() {
  local csv=$OUT/base.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in $NT; do nt_split "$nt"
    for node in "$MEMNODE" "$CPUNODE"; do
      run "$csv" "$rep" "coherent_n$node" -a tournament -n "$N" -t "$T" -b coherent --mem-node "$node" "${COMMON[@]}"
      run "$csv" "$rep" "coherent_n$node" -a pthread -n "$N" -t "$T" -b coherent --mem-node "$node" "${COMMON[@]}"
      run "$csv" "$rep" "coherent_n${node}_nosub" -a pthread -n "$N" -t "$T" -m -b coherent --mem-node "$node" "${COMMON[@]}"
    done
  done; done
}

p2b_own() {
  # --wait owner (design §3.3) vs own (grant in the waiter's announce line),
  # interleaved; T=1 makes every handoff cross-node (docs/handoff.md).
  local csv=$OUT/own.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in $OWN_NT; do nt_split "$nt"
    for a in lamport tournament hybrid ak; do for c in $MAIN_CFGS; do for w in owner own; do
      run "$csv" "$rep" "$c" -a "$a" -n "$N" -t "$T" -M handoff --wait "$w" ${CFG[$c]} "${COMMON[@]}"
    done; done; done
  done; done
}

many_locks() {
  # Phase 1 with L independent locks (each its own metadata lines, data block and,
  # for servers, home = hash % N); contention per lock falls as L grows, so the
  # uncontended paths (Lamport/hybrid/AK fast path) and per-lock footprint show.
  local csv=$OUT/locks.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in $LOCKS_NT; do nt_split "$nt"
    for l in $LOCKS; do for a in $ALL_ALGS; do for c in $MAIN_CFGS; do
      run "$csv" "$rep" "$c" -a "$a" -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
    done; done; done
  done; done
}

p2b_ho() {
  # --ho options (docs/handoff.md "Shorter handoff path"), interleaved, plus the
  # references they are measured against: Phase 1 tournament and the server chain.
  local csv=$OUT/ho.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in $HO_NT; do nt_split "$nt"; for l in $HO_LOCKS; do
    for c in $MAIN_CFGS; do
      run "$csv" "$rep" "$c" -a tournament -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      run "$csv" "$rep" "$c" -a server -n "$N" -t "$T" -l "$l" -M handoff ${CFG[$c]} "${COMMON[@]}"
      for a in lamport tournament hybrid ak; do for h in $HO_OPTS; do
        run "$csv" "$rep" "$c" -a "$a" -n "$N" -t "$T" -l "$l" -M handoff --ho "$h" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
  done; done; done
}

open_loop() {
  local csv=$OUT/open.csv; header "$csv"
  local rates=${RATES:-"25k 50k 100k 150k 200k 250k 300k 400k"}
  for rep in $(seq "$REPS"); do
    for a in $OPEN_ALGS; do for c in $MAIN_CFGS; do for r in $rates; do
      run "$csv" "$rep" "$c" -a "$a" -n 16 -t "$OPEN_T" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
    done; done; done
  done
}

dram() {
  # Same uc configs with metadata and data on the CPU node's DRAM: the CXL share.
  EXPECT_POOL=$CPUNODE MEMNODE=$CPUNODE preflight
  local csv=$OUT/dram.csv; header "$csv"
  for rep in $(seq "$REPS"); do for nt in 8x1 16x1; do nt_split "$nt"
    for a in $ALL_ALGS; do
      run "$csv" "$rep" uc_split_clwb_dram -a "$a" -n "$N" -t "$T" -b uc -U split --wb clwb \
        --mem-node "$CPUNODE" "${COMMON[@]}"
    done
  done; done
}

mt() {
  # Multi-threaded nodes. Variants: Phase 1 references, cohort passing (2a) and
  # cross-node handoff (2b, --ho all default) for the tournament and Lamport, and
  # the server chain. Config column: <cfg>:<part>.
  local csv=$OUT/mt.csv; header "$csv"
  local V_CLOSED=("-a tournament" "-a lamport" "-a server"
                  "-a tournament -M local" "-a lamport -M local"
                  "-a tournament -M handoff" "-a lamport -M handoff" "-a server -M handoff")
  local V_CAP=("-a tournament -M local" "-a lamport -M local" "-a tournament -M handoff"
               "-a lamport -M handoff" "-a server -M handoff")
  local V_OPEN=("-a tournament" "-a lamport" "-a tournament -M local"
                "-a tournament -M handoff" "-a lamport -M handoff" "-a server -M handoff")
  local V_NT=("-a tournament" "-a tournament -M local" "-a tournament -M handoff"
              "-a lamport -M handoff" "-a server -M handoff")
  local v MN MT
  MN=${MT_MAIN%x*}; MT=${MT_MAIN#*x}
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for k in $MT_CAPS; do for v in "${V_CAP[@]}"; do
      run "$csv" "$rep" "$c:cap" $v -K "$k" -n "$MN" -t "$MT" -l 1 ${CFG[$c]} "${COMMON[@]}"
    done; done
    for l in $MT_LOCKS; do for v in "${V_CLOSED[@]}"; do
      run "$csv" "$rep" "$c:locks" $v -n "$MN" -t "$MT" -l "$l" ${CFG[$c]} "${COMMON[@]}"
    done; done
    for l in 1 256; do
      local rates=$MT_RATES1; [ "$l" = 256 ] && rates=$MT_RATES256
      for r in $rates; do for v in "${V_OPEN[@]}"; do
        run "$csv" "$rep" "$c:open" $v -n "$MN" -t "$MT" -l "$l" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
    for nt in $MT_NT; do nt_split "$nt"; for l in 1 256; do for v in "${V_NT[@]}"; do
      run "$csv" "$rep" "$c:nt" $v -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
    done; done; done
  done; done
}

kv() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kv.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c l h w v
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C)
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    # map: how much does a per-lock choice gain? (H=0 all Lamport, H=L all tournament)
    for w in A B; do for l in 64 1024; do
      local hs="0 1 4 16 64"; [ "$l" = 64 ] || hs="$hs $l"
      for h in $hs; do
        [ "$h" -le "$l" ] || continue
        run "$csv" "$rep" "$c:map" -w "$w" -l "$l" --algmap "top:$h" -M local ${CFG[$c]} "${KC[@]}"
      done
      run "$csv" "$rep" "$c:map" -w "$w" -l "$l" -a server -M handoff ${CFG[$c]} "${KC[@]}"
    done; done
    # skew x affinity, L=1024, workload A
    for v in "-d uniform" "-z 0.9" "-z 0.99"; do for f in 0 0.9; do
      for h in 0 16 1024; do
        run "$csv" "$rep" "$c:skew" $v -F "$f" -l 1024 --algmap "top:$h" -M local ${CFG[$c]} "${KC[@]}"
      done
      run "$csv" "$rep" "$c:skew" $v -F "$f" -l 1024 -a server -M handoff ${CFG[$c]} "${KC[@]}"
    done; done
    # precise vs full data maintenance (all tournament)
    for l in 64 1024; do for d in "" --full; do
      run "$csv" "$rep" "$c:data" -l "$l" --algmap "top:$l" -M local $d ${CFG[$c]} "${KC[@]}"
    done; done
    # open loop, L=1024, workload A, Zipf 0.99
    for r in $KV_RATES; do
      for h in 0 16 1024; do
        run "$csv" "$rep" "$c:open" -l 1024 --algmap "top:$h" -r "$r" ${CFG[$c]} "${KC[@]}"
      done
      run "$csv" "$rep" "$c:open" -l 1024 -a server -M handoff -r "$r" ${CFG[$c]} "${KC[@]}"
    done
  done; done
}

kvreact() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvreact.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c l v t r
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C)
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for v in "-z 0.99" "-d uniform" "-z 0.99 -F 0.9"; do for l in 64 1024; do
      for m in "--algmap top:0" "--algmap top:16" "--algmap top:$l"; do
        run "$csv" "$rep" "$c:closed" $v -l "$l" $m -M local ${CFG[$c]} "${KC[@]}"
      done
      for t in $REACT_THR; do
        run "$csv" "$rep" "$c:closed" $v -l "$l" -a reactive --react "$t" -M local ${CFG[$c]} "${KC[@]}"
      done
      run "$csv" "$rep" "$c:closed" $v -l "$l" -a server -M handoff ${CFG[$c]} "${KC[@]}"
    done; done
    for r in 1000k 2000k 4000k 6000k; do
      run "$csv" "$rep" "$c:open" -l 1024 --algmap top:16 -M local -r "$r" ${CFG[$c]} "${KC[@]}"
      for t in $REACT_THR; do
        run "$csv" "$rep" "$c:open" -l 1024 -a reactive --react "$t" -M local -r "$r" ${CFG[$c]} "${KC[@]}"
      done
      run "$csv" "$rep" "$c:open" -l 1024 -a server -M handoff -r "$r" ${CFG[$c]} "${KC[@]}"
    done
  done; done
}

kviso() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kviso.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c r v
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local)
  local PIN="-a reactive --react off"
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for v in "--algmap top:16" "$PIN --algmap top:16" "-a reactive --react 12:4:64" \
             "--algmap top:1024" "$PIN --algmap top:1024"; do
      run "$csv" "$rep" "$c:closed" -z 0.99 -l 1024 $v ${CFG[$c]} "${KC[@]}"
    done
    for v in "--algmap top:16" "$PIN --algmap top:16" "-a reactive --react 12:4:64"; do
      run "$csv" "$rep" "$c:closed" -z 0.99 -l 64 $v ${CFG[$c]} "${KC[@]}"
    done
    for v in "--algmap top:0" "$PIN --algmap top:0" "--algmap top:1024" "$PIN --algmap top:1024"; do
      run "$csv" "$rep" "$c:closed" -d uniform -l 1024 $v ${CFG[$c]} "${KC[@]}"
    done
    for r in 1000k 2000k 4000k 6000k; do
      for v in "--algmap top:16" "$PIN --algmap top:16" "-a reactive --react 12:4:64"; do
        run "$csv" "$rep" "$c:open" -z 0.99 -l 1024 $v -r "$r" ${CFG[$c]} "${KC[@]}"
      done
    done
  done; done
}

kfix() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kfix.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T v raw
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local -l 1024 ${CFG[cf_clwb]})
  for rep in $(seq "$REPS"); do for raw in "" --raw-layout; do
    for v in "--algmap top:0" "-a lamport" "-a reactive --react off --algmap top:0"; do
      run "$csv" "$rep" uniform -d uniform $v $raw "${KC[@]}"
    done
    for v in "--algmap top:16" "-a reactive --react 12:4:64"; do
      run "$csv" "$rep" zipf -z 0.99 $v $raw "${KC[@]}"
    done
  done
  for v in "--algmap top:16" "-a reactive --react 12:4:64"; do
    run "$csv" "$rep" open6M -z 0.99 -r 6000k $v "${KC[@]}"
  done; done
}

kstride() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kstride.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T p
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local -d uniform -l 1024 --raw-layout ${CFG[cf_clwb]})
  for rep in $(seq "$REPS"); do
    for p in 0 1 2 3 4 5 6 11 19; do   # 45..51, 56, 64 lines
      run "$csv" "$rep" fixed --algmap top:0 --pad-lines "$p" "${KC[@]}"
    done
    for p in 0 1 2 3 16; do            # 48..51, 64 lines
      run "$csv" "$rep" reactive -a reactive --react off --algmap top:0 --react-layout xy-first \
        --pad-lines "$p" "${KC[@]}"
    done
    for p in 0 1 6 14 15 30 46 47 62; do # 2, 3, 8, 16, 17, 32, 48, 49, 64 lines
      run "$csv" "$rep" lamport -a lamport --pad-lines "$p" "${KC[@]}"
    done
  done
}

klayout() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/klayout.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T v
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local --raw-layout ${CFG[cf_clwb]})
  local PIN="-a reactive --react off --algmap top:0"
  for rep in $(seq "$REPS"); do
    for v in "--algmap top:0" "--algmap top:0 --pad-lines 1" "--algmap top:0 --pad-lines 3" "-a lamport" \
             "$PIN --react-layout mode-first" "$PIN --react-layout xy-first"; do
      run "$csv" "$rep" uniform -d uniform -l 1024 $v "${KC[@]}"
    done
    for v in "--algmap top:16" "-a reactive --react 12:4:64 --react-layout mode-first" \
             "-a reactive --react 12:4:64 --react-layout xy-first"; do
      run "$csv" "$rep" zipf -z 0.99 -l 1024 $v "${KC[@]}"
    done
    for v in "--algmap top:16" "-a reactive --react 12:4:64 --react-layout xy-first"; do
      run "$csv" "$rep" open6M -z 0.99 -l 1024 -r 6000k $v "${KC[@]}"
    done
  done
}

kvbase() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvbase.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T r v k
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C)
  local COH="-b coherent --mem-node $MEMNODE"
  local CF="${CFG[cf_clwb]}"
  local -a V=("$COH -a pthread -m" "$COH -a pthread" "$COH -a tournament -M local"
              "$COH -a reactive --react 12:4:64 -M local"
              "$CF -a reactive --react 12:4:64 -M local" "$CF --algmap top:16 -M local")
  for rep in $(seq "$REPS"); do
    for k in "-z 0.99 -l 1024" "-z 0.99 -l 64" "-d uniform -l 1024"; do for v in "${V[@]}"; do
      run "$csv" "$rep" closed $k $v "${KC[@]}"
    done; done
    for r in $KVBASE_RATES; do for v in "${V[@]}"; do
      run "$csv" "$rep" open -z 0.99 -l 1024 -r "$r" $v "${KC[@]}"
    done; done
  done
}

conc() {
  # Device concurrency: does the aggregate of uncached 8-byte accesses flatten
  # with T while full-line writes scale (partial-write hypothesis)?
  [ -x "$MEMCONC" ] || die "$MEMCONC not built"
  local csv=$OUT/conc.csv
  [ -s "$csv" ] || echo "rep,config,$("$MEMCONC" -H)" >"$csv"
  local ts; ts=$(echo $CONC_T | tr ' ' ',')
  local -A CC=(
    [uc]="-b uc --wb $WB --mem-node $MEMNODE" # metadata: kmod pool; data region bound too
    [cf_cxl]="-b cached-flush --wb $WB --mem-node $MEMNODE"
    [cf_dram]="-b cached-flush --wb $WB --mem-node $CPUNODE"
  )
  for rep in $(seq "$REPS"); do for c in uc cf_cxl cf_dram; do
    local o e rc; e=$(mktemp)
    o=$(timeout 1800 "${NUMA[@]}" "$MEMCONC" ${CC[$c]} -T "$ts" -s "$CONC_SECS" -W 0.2 -C 2>"$e"); rc=$?
    if [ $rc -ne 0 ] || [ -s "$e" ]; then
      { echo "conc $c rep $rep rc=$rc:"; cat "$e"; } >>"$ERR"
    fi
    rm -f "$e"
    [ -n "$o" ] && echo "$o" | sed "s/^/$rep,$c,/" >>"$csv"
  done; done
}

open2b() {
  local csv=$OUT/open2b.csv; header "$csv"
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for l in 1 256; do
      local rates=$RATES1; [ "$l" = 256 ] && rates=$RATES256
      for r in $rates; do
        for v in "-a tournament" "-a lamport" "-a server -M handoff" \
                 "-a tournament -M handoff" "-a tournament -M handoff -X scan" \
                 "-a tournament -M handoff --ho none" \
                 "-a lamport -M handoff" "-a lamport -M handoff -X scan" \
                 "-a hybrid -M handoff -X scan"; do
          run "$csv" "$rep" "$c" $v -n "$OPEN2B_N" -t 1 -l "$l" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
        done
      done
    done
    # Closed loop, L=256 (mostly uncontended): what -X scan costs vs the probe.
    for nt in ${OPEN2B_CLOSED_NT:-16x1 32x1}; do nt_split "$nt"
      for a in tournament lamport; do for x in adaptive scan; do
        run "$csv" "$rep" "$c" -a "$a" -M handoff -X "$x" -n "$N" -t "$T" -l 256 ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
  done; done
}

bakery() {
  # Flat merged bakery (design §4g g5) against the tournament, Lamport and the
  # reactive lock. Config column: <cfg>:<part>. Report fairness with throughput.
  local csv=$OUT/bakery.csv; header "$csv"
  local V=("-a tournament" "-a lamport" "-a reactive --react $REACT_BEST" "-a bakery")
  local MODES=("-M phase1" "-M local -K 64")
  local v m l r MN MT
  MN=${MT_MAIN%x*}; MT=${MT_MAIN#*x}
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $BAKERY_NT; do nt_split "$nt"; for l in 1 256; do
      for m in "${MODES[@]}"; do for v in "${V[@]}"; do
        run "$csv" "$rep" "$c:nt" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done; done
    for l in 4 16 64; do for v in "${V[@]}"; do
      run "$csv" "$rep" "$c:locks" $v -M local -K 64 -n "$MN" -t "$MT" -l "$l" ${CFG[$c]} "${COMMON[@]}"
    done; done
    for l in 1 256; do
      local rates=$MT_RATES1; [ "$l" = 256 ] && rates=$MT_RATES256
      for r in $rates; do for v in "${V[@]}"; do
        run "$csv" "$rep" "$c:open" $v -M local -K 64 -n "$MN" -t "$MT" -l "$l" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
    for nt in $BAKERY_T1_NT; do nt_split "$nt"; for l in 1 256; do
      for v in "-a tournament" "-a lamport" "-a bakery"; do
        run "$csv" "$rep" "$c:t1" $v -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done
    done; done
    for nt in $BAKERY_POLL_NT; do nt_split "$nt"; for l in 1 16; do
      for m in "${MODES[@]}"; do for p in pred all; do
        run "$csv" "$rep" "$c:poll_$p" -a bakery --bakery-poll "$p" $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done; done
  done; done
}

kvbakery() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvbakery.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c l v m r
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C)
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for v in "-z 0.99" "-d uniform" "-z 0.99 -F 0.9"; do for l in 64 1024; do
      [ "$l" = 64 ] && [ "$v" != "-z 0.99" ] && continue
      for m in "--algmap top:0" "--algmap top:16" "--algmap top:$l" \
               "-a reactive --react $REACT_BEST" "-a bakery"; do
        run "$csv" "$rep" "$c:closed" $v -l "$l" $m -M local ${CFG[$c]} "${KC[@]}"
      done
      run "$csv" "$rep" "$c:closed" $v -l "$l" -a server -M handoff ${CFG[$c]} "${KC[@]}"
    done; done
    for r in $KV_RATES; do
      for m in "--algmap top:16" "-a reactive --react $REACT_BEST" "-a bakery"; do
        run "$csv" "$rep" "$c:open" -z 0.99 -l 1024 $m -M local -r "$r" ${CFG[$c]} "${KC[@]}"
      done
      run "$csv" "$rep" "$c:open" -z 0.99 -l 1024 -a server -M handoff -r "$r" ${CFG[$c]} "${KC[@]}"
    done
  done; done
}

# Variants for nodes N: the tournament, Lamport, and the bakery at each arity < N
# (0 = flat). Result in the array BKV.
bktree_variants() {
  BKV=("-a tournament" "-a lamport")
  local k
  for k in $BKTREE_K; do
    [ "$k" = 0 ] || [ "$k" -lt "$1" ] || continue
    BKV+=("-a bakery --bakery-arity $k")
  done
}

bktree() {
  local csv=$OUT/bktree.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local v m l r MN MT
  MN=${MT_MAIN%x*}; MT=${MT_MAIN#*x}
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $BAKERY_NT; do nt_split "$nt"; bktree_variants "$N"; for l in 1 256; do
      for m in "${MODES[@]}"; do for v in "${BKV[@]}"; do
        run "$csv" "$rep" "$c:nt" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done; done
    for nt in $BAKERY_T1_NT; do nt_split "$nt"; bktree_variants "$N"; for l in 1 256; do
      for v in "${BKV[@]}"; do
        run "$csv" "$rep" "$c:t1" $v -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done
    done; done
    bktree_variants "$MN"
    for l in 4 16 64; do for v in "${BKV[@]}"; do
      run "$csv" "$rep" "$c:locks" $v -M local -K 64 -n "$MN" -t "$MT" -l "$l" ${CFG[$c]} "${COMMON[@]}"
    done; done
    for l in 1 256; do
      local rates=$MT_RATES1; [ "$l" = 256 ] && rates=$MT_RATES256
      for r in $rates; do for v in "${BKV[@]}"; do
        run "$csv" "$rep" "$c:open" $v -M local -K 64 -n "$MN" -t "$MT" -l "$l" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
  done; done
}

kvbktree() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvbktree.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c v m k
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C)
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for v in "-d uniform" "-z 0.99" "-z 0.99 -F 0.9"; do
      for m in "--algmap top:0" "--algmap top:16" "-a reactive --react $REACT_BEST"; do
        run "$csv" "$rep" "$c:closed" $v -l 1024 $m -M local ${CFG[$c]} "${KC[@]}"
      done
      for k in $BKTREE_K; do
        [ "$k" = 0 ] || [ "$k" -lt "$N" ] || continue
        run "$csv" "$rep" "$c:closed" $v -l 1024 -a bakery --bakery-arity "$k" -M local ${CFG[$c]} "${KC[@]}"
      done
    done
  done; done
}

# The bakery as reactive's third mode: reactive and react+g2, without and with the
# suffixes in REACT3_KS / REACT3_G2_KS.
react3() {
  local csv=$OUT/react3.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local G2="--retain --hot $ROB_K"
  local V=("-a lamport" "-a tournament" "-a bakery" "-a reactive --react $REACT3_BASE"
           "-a reactive --react $REACT3_BASE $G2")
  local m v l k
  for k in $REACT3_KS; do V+=("-a reactive --react $REACT3_BASE$k"); done
  for k in $REACT3_G2_KS; do V+=("-a reactive --react $REACT3_BASE$k $G2"); done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $REACT3_NT; do nt_split "$nt"; for l in $ROB_LOCKS; do
      for m in "${MODES[@]}"; do for v in "${V[@]}"; do
        run "$csv" "$rep" "$c:locks" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done; done
  done; done
}

kvreact3() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvreact3.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c nt v m l k
  local G2="@--retain@--hot@$ROB_K"
  local VM=("--algmap@top:0" "--algmap@top:16" "-a@bakery"
            "-a@reactive@--react@$REACT3_BASE" "-a@reactive@--react@$REACT3_BASE$G2")
  for k in $REACT3_KS; do VM+=("-a@reactive@--react@$REACT3_BASE$k"); done
  for k in $REACT3_G2_KS; do VM+=("-a@reactive@--react@$REACT3_BASE$k$G2"); done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $REACT3_KV_NT; do N=${nt%x*}; T=${nt#*x}
      local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local)
      for v in $ROB_KV_KEYS; do for l in 64 1024; do for m in "${VM[@]}"; do
        run "$csv" "$rep" "$c:$nt" ${v//@/ } -l "$l" ${m//@/ } ${CFG[$c]} "${KC[@]}"
      done; done; done
    done
  done; done
}

# Reactive's rule on the pooled device: the default against candidate suffixes (POOL_RX).
poolreact() {
  local csv=$OUT/poolreact.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local V=("-a lamport" "-a tournament" "-a bakery") m v l k th set h q
  for k in $POOL_RX; do V+=("-a reactive --react $POOL_RX_BASE$k"); done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $POOL_RX_NT; do nt_split "$nt"; for l in $ROB_LOCKS; do
      for m in "${MODES[@]}"; do for v in "${V[@]}"; do
        run "$csv" "$rep" "$c:locks" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done; done
    for nt in $POOL_RX_SUB_NT; do nt_split "$nt"; h=$((N / 2)); q=$((N / 4))
      for th in 0 2000; do
        for set in "one:0" "near2:0,1" "far4:0,$q,$h,$((h + q))"; do for v in "${V[@]}"; do
          run "$csv" "$rep" "$c:${set%%:*}" $v -M local -K 64 -n "$N" -t "$T" -l 1 -T "$th" --active "${set#*:}" ${CFG[$c]} "${COMMON[@]}"
        done; done
      done
    done
  done; done
}

kvpoolreact() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvpoolreact.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c nt v m l k r
  local VM=("--algmap@top:0" "--algmap@top:16" "-a@bakery" "-a@bakery@--keep") VO=("--algmap@top:16")
  for k in $POOL_RX; do VM+=("-a@reactive@--react@$POOL_RX_BASE$k"); VO+=("-a@reactive@--react@$POOL_RX_BASE$k"); done
  for k in $POOL_RX_KEEP; do VM+=("-a@reactive@--react@$POOL_RX_BASE$k@--keep"); done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $POOL_RX_KV_NT; do N=${nt%x*}; T=${nt#*x}
      local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local)
      for v in $ROB_KV_KEYS; do for l in 64 1024; do for m in "${VM[@]}"; do
        run "$csv" "$rep" "$c:$nt" ${v//@/ } -l "$l" ${m//@/ } ${CFG[$c]} "${KC[@]}"
      done; done; done
    done
    N=${KV_NT%x*}; T=${KV_NT#*x}
    for r in $POOL_RX_RATES; do for m in "${VO[@]}"; do
      run "$csv" "$rep" "$c:open" -z 0.99 -l 1024 ${m//@/ } -r "$r" -n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local ${CFG[$c]}
    done; done
  done; done
}

# Multi-host bakery questions (docs/cxl_results.md, "k-ary bakery tree"): the flat
# bakery's losses at 16-32 nodes were the device's read-bandwidth ceiling. Part open
# checks its latency below that ceiling; part lat how flat vs tree moves with latency.
bkhost() {
  local csv=$OUT/bkhost.csv; header "$csv"
  local v l r lat BKTREE_K
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    BKTREE_K=$BKH_OPEN_K
    for nt in $BKH_OPEN_NT; do nt_split "$nt"; bktree_variants "$N"
      BKV+=("-a reactive --react $REACT_BEST")
      for l in $BKH_OPEN_LOCKS; do for r in $BKH_RATES; do for v in "${BKV[@]}"; do
        run "$csv" "$rep" "$c:open" $v -M local -K 64 -n "$N" -t "$T" -l "$l" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
      done; done; done
    done
    BKTREE_K=$BKH_LAT_K
    for nt in $BKH_LAT_NT; do nt_split "$nt"; bktree_variants "$N"
      for lat in $BKH_LAT; do for l in $BKH_LAT_LOCKS; do for v in "${BKV[@]}"; do
        run "$csv" "$rep" "$c:lat" $v -M local -K 64 -L "$lat" -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done; done
    done
  done; done
}

g1bound() {
  local csv=$OUT/g1bound.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local VARS=("-a tournament" "-a lamport" "-a reactive --react $REACT_BEST")
  local m v th set act h q
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $G1_NT; do nt_split "$nt"; h=$((N / 2)); q=$((N / 4))
      for th in $G1_THINK; do for m in "${MODES[@]}"; do
        for set in "one:0" "near2:0,1" "far2:0,$h" "near4:0-3" "far4:0,$q,$h,$((h + q))"; do
          act=${set#*:}
          for v in "${VARS[@]}"; do
            run "$csv" "$rep" "$c:${set%%:*}" $v $m -n "$N" -t "$T" -l 1 -T "$th" --active "$act" ${CFG[$c]} "${COMMON[@]}"
          done
        done
        for set in "bound1:2:0" "bound2:2:0,1" "bound4:4:0-3"; do
          IFS=: read -r tag n act <<<"$set"
          run "$csv" "$rep" "$c:$tag" -a tournament $m -n "$n" -t "$T" -l 1 -T "$th" --active "$act" ${CFG[$c]} "${COMMON[@]}"
        done
      done; done
    done
  done; done
}

# CPUs (comma list) that the given nodes' threads use under the default slot
# mapping (node n, thread t -> slot n*T+t of CPUNODE's CPU list): T NODE...
cpus_of_nodes() {
  local t=$1; shift
  local all=() part a b x n out=()
  IFS=, read -ra part <<<"$(cat /sys/devices/system/node/node"$CPUNODE"/cpulist)"
  for x in "${part[@]}"; do
    a=${x%-*}; b=${x#*-}
    for ((c = a; c <= b; c++)); do all+=("$c"); done
  done
  for n in "$@"; do
    for ((x = 0; x < t; x++)); do out+=("${all[$(((n * t + x) % ${#all[@]}))]}"); done # wraps like ncl_cpu_slot
  done
  local IFS=,; echo "${out[*]}"
}

g1_variant() {
  case $1 in
    retain) echo "-a tournament --retain" ;;
    retain_acq) echo "-a tournament --retain --retain-check acquire" ;;
    retain_always) echo "-a tournament --retain --retain-probe 0" ;;
    *) die "unknown G1_VARIANTS entry $1" ;;
  esac
}

g1() {
  local csv=$OUT/g1.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local m v th set act h q tag nodes nn vn l
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $G1_NT; do nt_split "$nt"; h=$((N / 2)); q=$((N / 4))
      for th in $G1_THINK; do for m in "${MODES[@]}"; do
        for set in "one:0" "far2:0,$h" "far4:0,$q,$h,$((h + q))" "near2:0,1"; do
          tag=${set%%:*}; act=${set#*:}
          for v in "-a tournament" "-a reactive --react $REACT_BEST"; do
            run "$csv" "$rep" "$c:$tag" $v $m -n "$N" -t "$T" -l 1 -T "$th" --active "$act" ${CFG[$c]} "${COMMON[@]}"
          done
          for vn in $G1_VARIANTS; do
            run "$csv" "$rep" "$c:$tag" $(g1_variant "$vn") $m -n "$N" -t "$T" -l 1 -T "$th" --active "$act" ${CFG[$c]} "${COMMON[@]}"
          done
        done
        # Bounds on the CPUs of the subset they bound.
        # bound1's idle node 1 gets node h's CPUs: every slot needs its own CPU.
        for set in "bound1:2:0:0 $h" "bound2:2:0,1:0 $h" "bound4:4:0-3:0 $q $h $((h + q))"; do
          IFS=: read -r tag nn act nodes <<<"$set"
          local cpus; cpus=$(cpus_of_nodes "$T" $nodes)
          run "$csv" "$rep" "$c:$tag" -a tournament $m -n "$nn" -t "$T" -l 1 -T "$th" --active "$act" --cpus "$cpus" ${CFG[$c]} "${COMMON[@]}"
        done
      done; done
      for m in "${MODES[@]}"; do for l in 1 16 256; do
        for v in "-a tournament" $(for vn in $G1_VARIANTS; do echo "$vn"; done); do
          [ "$v" = "-a tournament" ] || v=$(g1_variant "$v")
          run "$csv" "$rep" "$c:all" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
        done
      done; done
    done
  done; done
}

g2bound() {
  local csv=$OUT/g2bound.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local VARS=("-a tournament" "-a reactive --react $REACT_BEST" "-a tournament --retain")
  local m v th set act h q tag nn nodes cpus
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $G2_NT; do nt_split "$nt"; h=$((N / 2)); q=$((N / 4))
      for th in $G1_THINK; do for m in "${MODES[@]}"; do
        for set in "one:0" "near2:0,1" "far2:0,$h" "near4:0-3" "far4:0,$q,$h,$((h + q))"; do
          act=${set#*:}
          for v in "${VARS[@]}"; do
            run "$csv" "$rep" "$c:${set%%:*}@$N" $v $m -n "$N" -t "$T" -l 1 -T "$th" --active "$act" ${CFG[$c]} "${COMMON[@]}"
          done
        done
        run "$csv" "$rep" "$c:all@$N" -a tournament $m -n "$N" -t "$T" -l 1 -T "$th" ${CFG[$c]} "${COMMON[@]}"
        # Hot-path bounds: 2k leaves, hot nodes on the first k (H), the second half idle
        # (the cold side). Active nodes run on the CPUs of the subset they model; idle
        # ones get other nodes' CPUs (every slot its own CPU).
        for set in "hot1_k2:4:0:0 $h $((h + 1)) $((h + 2))" \
                   "hot2_k2:4:0,1:0 1 $h $((h + 1))" \
                   "hot2_k4:8:0,2:0 $h 1 $((h + 1)) $((h + 2)) $((h + 3)) $((h + 4)) $((h + 5))" \
                   "hot4_k4:8:0-3:0 1 2 3 $h $((h + 1)) $((h + 2)) $((h + 3))"; do
          IFS=: read -r tag nn act nodes <<<"$set"
          cpus=$(cpus_of_nodes "$T" $nodes)
          run "$csv" "$rep" "$c:$tag@$N" -a tournament $m -n "$nn" -t "$T" -l 1 -T "$th" --active "$act" --cpus "$cpus" ${CFG[$c]} "${COMMON[@]}"
        done
        # Cold-path bounds: the cold tree under a root whose hot side is idle. Node k
        # keeps slot k, so the active nodes run where they do at -n N.
        run "$csv" "$rep" "$c:cold1@$N" -a tournament $m -n $((2 * N)) -t "$T" -l 1 -T "$th" --active 0 ${CFG[$c]} "${COMMON[@]}"
        run "$csv" "$rep" "$c:coldall@$N" -a tournament $m -n $((2 * N)) -t "$T" -l 1 -T "$th" --active "0-$((N - 1))" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
  done; done
}

g2() {
  local csv=$OUT/g2.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local m v th set h q l k
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $G2_NT; do nt_split "$nt"; h=$((N / 2)); q=$((N / 4))
      for th in $G1_THINK; do for m in "${MODES[@]}"; do
        for set in "one:0" "near2:0,1" "far2:0,$h" "near4:0-3" "far4:0,$q,$h,$((h + q))"; do
          for v in "-a tournament" "-a reactive --react $REACT_BEST" "-a tournament --retain" \
                   $(for k in $G2_SLOTS; do echo "-a@tournament@--retain@--hot@$k"; done); do
            run "$csv" "$rep" "$c:${set%%:*}" ${v//@/ } $m -n "$N" -t "$T" -l 1 -T "$th" --active "${set#*:}" ${CFG[$c]} "${COMMON[@]}"
          done
        done
      done; done
      for m in "${MODES[@]}"; do for l in 1 16 256; do
        for v in "-a tournament" "-a tournament --retain" \
                 $(for k in $G2_SLOTS; do echo "-a@tournament@--retain@--hot@$k"; done); do
          run "$csv" "$rep" "$c:all" ${v//@/ } $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
        done
      done; done
    done
  done; done
}

g2grp() {
  local csv=$OUT/g2grp.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local m v th gs G ng k
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $G2GRP_NT; do nt_split "$nt"
      for gs in $G2GRP_GROUPS; do
        [ "$gs" = all ] && gs=$N:adj
        G=${gs%%:*}
        case $gs in *:ring) ng=$N ;; *) ng=$((N / G)) ;; esac
        for th in $G2GRP_THINK; do for m in "${MODES[@]}"; do
          for v in "-a lamport" "-a reactive --react $REACT_BEST" "-a tournament" "-a tournament --retain" \
                   $(for k in $G2_SLOTS; do echo "-a@tournament@--retain@--hot@$k"; done) \
                   "-a reactive --react $REACT_BEST --retain" \
                   $(for k in $G2_SLOTS; do echo "-a@reactive@--react@$REACT_BEST@--retain@--hot@$k"; done); do
            run "$csv" "$rep" "$c:$gs" ${v//@/ } $m -n "$N" -t "$T" -l $((ng * G2GRP_LPG)) -T "$th" \
                --groups "$gs" ${CFG[$c]} "${COMMON[@]}"
          done
        done; done
      done
    done
  done; done
}

kvg2() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvg2.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c nt v m k
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $KVG2_NT; do N=${nt%x*}; T=${nt#*x}
      local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C)
      for v in $KVG2_KEYS; do
        for m in "--algmap@top:0" "--algmap@top:16" "-a@reactive@--react@$REACT_BEST" \
                 "-a@tournament" "-a@tournament@--retain" "--algmap@top:16@--retain" \
                 $(for k in $G2_SLOTS; do echo "-a@tournament@--retain@--hot@$k"; done) \
                 $(for k in $G2_SLOTS; do echo "--algmap@top:16@--retain@--hot@$k"; done) \
                 "-a@reactive@--react@$REACT_BEST@--retain" \
                 $(for k in $G2_SLOTS; do echo "-a@reactive@--react@$REACT_BEST@--retain@--hot@$k"; done); do
          run "$csv" "$rep" "$c:$nt" ${v//@/ } -l 1024 ${m//@/ } -M local ${CFG[$c]} "${KC[@]}"
        done
      done
    done
  done; done
}

# Robustness check of the default, plain reactive (REACT_BEST), against the earlier
# winners. Variants: Lamport, the tournament, reactive, the flat bakery, the bakery tree
# K2, tournament + g2 (ROB_K) and react+g2 (reactive + g1 + g2, the earlier candidate,
# kept as a reference; CAND below). Config column <cfg>:<part>.
robust() {
  local csv=$OUT/robust.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local CAND="-a reactive --react $REACT_BEST --retain --hot $ROB_K"
  local V=("-a lamport" "-a tournament" "-a reactive --react $REACT_BEST" "-a bakery"
           "-a bakery --bakery-arity 2" "-a tournament --retain --hot $ROB_K" "$CAND")
  local VO=("-a lamport" "-a tournament" "-a reactive --react $REACT_BEST" "-a bakery" "$CAND")
  local VS=("-a lamport" "-a tournament" "-a reactive --react $REACT_BEST"
            "-a tournament --retain --hot $ROB_K" "$CAND")
  local m v l r th set h q MN MT
  MN=${MT_MAIN%x*}; MT=${MT_MAIN#*x}
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    # locks: every node busy, L locks chosen uniformly per acquisition
    for nt in $ROB_NT; do nt_split "$nt"; for l in $ROB_LOCKS; do
      for m in "${MODES[@]}"; do for v in "${V[@]}"; do
        run "$csv" "$rep" "$c:locks" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done
    done; done
    # t1: one thread per node (worst case), Phase 1
    for nt in $ROB_T1_NT; do nt_split "$nt"; for l in 1 256; do for v in "${V[@]}"; do
      run "$csv" "$rep" "$c:t1" $v -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
    done; done; done
    # sub: only a subset of the nodes acquires one lock (the g1/g2 subsets)
    for nt in $ROB_NT; do nt_split "$nt"; h=$((N / 2)); q=$((N / 4))
      [ "$N" -ge 8 ] || continue
      for th in $ROB_THINK; do for m in "${MODES[@]}"; do
        for set in "one:0" "near2:0,1" "far2:0,$h" "near4:0-3" "far4:0,$q,$h,$((h + q))"; do
          for v in "${VS[@]}"; do
            run "$csv" "$rep" "$c:${set%%:*}" $v $m -n "$N" -t "$T" -l 1 -T "$th" --active "${set#*:}" ${CFG[$c]} "${COMMON[@]}"
          done
        done
      done; done
    done
    # open: Poisson, MT_MAIN, 2a, L=1 and 256
    for l in 1 256; do
      local rates=$MT_RATES1; [ "$l" = 256 ] && rates=$MT_RATES256
      for r in $rates; do for v in "${VO[@]}"; do
        run "$csv" "$rep" "$c:open" $v -M local -K 64 -n "$MN" -t "$MT" -l "$l" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
  done; done
}

skew() {
  local csv=$OUT/skew.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local V=("-a lamport" "-a tournament" "-a bakery" "-a reactive --react $REACT_BEST"
           "-a tournament --retain --hot $ROB_K" "-a reactive --react $REACT_BEST --retain --hot $ROB_K")
  local m v l b ph lay r f MN MT
  MN=${MT_MAIN%x*}; MT=${MT_MAIN#*x}
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $SKEW_NT; do nt_split "$nt"
      # dom: the dominant node (node 0) never changes
      for b in $SKEW_BG; do for l in 1 16; do for m in "${MODES[@]}"; do for v in "${V[@]}"; do
        run "$csv" "$rep" "$c:dom" $v $m -n "$N" -t "$T" -l "$l" --bg-rate "$b" ${CFG[$c]} "${COMMON[@]}"
      done; done; done; done
      # phase: the dominant node moves every ph us
      for ph in $SKEW_PHASES; do for lay in next far; do for m in "${MODES[@]}"; do for v in "${V[@]}"; do
        run "$csv" "$rep" "$c:phase" $v $m -n "$N" -t "$T" -l 1 --bg-rate "$SKEW_PHASE_BG" --phase "$ph:$lay" ${CFG[$c]} "${COMMON[@]}"
      done; done; done; done
    done
    # open: open loop, the dominant node issues f of the offered load
    for r in $SKEW_RATES; do for f in $SKEW_F; do for ph in "" "--phase 1000:far"; do for v in "${V[@]}"; do
      run "$csv" "$rep" "$c:open" $v -M local -K 64 -n "$MN" -t "$MT" -l 1 -r "$r" -A poisson --skew "$f" $ph ${CFG[$c]} "${COMMON[@]}"
    done; done; done; done
  done; done
}

domp1() {
  local csv=$OUT/domp1.csv; header "$csv"
  local V=("-a bakery" "-a tournament" "-a reactive --react $REACT_BEST") b v
  for v in $REPROBE_EXT; do V+=("-a reactive --react $REPROBE_BASE$v+f8"); done
  V+=("-a reactive --react 12:4:64+t128:75+b16+k32+l110+e8+f8")
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $DOMP1_NT; do nt_split "$nt"; for b in $DOMP1_BG; do for v in "${V[@]}"; do
      run "$csv" "$rep" "$c:domp1" $v -M phase1 -n "$N" -t "$T" -l 1 --bg-rate "$b" ${CFG[$c]} \
        -s "$DOMP1_SECS" -W "$WARMUP" -c "$CS" -B "$BACKOFF" -C
    done; done; done
  done; done
}

# The re-probe in the KV store's open loop: KV_NT, Zipf 0.99, L=1024, 2a, KV_RATES.
kvprobe() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvprobe.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c r v
  N=${KV_NT%x*}; T=${KV_NT#*x}
  local V=("$REACT_BEST")
  for v in $REPROBE_EXT; do V+=("$REPROBE_BASE$v+f8"); done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for r in $KV_RATES; do for v in "${V[@]}"; do
      run "$csv" "$rep" "$c:open" -z 0.99 -l 1024 -a reactive --react "$v" -r "$r" -n "$N" -t "$T" \
        -s "$SECS" -W "$WARMUP" -C -M local ${CFG[$c]}
    done; done
  done; done
}

# One SPLASH-2x run through scripts/ncl_app.sh: CSV APP THREADS CONFIG NCL_OPTS...
app_run() {
  local csv=$1 rep=$2 cfg=$3 app=$4 nt=$5; shift 5
  local o e
  e=$(mktemp)
  o=$(NUMA="${NUMA[*]}" "$ROOT/scripts/ncl_app.sh" "$app" "$APPS_SIZE" "$nt" "$OUT/apps_work" "$@" 2>"$e")
  if [ -z "$o" ] || grep -q "exited\|not built\|WARNING" "$e"; then
    { echo "FAILED: $app $nt $*"; cat "$e"; } >>"$ERR"
  fi
  [ -n "$o" ] && echo "$rep,$cfg,$o" >>"$csv"
  rm -f "$e"
}

apps() {
  local csv=$OUT/apps.csv
  [ -s "$csv" ] || echo "rep,config,$("$ROOT/scripts/ncl_app.sh" -H)" >"$csv"
  mkdir -p "$OUT/apps_work"
  local A=() v app m a
  for v in $APPS_ALGS; do case $v in
    lamport|bakery) A+=("-a $v") ;;
    tour) A+=("-a tournament") ;;
    tour+g1) A+=("-a tournament --retain") ;;
    tour+g2) A+=("-a tournament --retain --hot $ROB_K") ;;
    react) A+=("-a reactive --react $REACT_BEST") ;;
    react+g1) A+=("-a reactive --react $REACT_BEST --retain") ;;
    react+keep) A+=("-a reactive --react $REACT_BEST --keep") ;;
    react+litl) A+=("-a reactive --react $REACT_BEST --cond litl") ;;
    react+realbar) A+=("-a reactive --react $REACT_BEST --barrier real") ;;
    react+maplock) A+=("-a reactive --react $REACT_BEST --map-at lock") ;;
    tour+keep) A+=("-a tournament --keep") ;;
    bakery+keep) A+=("-a bakery --keep") ;;
    react+g2) A+=("-a reactive --react $REACT_BEST --retain --hot $ROB_K") ;;
    *) die "APPS_ALGS: unknown variant $v" ;;
  esac; done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $APPS_NT; do nt_split "$nt"
      for app in $APPS; do
        mapat=
        for w in $APPS_WRAP; do [ "$w" = "$app" ] && mapat="--map-at wrap"; done
        app_run "$csv" "$rep" "$c:$nt" "$app" $((N * T)) plain
        app_run "$csv" "$rep" "$c:$nt" "$app" $((N * T)) --real -n "$N" -t "$T"
        for m in $APPS_MODES; do for a in "${A[@]}"; do
          [ "$m" = phase1 ] && [[ "$a" == *--keep* ]] && continue
          local am=$mapat; [[ "$a" == *--map-at* ]] && am=
          app_run "$csv" "$rep" "$c:$nt" "$app" $((N * T)) $a -M "$m" -n "$N" -t "$T" -l "$APPS_POOL" $am ${CFG[$c]} $APPS_OPTS
        done; done
      done
    done
  done; done
}

# One case of appshosts, where = hosts | g1copies | g1; rows "rep,config,where,copy,...".
appsh_run() {
  local csv=$1 rep=$2 cfg=$3 where=$4 app=$5 N=$6 T=$7; shift 7
  local o e nh pt
  nh=$(($(wc -w <<<"$NCL_HOSTS") + 1)) pt=$((N * T / nh))
  e=$(mktemp)
  case $where in
    hosts)
      o=$(NUMA="${NUMA[*]}" "$ROOT/scripts/ncl_app_hosts.sh" "$app" "$APPS_SIZE" "$pt" "$OUT/apps_work" "$@" 2>"$e") ;;
    g1copies)
      # Copy k: its workers' CPUs, then one per node for keep's sweepers.
      local all=() lists="" k per=$((pt + N / nh)) c
      for c in $(tr ',' ' ' </sys/devices/system/node/node"$CPUNODE"/cpulist); do
        if [[ $c == *-* ]]; then all+=($(seq "${c%-*}" "${c#*-}")); else all+=("$c"); fi
      done
      [ ${#all[@]} -ge $((nh * per)) ] || die "appshosts g1copies: $((nh * per)) CPUs needed, node $CPUNODE has ${#all[@]}"
      for ((k = 0; k < nh; k++)); do lists="$lists $(IFS=,; echo "${all[*]:k * per:per}")"; done
      local fake=() h
      for ((h = 1; h < nh; h++)); do fake+=("copy$h"); done
      o=$(NUMA="${NUMA[*]}" NCL_SSH="$ROOT/scripts/fake_ssh.sh" NCL_HOSTS="${fake[*]}" NCL_COPY_CPUS="$lists" \
          NCL_COPY_WORK=1 "$ROOT/scripts/ncl_app_hosts.sh" "$app" "$APPS_SIZE" "$pt" "$OUT/apps_work_g1c" "$@" 2>"$e") ;;
    g1)
      local dev=(--dev "$NCL_DEVICE")
      [[ " $* " == *" --real "* ]] && dev=()
      o=$(NUMA="${NUMA[*]}" "$ROOT/scripts/ncl_app.sh" "$app" "$APPS_SIZE" $((N * T)) "$OUT/apps_work" "$@" "${dev[@]}" 2>"$e")
      [ -n "$o" ] && o="0,$o" ;;
  esac
  if [ -z "$o" ] || grep -q "exited\|not built\|WARNING\|no row\|failed" "$e"; then
    { echo "FAILED: $where $app $N x $T $*"; cat "$e"; } >>"$ERR"
  fi
  [ -n "$o" ] && sed "s/^/$rep,$cfg,$where,/" <<<"$o" >>"$csv"
  rm -f "$e"
}

appshosts() {
  [ -n "${NCL_HOSTS:-}" ] && [ -n "${NCL_DEVICE:-}" ] || die "appshosts: set NCL_HOSTS and NCL_DEVICE"
  local csv=$OUT/appshosts.csv
  [ -s "$csv" ] || echo "rep,config,where,$("$ROOT/scripts/ncl_app_hosts.sh" -H)" >"$csv"
  mkdir -p "$OUT/apps_work" "$OUT/apps_work_g1c"
  local nh=$(($(wc -w <<<"$NCL_HOSTS") + 1)) A=() v app m a w mapat nt
  for v in $APPSH_ALGS; do case $v in
    lamport|bakery) A+=("-a $v") ;;
    tour) A+=("-a tournament") ;;
    react) A+=("-a reactive --react $REACT_BEST") ;;
    react+keep) A+=("-a reactive --react $REACT_BEST --keep") ;;
    bakery+keep) A+=("-a bakery --keep") ;;
    *) die "APPSH_ALGS: unknown variant $v" ;;
  esac; done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $APPSH_NT; do nt_split "$nt"
      [ $((N % nh)) -eq 0 ] || die "appshosts: $N nodes do not split over $nh copies"
      for app in $APPS; do
        mapat=
        for w in $APPS_WRAP; do [ "$w" = "$app" ] && mapat="--map-at wrap"; done
        for w in $APPSH_WHERE; do
          appsh_run "$csv" "$rep" "$c:$nt" "$w" "$app" "$N" "$T" --real -n "$N" -t "$T"
          for m in $APPSH_MODES; do for a in "${A[@]}"; do
            [ "$m" = phase1 ] && [[ "$a" == *--keep* ]] && continue
            appsh_run "$csv" "$rep" "$c:$nt" "$w" "$app" "$N" "$T" $a -M "$m" -n "$N" -t "$T" -l "$APPS_POOL" $mapat ${CFG[$c]} $APPS_OPTS
          done; done
        done
      done
    done
  done; done
}

regress() {
  [ -x "${BENCH_REF:-}" ] || die "regress: set BENCH_REF to the reference ncl_bench"
  [ -x "${KV_REF:-}" ] || die "regress: set KV_REF to the reference ncl_kv"
  local csv=$OUT/regress.csv kcsv=$OUT/regress_kv.csv
  header "$csv"
  [ -s "$kcsv" ] || echo "rep,config,$("$KV" -H)" >"$kcsv"
  local V=("-a lamport" "-a tournament" "-a reactive --react $REACT_BEST" "-a bakery")
  local MODES=("-M phase1" "-M local -K 64")
  local order m v l k w nt RUNBIN
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    order="new ref"; [ $((rep % 2)) = 0 ] && order="ref new"
    for nt in ${REG_NT:-8x3 16x3 32x2}; do nt_split "$nt"; for l in ${REG_LOCKS:-1 16 256}; do
      for m in "${MODES[@]}"; do for v in "${V[@]}"; do for w in $order; do
        RUNBIN=$BENCH; [ "$w" = ref ] && RUNBIN=$BENCH_REF
        run "$csv" "$rep" "$c:locks:$w" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done; done; done
    done; done
    for nt in ${REG_KV_NT:-16x3}; do N=${nt%x*}; T=${nt#*x}
      for k in "-d uniform" "-z 0.99"; do for l in 64 1024; do
        for v in "--algmap top:16" "-a reactive --react $REACT_BEST"; do for w in $order; do
          RUNBIN=$KV; [ "$w" = ref ] && RUNBIN=$KV_REF
          run "$kcsv" "$rep" "$c:$nt:$w" -w A $k -l "$l" $v ${CFG[$c]} -n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local
        done; done
      done; done
    done
  done; done
}

kvrobust() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvrobust.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c nt v m w l r
  local CAND="-a@reactive@--react@$REACT_BEST@--retain@--hot@$ROB_K"
  local VM=("--algmap@top:0" "--algmap@top:16" "-a@reactive@--react@$REACT_BEST" "-a@bakery"
            "--algmap@top:16@--retain@--hot@$ROB_K" "$CAND")
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $ROB_KV_NT; do N=${nt%x*}; T=${nt#*x}
      local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local)
      for w in A B; do for v in $ROB_KV_KEYS; do for l in 64 1024; do for m in "${VM[@]}"; do
        run "$csv" "$rep" "$c:$nt" -w "$w" ${v//@/ } -l "$l" ${m//@/ } ${CFG[$c]} "${KC[@]}"
      done; done; done; done
    done
    N=${KV_NT%x*}; T=${KV_NT#*x}
    for r in $KV_RATES; do for m in "--algmap@top:16" "-a@reactive@--react@$REACT_BEST" "$CAND"; do
      run "$csv" "$rep" "$c:open" -z 0.99 -l 1024 ${m//@/ } -r "$r" -n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local ${CFG[$c]}
    done; done
  done; done
}

# Keep (design §3.6, --keep, 2a only) in the microbenchmark: reactive, the tournament and the
# flat bakery with and without keep, Lamport as a reference. Parts as robust's, 2a only:
# locks (ROB_NT x ROB_LOCKS), the subsets one / near2 / far2 / near4 / far4 (ROB_NT with
# N >= 8, think ROB_THINK) and open (MT_MAIN, L=1 and 256).
keep() {
  local csv=$OUT/keep.csv; header "$csv"
  local M=(-M local -K 64)
  local V=("-a lamport" "-a tournament" "-a bakery" "-a reactive --react $REACT_BEST"
           "-a tournament --keep" "-a bakery --keep" "-a reactive --react $REACT_BEST --keep")
  local VS=("-a lamport" "-a tournament" "-a bakery" "-a reactive --react $REACT_BEST"
            "-a reactive --react $REACT_BEST --keep")
  local VO=("-a tournament" "-a bakery" "-a reactive --react $REACT_BEST"
            "-a reactive --react $REACT_BEST --keep")
  local x
  for x in $KEEP_EXT; do
    V+=("-a reactive --react $REACT_BEST --keep ${x//@/ }")
    VS+=("-a reactive --react $REACT_BEST --keep ${x//@/ }")
    VO+=("-a reactive --react $REACT_BEST --keep ${x//@/ }")
  done
  local v l r th set h q MN MT
  MN=${MT_MAIN%x*}; MT=${MT_MAIN#*x}
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $ROB_NT; do nt_split "$nt"; for l in $ROB_LOCKS; do for v in "${V[@]}"; do
      run "$csv" "$rep" "$c:locks" $v "${M[@]}" -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
    done; done; done
    for nt in $ROB_NT; do nt_split "$nt"; h=$((N / 2)); q=$((N / 4))
      [ "$N" -ge 8 ] || continue
      for th in $ROB_THINK; do
        for set in "one:0" "near2:0,1" "far2:0,$h" "near4:0-3" "far4:0,$q,$h,$((h + q))"; do
          for v in "${VS[@]}"; do
            run "$csv" "$rep" "$c:${set%%:*}" $v "${M[@]}" -n "$N" -t "$T" -l 1 -T "$th" --active "${set#*:}" ${CFG[$c]} "${COMMON[@]}"
          done
        done
      done
    done
    for l in 1 256; do
      local rates=$MT_RATES1; [ "$l" = 256 ] && rates=$MT_RATES256
      for r in $rates; do for v in "${VO[@]}"; do
        run "$csv" "$rep" "$c:open" $v "${M[@]}" -n "$MN" -t "$MT" -l "$l" -r "$r" -A poisson ${CFG[$c]} "${COMMON[@]}"
      done; done
    done
  done; done
}

# Keep in the KV store: kvrobust's cells (2a, ROB_KV_NT, workloads A and B x ROB_KV_KEYS x
# L = 64, 1024) for the Lamport map, the 16-hottest map, the bakery and reactive, with and
# without keep (the bakery, reactive); open loop at KV_NT (Zipf 0.99, L=1024, KV_RATES).
kvkeep() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvkeep.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c nt v m w l r
  local VM=("--algmap@top:0" "--algmap@top:16" "-a@bakery" "-a@reactive@--react@$REACT_BEST"
            "-a@bakery@--keep" "-a@reactive@--react@$REACT_BEST@--keep")
  local x
  for x in $KEEP_EXT; do VM+=("-a@reactive@--react@$REACT_BEST@--keep@$x"); done
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $ROB_KV_NT; do N=${nt%x*}; T=${nt#*x}
      local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local)
      for w in A B; do for v in $ROB_KV_KEYS; do for l in 64 1024; do for m in "${VM[@]}"; do
        run "$csv" "$rep" "$c:$nt" -w "$w" ${v//@/ } -l "$l" ${m//@/ } ${CFG[$c]} "${KC[@]}"
      done; done; done; done
    done
    N=${KV_NT%x*}; T=${KV_NT#*x}
    for r in $KV_RATES; do for m in "--algmap@top:16" "-a@reactive@--react@$REACT_BEST" "-a@reactive@--react@$REACT_BEST@--keep"; do
      run "$csv" "$rep" "$c:open" -z 0.99 -l 1024 ${m//@/ } -r "$r" -n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local ${CFG[$c]}
    done; done
  done; done
}

# Reactive's switch rules at each RUP_THR, with Lamport and the tournament as
# references. Same cells as
# robust's part locks (ROB_NT x ROB_LOCKS, Phase 1 and 2a). CSV columns react,
# react_switches.
reactup() {
  local csv=$OUT/reactup.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local m v l t
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $ROB_NT; do nt_split "$nt"; for l in $ROB_LOCKS; do for m in "${MODES[@]}"; do
      for v in "-a lamport" "-a tournament"; do
        run "$csv" "$rep" "$c:locks" $v $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done
      for t in $RUP_THR; do
        run "$csv" "$rep" "$c:locks" -a reactive --react "$t" $m -n "$N" -t "$T" -l "$l" ${CFG[$c]} "${COMMON[@]}"
      done
    done; done; done
  done; done
}

# The same in the KV store, 2a, at ROB_KV_NT: ROB_KV_KEYS x L = 64, 1024, workload A,
# against the Lamport map and the 16-hottest map.
kvreactup() {
  [ -x "$KV" ] || die "$KV not built"
  local csv=$OUT/kvreactup.csv
  [ -s "$csv" ] || echo "rep,config,$("$KV" -H)" >"$csv"
  local RUNBIN=$KV N T c nt v m l t
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $ROB_KV_NT; do N=${nt%x*}; T=${nt#*x}
      local KC=(-n "$N" -t "$T" -s "$SECS" -W "$WARMUP" -C -M local)
      for v in $ROB_KV_KEYS; do for l in 64 1024; do
        for m in "--algmap top:0" "--algmap top:16"; do
          run "$csv" "$rep" "$c:$nt" ${v//@/ } -l "$l" $m ${CFG[$c]} "${KC[@]}"
        done
        for t in $RUP_THR; do
          run "$csv" "$rep" "$c:$nt" ${v//@/ } -l "$l" -a reactive --react "$t" ${CFG[$c]} "${KC[@]}"
        done
      done; done
    done
  done; done
}

g2bypass() {
  local csv=$OUT/g2bypass.csv; header "$csv"
  local MODES=("-M phase1" "-M local -K 64")
  local m th set act h l pr
  for rep in $(seq "$REPS"); do for c in $MAIN_CFGS; do
    for nt in $G2_NT; do nt_split "$nt"; h=$((N / 2))
      for th in $G2BYPASS_THINK; do for m in "${MODES[@]}"; do
        for l in 1 16 256; do for pr in "" --hot-probe; do
          run "$csv" "$rep" "$c:all" -a tournament $pr $m -n "$N" -t "$T" -l "$l" -T "$th" ${CFG[$c]} "${COMMON[@]}"
        done; done
        for set in "one:0" "far2:0,$h"; do for pr in "" --hot-probe; do
          run "$csv" "$rep" "$c:${set%%:*}" -a tournament $pr $m -n "$N" -t "$T" -l 1 -T "$th" --active "${set#*:}" ${CFG[$c]} "${COMMON[@]}"
        done; done
      done; done
    done
  done; done
}

PHASES=${*:-"preflight p1 2a 2b base open"}
for ph in $PHASES; do
  echo "== $ph ($(date +%T))"
  case $ph in
    preflight) preflight ;;
    p1) p1 ;;
    abl) abl ;;
    2a) p2a ;;
    2b) p2b ;;
    own) p2b_own ;;
    ho) p2b_ho ;;
    locks) many_locks ;;
    base) base ;;
    open) open_loop ;;
    dram) dram ;;
    conc) conc ;;
    open2b) open2b ;;
    mt) mt ;;
    kv) kv ;;
    kvreact) kvreact ;;
    kviso) kviso ;;
    kvbase) kvbase ;;
    klayout) klayout ;;
    kstride) kstride ;;
    kfix) kfix ;;
    bakery) bakery ;;
    kvbakery) kvbakery ;;
    bktree) bktree ;;
    kvbktree) kvbktree ;;
    bkhost) bkhost ;;
    react3) react3 ;;
    poolreact) poolreact ;;
    kvpoolreact) kvpoolreact ;;
    kvreact3) kvreact3 ;;
    g1bound) g1bound ;;
    g2bound) g2bound ;;
    g2bypass) g2bypass ;;
    robust) robust ;;
    reactup) reactup ;;
    kvreactup) kvreactup ;;
    kvrobust) kvrobust ;;
    keep) keep ;;
    kvkeep) kvkeep ;;
    skew) skew ;;
    apps) apps ;;
    appshosts) appshosts ;;
    regress) regress ;;
    domp1) domp1 ;;
    kvprobe) kvprobe ;;
    g2) g2 ;;
    g2grp) g2grp ;;
    kvg2) kvg2 ;;
    g1) g1 ;;
    *) die "unknown phase $ph" ;;
  esac
done
echo "done: $OUT"
