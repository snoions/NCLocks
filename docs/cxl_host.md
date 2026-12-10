# Running on a NUMA host with a CXL memory node

Target: 2 sockets with 60 cores each (SMT2; CPUs 0-59 and 120-179 on node 0,
60-119 and 180-239 on node 1) and a CXL 2.0 memory expander exposed as CPU-less
NUMA node 2 (16 GB, ZONE_NORMAL). The firmware distances are 0-2: 14 and 1-2: 24,
so the device hangs off socket 0.

What this host adds over the single-socket dev box is real device latency and
bandwidth for the shared regions, more nodes, and socket topology. It does NOT add
non-coherence: CXL 2.0 memory attached to a single host is still hardware-coherent.
Non-coherence is still emulated by the uc mapping and the flush discipline, and its
correctness is still checked by `emu`.

## Placement rules

- Keep emulated nodes on **socket 0**. In a real multi-host setup every host has a
  direct CXL link. Socket 1 reaches the device through socket 0, which adds an
  asymmetry no real host would see. Use socket 1 only for deliberate "far node"
  experiments.
- Run everything under `numactl --cpunodebind=0 --membind=0`. Node-private memory
  (stacks, submutexes, emu private views) then stays in socket 0's DRAM, and the
  default CPU list becomes socket 0's CPUs (0-59, then the SMT siblings 120-179).
  `--mem-node 2` binds only the shared regions to the CXL node: a mapping's own
  policy overrides the process policy.
- Pinned slot k = node*T + idx runs on the k-th CPU of the list. Servers with
  `-Y next` take slots N*T+n, and with `-Y sibling` they take the SMT sibling of
  their node's first worker (CPU + 120 here). Dedicated cores are plentiful, so
  prefer `-Y next` while N*T + N <= 60. The run warns if pinned threads share CPUs or
  span NUMA nodes.

## Steps

1. Inspect the host:
   ```
   numactl -H; uname -r; lscpu | grep -iE 'model name|socket|numa'
   grep -o 'clwb\|clflushopt' /proc/cpuinfo | sort -u
   dmesg | grep -iE 'x86/PAT|cxl' | head
   ```
   The kmod builds for kernels 5.12-6.9 only (`follow_pte`). The uc backend needs
   PAT.
2. Build: `cmake -S . -B build && cmake --build build -j`, then `cd kmod && make`.
3. Load the driver with its pool on the CXL node:
   ```
   sudo insmod kmod/ncl_uc.ko nid=2 size_mb=256
   sudo chown $USER /dev/ncl_uc
   dmesg | tail -1          # "... memtype=uc, node=2 ..."
   ```
   For uc-on-DRAM comparison runs, reload with `nid=0`.
4. Correctness first: `cd build && ctest -j8`, then emu at the new scale:
   ```
   numactl --cpunodebind=0 --membind=0 ../scripts/ncl_run.sh ./ncl_stress -a hybrid -b emu -n 16 -t 3 -i 200000 --mem-node 2 --timeout 600
   numactl --cpunodebind=0 --membind=0 ../scripts/ncl_run.sh ./ncl_stress -a tournament -b emu -n 16 -t 2 -i 100000 --mem-node 2 --skip-wb   # must FAIL
   numactl --cpunodebind=0 --membind=0 ../scripts/ncl_run.sh ./ncl_stress -a server -b uc -n 16 -t 2 -p -i 100000 --mem-node 2
   ```
5. Latency sanity check. `ncl_memlat` follows `NCL_MEM_NODE` for its memfd regions, and
   uses the driver's pool for uc metadata:
   ```
   NCL_MEM_NODE=2 numactl --cpunodebind=0 --membind=0 ./ncl_memlat uc 7
   ```
   Every startup line shows `mem_node=`, `uc_pool_node=`, `meta_load=` and `wb=`. CSV rows
   carry `mem_node,uc_pool_node,wb,cpus`.
6. Experiments: `scripts/cxl_sweep.sh` runs them all under the numactl prefix, writing
   one CSV per phase to `results/cxl_<date>/`. It refuses to start if the CPUs, the
   memory node or the uc pool node are wrong, and it aborts on any placement warning.
   - Nodes run several threads (default `NT="4x3 8x3 16x2 16x3 32x2"`, `LOCKS_NT="16x3 32x2"`,
     phase `open` at T=3); T=1 makes every handoff cross-node and is a worst case only.
     Phase `mt` studies T>1 directly: the local-handoff cap, lock count, open loop and
     threads per node, for 2a / 2b / server chain against Phase 1.
   - Phases: `preflight p1 2a 2b base open` (the default; `abl`, `own`, `ho` are done), plus
     `dram` after reloading the driver with `nid=0`.
   - Main configuration: `cached-flush --wb clwb` (the default since 0285ab6; add
     `CFGS="uc_split_clwb cf_clwb"` for uc). It is the recommended configuration on this
     host: 8-byte writes to the CXL node are capped at ~9M/s in total, which caps every uc
     lock, while cf writes whole lines (design.md §2, `docs/cxl_results.md` "Device
     concurrency"). Check other devices with `scripts/cxl_sweep.sh conc`.
   - It covers (report throughput together with fairness):
   - Phase 1, 2a and 2b, every algorithm, `-b uc --mem-node 2`, N in {4, 8, 16, 32},
     T in {1, 3}.
   - Baselines on the same host:
     - uc metadata on DRAM (driver `nid=0`, `--mem-node 0`): the CXL latency share;
     - `-b coherent --mem-node 2`: the non-coherence share on the same device;
     - `-a pthread -b coherent` on node 2 and on node 0.
   - `--wb clwb` vs `clflushopt` for the data writeback (footprint sweep).
   - Open-loop sweeps at N=16 (`scripts/sweep_load.sh`).
   - Optional: one far node (`--cpus` listing a socket-1 CPU for the last node).

## Several hosts sharing a CXL device

The nodes are separate processes that share only the region, so they can run on
different hosts; what changes is where the region lives and how the nodes start.
Target so far: four hosts (g1-g4: 2 x 86-core Xeon 6787P, no SMT, clwb; Debian 13,
kernel 7.0) sharing `/dev/dax0.0` (512 GB devdax, align 2 MB, attached to socket 0,
`target_node` 2); no compiler there, so binaries are built elsewhere (glibc 2.31 build,
runs on newer) and copied.

**All 512 GB of `dax0.0` is the same memory on all four hosts** since the switch's pool map
was changed (2026-12-10; `scripts/ncl_hosts.sh map` at 1 GB and at 2 MB steps over the whole
device: every host's mark at the same offset everywhere; `check` over the whole device: PASS).
The hosts are the SC26 study's machine (Du et al., H3 Falcon C5022, XConn XC50256, eight 128 GB
CZ120 modules). The switch's pool map (`xconn-control poolmap DSPORT SIZE_GB MODULE_OFFSET
EPPORT HPA ENTRY`) now gives every host (endpoint ports 8-11) the same four modules, 5, 21, 4,
20, concatenated at 0/128/256/384 GB of the window (HPA `0x20_8000_0000`, = `dax0.0` offset 0;
the CEDT is the same on all hosts), as the study's artifact does
(github.com/dupeiran001/cxl-shm-bench, `scripts/poolmap/Poolmap_sc_ae.sh`). Not interleaved:
a region in one 128 GB range is in one module (ours, at the device's start: module 5); the
study spreads pages over the modules in software (`interleave_dax`).

Before (2026-12-09), g3/g4 had another map (each module's first 8 GB at 0/8/16/24 GB, the
remaining 120 GB at 32/152/272/392 GB, and in practice 16 GB-periodic gaps and aliasing), so
only GB 0-5 was the same memory on all four hosts. Every result up to then ran in GB 0-5
(`NCL_DEVICE_LIMIT=0x180000000`, checks with `--len 0x180000000`), so it stands.

**Round trip depends on where the line is** (`pingpong`, 2026-12-10): with the control window
at the device's last 64 MB (module 20), g1-g2 3.88 us and g1-g3 / g1-g4 2.36 us; in GB 0-5
(module 5, 2026-12-09) g1-g2 2.57 us and g1-g3 / g1-g4 ~3.9 us. Cause not measured (switch
port and module placement); compare with `--len` (window at the end of the first BYTES).

- **The region must be devdax.** A shared range onlined as system RAM (a NUMA node) on
  each host is not shared memory: `mbind` on each host gets pages its own kernel chose,
  and both kernels hand out the same physical memory to their own users, corrupting each
  other.
- **Library:** a character device as the region file is treated as devdax
  (`src/mem.c`): every region is rounded up to the device's `align` (sysfs; 2 MB by
  default: the mappings then use 2 MB pages, unlike the memfd's 4 KB), the creator zeroes
  and writes back the used part (the device keeps the last run's contents), there is no
  NUMA binding or page check (`--mem-node`, if given, must equal the device's
  `target_node`; leave it out), `NCL_DEVICE_LIMIT=BYTES` caps the part of the device
  the region may use, and the uc backend is refused (the kmod maps its own
  pool). Attaching nodes invalidate the whole region before reading its header, so a
  host's cached lines from an earlier run are never read.
- **Connections:** `NCL_HOSTS="root@host2 root@host3 ..."` (the *other* hosts, in host
  order; this one is host 0), then `scripts/ncl_hosts.sh connect` opens one ssh
  connection per host (password once per host, kept 24 h); everything below reuses it.
  `scripts/ncl_hosts.sh sync [DIR]` copies a directory (default: the current one) to the
  same path on the others; `scripts/ncl_hosts.sh run CMD` runs a command on all;
  `scripts/host_probe.sh` lists what a host has.
- **Check the device first** (design.md §1, Open): `NCL_DEVICE=/dev/dax0.0
  scripts/ncl_hosts.sh check` runs `ncl_xhost` (`bench/xhost.c`) on every host at once:
  `share` (each host writes a 4 KB pattern at 16 offsets over the device, the others read
  it: the same device address everywhere; overwrites those blocks), `sb` (store
  buffering across hosts: store, clwb, mfence, invalidate, mfence, load, as cached-flush
  does; both hosts of a pair missing each other's store is forbidden and FAILs),
  `sb --weak` (no fences: 00 outcomes are expected, showing the test races), and
  `pingpong` from host 0 to each other host (round-trip time of a cross-host write).
  `scripts/ncl_hosts.sh map [--step B] [--len B]` finds which offsets each host shares
  with which, ordered over ssh (no barrier through the device): each host marks every
  step, then each reads all marks. `--len B` keeps the tests in the first B bytes.
  The hosts meet through the device's last 64 MB (no network, no shared clock). Not
  checked by anything here: the "No Clean Writebacks" bit and the writeback
  granularity (no `cxl` device is visible on the hosts).
- **Launch:** `NCL_DEVICE=/dev/dax0.0 NCL_HOSTS=... scripts/ncl_run.sh numactl
  --cpunodebind=0 --membind=0 build/ncl_stress -b cached-flush --wb clwb -n 8 -t 4 ...`
  splits the nodes into contiguous blocks, one per host. Host 0 creates the region and
  runs the first block (node 0 reports); each other host runs its block through ssh with
  `ncl_run.sh` (`NCL_NODE_RANGE`), the same command line and working directory, and the
  same `NCL_RUN_ID` (part of the nodes' fingerprint: a node never attaches to an earlier
  run's state). A node failing anywhere stops every node; a host whose connection drops
  stops its own. Each host flocks the device against overlapping experiments started
  there. Threads are pinned by node number, so on host k the first CPUs of the list stay
  idle: N x T must fit the CPU list (86 cores on socket 0). Without SMT, keep's sweepers
  go to CPUs no worker uses. `ncl_stress` across hosts is the first test against real
  non-coherence. One-host stand-in: `NCL_SSH=scripts/fake_ssh.sh` (ctests
  `multihost_fake_*`).
- **Interposer:** `--dev PATH` puts its region on the device, but all of its nodes are
  still in one process (one host): SPLASH-2x / PARSEC across hosts needs each host's
  process to attach only its own nodes (not written yet).
