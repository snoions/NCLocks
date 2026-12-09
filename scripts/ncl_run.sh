#!/usr/bin/env bash
# Launch one ncl_stress / ncl_bench / ncl_kv experiment: one process per node.
#
# usage: scripts/ncl_run.sh [PREFIX...] BINARY [OPTIONS...]
#   e.g. scripts/ncl_run.sh build/ncl_bench -a bakery -n 8 -t 2 -C
#        scripts/ncl_run.sh numactl --cpunodebind=0 build/ncl_kv -n 16 -t 3 ...
# The whole command line is run once per role with a role appended
# (bench/harness.h):
#   CMD --query                ask for the plan: "nodes=N timeout=S uc=0|1"
#   CMD --shm FILE --init      create and set up the shared region in FILE
#   CMD --shm FILE --node I    node I, for I = 0..N-1, all concurrently
# Node 0 prints the report. Exit status: the query's or the creator's if they
# fail (77 = skipped, e.g. no uc driver), else the first failing node's, else 0.
# A node failing kills the others (they would wait for it forever). timeout=S > 0
# (ncl_stress --timeout) kills the nodes after S seconds and fails.
#
# The processes share nothing but FILE (and, for -b uc, the driver): on one host
# they stand in for nodes on separate hosts sharing a CXL device. To run nodes on
# several hosts, start each node's command on its host instead of locally, with
# FILE naming the shared device there.
#
# env: NCL_SHM_DIR (/dev/shm) directory for FILE; NCL_UC_DEV (/dev/ncl_uc).
#      NCL_DEVICE: use this file as FILE instead of a fresh one, e.g. a devdax device
#      (/dev/daxX.Y: the memory hosts share; -b cached-flush): kept after the run,
#      flock'ed against overlapping experiments on this host (not across hosts). Every
#      run gets a fresh NCL_RUN_ID (in the nodes' command-line fingerprint), so a node
#      cannot attach to a previous run's state left in the device; nodes started on
#      another host need the same NCL_RUN_ID in their environment.
#      NCL_HOSTS: the OTHER hosts (ssh destinations, e.g. "root@g2 root@g3 root@g4"):
#      nodes are split into contiguous blocks, this host (host 0) creates the region
#      and runs the first block (node 0 reports), host k runs its block through ssh
#      with this script, the same command line, NCL_DEVICE and NCL_RUN_ID, in the same
#      working directory (binaries and scripts must be at the same paths there:
#      scripts/ncl_hosts.sh sync). ssh goes through the connections opened by
#      scripts/ncl_hosts.sh connect (NCL_SSH overrides the ssh command). A failing
#      node anywhere stops all nodes; a host whose ssh connection drops kills its nodes.
#      NCL_DEVICE_LIMIT=BYTES: the region may use only the device's first BYTES (the
#      part every host sees as the same memory; read by the library, src/mem.c).
#      NCL_DEVICE_NOLOCK=1: no flock (tests that fake several hosts on one).
#      NCL_NODE_RANGE=LO-HI (set by the launcher on the other hosts): run nodes LO..HI-1
#      only, no init; stops them when stdin closes.
#      For -b uc the launcher opens the driver once and passes it to every process
#      (NCL_UC_FD): the driver admits one open file at a time, which keeps
#      experiments from overlapping.
set -uo pipefail

[ $# -ge 1 ] || { sed -n '2,8p' "$0" >&2; exit 2; }

plan=$("$@" --query) || exit $?
nodes= timeout_s=0 uc=0
for kv in $plan; do
  case $kv in
    nodes=*) nodes=${kv#nodes=} ;;
    timeout=*) timeout_s=${kv#timeout=} ;;
    uc=*) uc=${kv#uc=} ;;
  esac
done
[[ $nodes =~ ^[1-9][0-9]*$ ]] || { echo "ncl_run: bad plan from --query: $plan" >&2; exit 2; }

export NCL_RUN_ID=${NCL_RUN_ID:-$(date +%s%N).$$}
if [ -n "${NCL_DEVICE:-}" ]; then
  shm=$NCL_DEVICE keep_shm=1
  exec {devlk}<"$shm" || { echo "ncl_run: cannot open $shm" >&2; exit 2; }
  [ -n "${NCL_DEVICE_NOLOCK:-}" ] || flock -n "$devlk" || { echo "ncl_run: $shm is in use by another experiment" >&2; exit 2; }
else
  keep_shm=0
  shm=$(mktemp "${NCL_SHM_DIR:-/dev/shm}/ncl.XXXXXX") || exit 2
fi
pids=()
cleanup() {
  [ ${#pids[@]} -gt 0 ] && kill -KILL "${pids[@]}" 2>/dev/null
  [ -n "${watch_pid:-}" ] && kill "$watch_pid" 2>/dev/null
  [ -n "${HOLD_PID:-}" ] && kill "$HOLD_PID" 2>/dev/null
  wait 2>/dev/null
  [ "$keep_shm" = 1 ] || rm -f "$shm"
}
trap cleanup EXIT
trap 'exit 143' TERM
trap 'exit 130' INT
trap 'exit 129' HUP

if [ "$uc" = 1 ]; then
  dev=${NCL_UC_DEV:-/dev/ncl_uc}
  exec {ucfd}<>"$dev" || { echo "ncl_run: cannot open $dev (another experiment holds it?)" >&2; exit 2; }
  export NCL_UC_FD=$ucfd
fi

NCL_SSH=${NCL_SSH:-ssh -o BatchMode=yes -o ControlMaster=no -o ControlPath=$HOME/.ssh/ncl-%C}
hosts=(${NCL_HOSTS:-})
watch_pid=
if [ -n "${NCL_NODE_RANGE:-}" ]; then
  # A block of a multi-host run: the creator ran on host 0. Our stdin is the ssh
  # channel: when it closes (host 0's launcher stopped), stop.
  [[ $NCL_NODE_RANGE =~ ^([0-9]+)-([0-9]+)$ ]] || { echo "ncl_run: bad NCL_NODE_RANGE" >&2; exit 2; }
  lo=${BASH_REMATCH[1]} hi=${BASH_REMATCH[2]}
  exec {watch_fd}<&0
  cat <&"$watch_fd" >/dev/null &
  watch_pid=$!
else
  if [ ${#hosts[@]} -gt 0 ] && [ -z "${NCL_DEVICE:-}" ]; then
    echo "ncl_run: NCL_HOSTS needs NCL_DEVICE (the device all hosts share)" >&2; exit 2
  fi
  "$@" --shm "$shm" --init || exit $?
  nh=$((${#hosts[@]} + 1))
  [ "$nodes" -ge "$nh" ] || { echo "ncl_run: $nodes nodes on $nh hosts" >&2; exit 2; }
  lo=0 hi=$((nodes / nh))
  if [ "$nh" -gt 1 ]; then
    # One pipe nobody writes: the other hosts' launchers see it close when we exit.
    coproc HOLD { cat; }
    exec {hold_r}<&"${HOLD[0]}" # coproc fds are not inherited
    self=$(realpath "$0") here=$(printf %q "$PWD")
    for ((k = 1; k < nh; k++)); do
      klo=$((k * nodes / nh)) khi=$(((k + 1) * nodes / nh))
      $NCL_SSH "${hosts[k - 1]}" "cd $here && NCL_RUN_ID=$NCL_RUN_ID NCL_DEVICE=$(printf %q "$NCL_DEVICE") NCL_NODE_RANGE=$klo-$khi exec $(printf '%q ' "$self" "$@")" <&"$hold_r" &
      pids+=($!)
    done
  fi
fi

for ((i = lo; i < hi; i++)); do
  "$@" --shm "$shm" --node "$i" &
  pids+=($!)
done

# Reap the nodes (and the other hosts' launchers) as they finish; on a failure (or the
# timeout) kill the rest.
rc=0 left=${#pids[@]} start=$SECONDS
declare -A done_pid=()
while [ "$left" -gt 0 ]; do
  for p in "${pids[@]}"; do
    [ -n "${done_pid[$p]+x}" ] && continue
    kill -0 "$p" 2>/dev/null && continue
    wait "$p" 2>/dev/null; s=$? # (no "Killed" job notices for processes we stopped)
    done_pid[$p]=1
    left=$((left - 1))
    if [ "$s" -ne 0 ] && [ "$rc" -eq 0 ]; then
      rc=$s
      if [ "$left" -gt 0 ]; then
        echo "ncl_run: node process $p exited with status $s; stopping the others" >&2
        kill -KILL "${pids[@]}" 2>/dev/null
      fi
    fi
  done
  [ "$left" -gt 0 ] || break
  if [ -n "$watch_pid" ] && ! kill -0 "$watch_pid" 2>/dev/null; then
    echo "ncl_run: host 0's launcher went away: stopping nodes $lo-$((hi - 1))" >&2
    exit 1
  fi
  if [ "$timeout_s" -gt 0 ] && [ $((SECONDS - start)) -ge "$timeout_s" ] && [ "$rc" -eq 0 ]; then
    echo "ncl_run: timeout after $timeout_s s: killing nodes -> FAIL" >&2
    echo "total: TIMEOUT -> FAIL"
    kill -KILL "${pids[@]}" 2>/dev/null
    rc=1
  fi
  sleep 0.01
done
exit "$rc"
