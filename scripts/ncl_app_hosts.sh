#!/bin/bash
# Run one SPLASH-2x or PARSEC program as one copy per host, all copies sharing their locks
# in a shared device (interposer --host, interpose/ncl_interpose.c), and print one CSV row
# per copy (scripts/ncl_app.sh's columns after a host column; header with -H).
#
#   ncl_app_hosts.sh APP SIZE THREADS WORKDIR NCL_OPTS...|plain
#   ncl_app_hosts.sh -H
#
# This host is host 0; NCL_HOSTS lists the other hosts' ssh destinations (connections
# opened by scripts/ncl_hosts.sh connect; the repo, the program and its inputs at the same
# paths on every host). THREADS: the program's thread count in each copy. NCL_OPTS as for
# ncl_app.sh, with -n = the nodes over ALL copies (copy k runs nodes k*N/NH ... as
# scripts/ncl_run.sh) and -t threads per node; NCL_DEVICE (e.g. /dev/dax0.0) holds the
# region: host 0 creates it first (the library's --create, run under /bin/true), then the
# copies start at once and meet at a start barrier. "--real" (real mutexes, same thread
# placement) and "plain" need no device: the copies only run side by side.
# Mutexes initialised by pthread_mutex_init map to locks in init order, static ones by
# their module offset, so every copy uses the same lock for the same mutex (programs that
# initialise mutexes from several threads need dedup-chunk-lock-stripes-like fixes).
# The run's time is the slowest copy's (run_s per row).
# Environment: NCL_HOSTS, NCL_DEVICE, NCL_SSH, and for every copy PARSEC, NCL_LIB, NUMA,
# APP_TIMEOUT (passed on). Copies on ONE host (NCL_SSH=scripts/fake_ssh.sh, a control for
# crossing hosts): NCL_COPY_CPUS="LIST0 LIST1 ..." gives copy k the library's --cpus LISTk
# (else every copy pins from the same first CPUs; give each copy its workers' CPUs plus one
# per node for keep's sweepers), and NCL_COPY_WORK=1 gives copy k its own WORKDIR/copyK
# (else the copies share their inputs' directory, output files and log).
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
if [ "${1:-}" = -H ]; then
  echo "copy,$("$ROOT/scripts/ncl_app.sh" -H)"
  exit 0
fi
[ $# -ge 5 ] || { echo "usage: $0 APP SIZE THREADS WORKDIR NCL_OPTS...|plain | -H" >&2; exit 2; }
hosts=(${NCL_HOSTS:-})
[ ${#hosts[@]} -gt 0 ] || { echo "ncl_app_hosts: set NCL_HOSTS to the other hosts' ssh destinations" >&2; exit 2; }
NCL_SSH=${NCL_SSH:-ssh -o BatchMode=yes -o ControlMaster=no -o ControlPath=$HOME/.ssh/ncl-%C}
APP=$1 SIZE=$2 NT=$3 WORK=$4; shift 4
OPTS="$*"
H=$((${#hosts[@]} + 1))
NCL_LIB=${NCL_LIB:-$ROOT/build/libncl_interpose.so}
export NCL_RUN_ID=$(date +%s%N).$$

if [ "$OPTS" != plain ]; then
  case " $OPTS " in
    *" --real "*) ;;
    *)
      [ -n "${NCL_DEVICE:-}" ] || { echo "ncl_app_hosts: set NCL_DEVICE (the shared device)" >&2; exit 2; }
      OPTS="$OPTS --dev $NCL_DEVICE"
      # Host 0 creates the region; the copies attach (same options, same NCL_RUN_ID).
      ${NUMA:-} env LD_PRELOAD="$NCL_LIB" NCL_IP_EXE=true NCL_OPTS="$OPTS --host 0/$H --create" /bin/true ||
        { echo "ncl_app_hosts: creating the region failed" >&2; exit 1; }
      ;;
  esac
fi

out=$(mktemp -d)
pass="NCL_RUN_ID=$NCL_RUN_ID"
for v in PARSEC NCL_LIB NUMA APP_TIMEOUT; do
  [ -n "${!v:-}" ] && pass="$pass $v=$(printf %q "${!v}")"
done
cpus=(${NCL_COPY_CPUS:-})
[ ${#cpus[@]} -eq 0 ] || [ ${#cpus[@]} -eq $H ] ||
  { echo "ncl_app_hosts: NCL_COPY_CPUS has ${#cpus[@]} lists for $H copies" >&2; exit 2; }
[ ${#cpus[@]} -eq 0 ] || [ "$OPTS" != plain ] ||
  { echo "ncl_app_hosts: NCL_COPY_CPUS needs the library (not plain)" >&2; exit 2; }
pids=()
for ((k = 0; k < H; k++)); do
  o=$OPTS
  [ "$OPTS" = plain ] || o="$OPTS --host $k/$H"
  [ ${#cpus[@]} -eq 0 ] || o="$o --cpus ${cpus[k]}"
  w=$WORK
  [ -z "${NCL_COPY_WORK:-}" ] || w=$WORK/copy$k
  if [ $k -eq 0 ]; then
    "$ROOT/scripts/ncl_app.sh" "$APP" "$SIZE" "$NT" "$w" $o >"$out/$k" 2>"$out/$k.err" &
  else
    $NCL_SSH "${hosts[k - 1]}" "cd $(printf %q "$ROOT") && env $pass scripts/ncl_app.sh $(printf '%q ' "$APP" "$SIZE" "$NT" "$w") $(printf '%q ' $o)" \
      >"$out/$k" 2>"$out/$k.err" </dev/null &
  fi
  pids+=($!)
done
rc=0
for ((k = 0; k < H; k++)); do
  wait "${pids[k]}" || rc=1
  sed "s/^/$k,/" "$out/$k"
  [ -s "$out/$k.err" ] && sed "s/^/[$k] /" "$out/$k.err" >&2
  [ -s "$out/$k" ] || { echo "ncl_app_hosts: host $k printed no row" >&2; rc=1; }
done
rm -rf -- "$out"
exit $rc
