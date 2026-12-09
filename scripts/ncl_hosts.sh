#!/usr/bin/env bash
# Helpers for runs over several hosts sharing a CXL device (docs/cxl_host.md "Several
# hosts"). This host is host 0; NCL_HOSTS lists the OTHER hosts as ssh destinations, in
# host order, e.g. NCL_HOSTS="root@192.168.128.72 root@192.168.128.73 root@192.168.128.74".
#
#   scripts/ncl_hosts.sh connect        open one ssh connection per host (asks for each
#                                       host's password once; kept 24 h). scripts/ncl_run.sh
#                                       and the commands below reuse them, never prompting.
#   scripts/ncl_hosts.sh disconnect
#   scripts/ncl_hosts.sh sync [DIR...]  copy DIRs (default: the current directory) to the
#                                       same absolute paths on the other hosts
#   scripts/ncl_hosts.sh run CMD...     run CMD in the current directory on every host,
#                                       output prefixed with the host number
#   scripts/ncl_hosts.sh xhost TEST [OPTS...]
#                                       build/ncl_xhost TEST on every host at once
#                                       (share | sb | pingpong; bench/xhost.c), device
#                                       NCL_DEVICE (default /dev/dax0.0); exit 0 only if
#                                       every host passed
#   scripts/ncl_hosts.sh map [--step BYTES] [--len BYTES]
#                                       which device offsets each host shares with which
#                                       (ncl_xhost mark on all, then find on all; ordered
#                                       over ssh, not through the device). Overwrites 4 KB
#                                       per host per step (default 1 GB)
#   scripts/ncl_hosts.sh check [OPTS]   share, sb, sb --weak and pingpong to each host:
#                                       what docs/cxl_host.md asks before any lock result;
#                                       OPTS go to every ncl_xhost (e.g. --len BYTES: only
#                                       the device's first BYTES)
#
# env: NCL_HOSTS (required), NCL_SSH (ssh command for an open connection),
#      NCL_DEVICE (xhost; default /dev/dax0.0), NCL_XHOST (default build/ncl_xhost).
set -uo pipefail

hosts=(${NCL_HOSTS:-})
[ ${#hosts[@]} -gt 0 ] || { echo "ncl_hosts: set NCL_HOSTS to the other hosts' ssh destinations" >&2; exit 2; }
ctl="-o ControlPath=$HOME/.ssh/ncl-%C"
NCL_SSH=${NCL_SSH:-ssh -o BatchMode=yes -o ControlMaster=no $ctl}
here=$(printf %q "$PWD")
H=$((${#hosts[@]} + 1))

# Every connection is checked before anything runs on it: a missing one would make a
# multi-host run hang or fail late.
need_conn() {
  local h bad=0
  for h in "${hosts[@]}"; do
    $NCL_SSH "$h" true 2>/dev/null || { echo "ncl_hosts: no connection to $h: run scripts/ncl_hosts.sh connect" >&2; bad=1; }
  done
  return $bad
}

cmd=${1:-}; shift || true
case $cmd in
connect)
  mkdir -p "$HOME/.ssh" && chmod 700 "$HOME/.ssh"
  for h in "${hosts[@]}"; do
    if ssh $ctl -O check "$h" 2>/dev/null; then echo "$h: already connected"; continue; fi
    echo "$h:"
    ssh $ctl -o ControlMaster=yes -o ControlPersist=24h -o StrictHostKeyChecking=accept-new -fN "$h" ||
      { echo "ncl_hosts: connecting to $h failed" >&2; exit 1; }
  done
  need_conn && echo "all ${#hosts[@]} connections open"
  ;;
disconnect)
  for h in "${hosts[@]}"; do ssh $ctl -O exit "$h" 2>/dev/null; done
  ;;
sync)
  need_conn || exit 2
  [ $# -gt 0 ] || set -- "$PWD"
  for d in "$@"; do
    d=$(realpath "$d") || exit 2
    for h in "${hosts[@]}"; do
      echo "sync $d -> $h"
      tar -C / -cf - "${d#/}" | $NCL_SSH "$h" "tar -C / -xf -" || { echo "ncl_hosts: sync to $h failed" >&2; exit 1; }
    done
  done
  ;;
run)
  need_conn || exit 2
  [ $# -gt 0 ] || { echo "usage: ncl_hosts.sh run CMD..." >&2; exit 2; }
  line=$(printf '%q ' "$@")
  pids=()
  bash -c "$line" 2>&1 | sed -u 's/^/[0] /' & pids+=($!)
  for ((k = 1; k < H; k++)); do
    $NCL_SSH "${hosts[k - 1]}" "cd $here && $line" 2>&1 </dev/null | sed -u "s/^/[$k] /" & pids+=($!)
  done
  rc=0
  for p in "${pids[@]}"; do wait "$p" || rc=1; done
  exit $rc
  ;;
xhost)
  need_conn || exit 2
  [ $# -gt 0 ] || { echo "usage: ncl_hosts.sh xhost share|sb|pingpong [OPTS...]" >&2; exit 2; }
  dev=${NCL_DEVICE:-/dev/dax0.0} bin=${NCL_XHOST:-build/ncl_xhost}
  # Every host must run the same binary (a stale copy fails late or differently).
  sum0=$(md5sum < "$bin" | cut -c1-32) || exit 2
  for h in "${hosts[@]}"; do
    s=$($NCL_SSH "$h" "cd $here && md5sum < $(printf %q "$bin")" 2>/dev/null | cut -c1-32)
    [ "$s" = "$sum0" ] || { echo "ncl_hosts: $bin on $h differs from this host's (or is missing): run scripts/ncl_hosts.sh sync" >&2; exit 2; }
  done
  run=${NCL_XHOST_RUN:-$(date +%s%N).$$}
  # Output streams as it comes, prefixed with the host number (host 0 in full, the
  # others without their setup line).
  pids=()
  "$bin" --dev "$dev" --hosts "$H" --me 0 --run "$run" "$@" > >(sed -u 's/^/[0] /') 2>&1 & pids+=($!)
  for ((k = 1; k < H; k++)); do
    $NCL_SSH "${hosts[k - 1]}" "cd $here && exec $(printf '%q ' "$bin" --dev "$dev" --hosts "$H" --me "$k" --run "$run" "$@")" \
      > >(grep --line-buffered -vE '^xhost [0-9]+/' | sed -u "s/^/[$k] /") 2>&1 </dev/null & pids+=($!)
  done
  rc=0
  for ((k = 0; k < H; k++)); do
    wait "${pids[k]}"; s=$?
    [ $s -eq 0 ] || { rc=$s; echo "[$k] exit status $s"; }
  done
  sleep 0.2 # let the prefixing filters drain
  exit $rc
  ;;
map)
  self=$(realpath "$0")
  export NCL_XHOST_RUN=$(date +%s%N).$$
  "$self" xhost mark "$@" && "$self" xhost find "$@"
  ;;
check)
  self=$(realpath "$0") rc=0
  for t in "share" "sb -i 1000000" "sb -i 200000 --weak"; do
    echo "=== $t $*"; "$self" xhost $t "$@" || { [ "$t" = "sb -i 200000 --weak" ] || rc=1; }
  done
  for ((k = 1; k < H; k++)); do
    echo "=== pingpong 0<->$k $*"; "$self" xhost pingpong -i 100000 --peer $k "$@" || rc=1
  done
  echo "=== check: $([ $rc -eq 0 ] && echo PASS || echo FAIL)"
  exit $rc
  ;;
*)
  sed -n '2,25p' "$0" >&2; exit 2 ;;
esac
