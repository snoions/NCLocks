#!/bin/bash
# Run one SPLASH-2x or PARSEC program once, plain or on our locks
# (interpose/ncl_interpose.c), and print one CSV row (header with -H).
#
#   ncl_app.sh APP SIZE THREADS WORKDIR NCL_OPTS...
#   ncl_app.sh -H
#
# APP: SPLASH-2x barnes fmm ocean_cp ocean_ncp radiosity raytrace volrend water_nsquared
# water_spatial (arguments below, from their run.sh), or a PARSEC package under pkgs/apps or
# pkgs/kernels, e.g. fluidanimate streamcluster dedup (arguments from its
# parsec/SIZE.runconf, with NTHREADS=THREADS; pipeline programs such as dedup and ferret
# start more threads than that). SIZE: a PARSEC input size (test simdev simsmall simmedium simlarge
# native). NCL_OPTS: "plain" (no library: unpinned real mutexes), or the library's
# options, e.g. "--real -n 4 -t 4" (real mutexes, same thread placement) or "-a reactive
# -b cached-flush -M local -n 4 -t 4 --mem-node 2". WORKDIR/APP.SIZE.THREADS holds the
# unpacked input (made once). The program must exit 0 within APP_TIMEOUT (600 s); a hung
# run gets SIGUSR1 first (the library's thread dump, in the log), then SIGKILL (rc 124).
# Failed runs' logs are kept as WORKDIR/APP.SIZE.THREADS/fail.*.log.
# Environment: PARSEC (default ../parsec/parsec-3.0 next to this repo), NCL_LIB
# (default build/libncl_interpose.so), NUMA (a command prefix, e.g. "numactl
# --cpunodebind=0 --membind=0").
#
# Only lock cost is measured: the program's data stays in ordinary coherent memory.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
FIELDS="real alg backend mode nodes threads mutexes real_mutexes early_real acquires global local_handoff_frac try_ok try_busy timedlock cond_waits foreign_unlocks react_lamport react_tour react_bakery switches setup_s run_s threads_per_node reuse_other reuse_first reuse_same reuse_same_gaps reuse_run keep_hit_frac keep_keeps keep_want_revokes keep_lease_revokes keep_forced keep_idle keep_skips keep_full keep_holder_ends cond conds cond_timeouts cond_signals cond_polls cond_sleeps barrier barriers bar_waits bar_real_waits bar_polls bar_sleeps map_at mutex_inits mutexes_locked wrap_shared host static_locks static_collisions nondet_locks yields yield_shared_waits yield_shared_cpus keep_sweeper_cpus w_acq w_sub_s w_glob_n w_glob_s w_kept_n w_kept_s w_noslot_n w_glob_100us w_glob_1ms w_glob_max_us w_cond_s w_bar_s w_rel_s w_hold_s w_sig_s w0_acq w0_sub_s w0_glob_s w0_kept_s w0_cond_s w0_bar_s w0_rel_s w0_hold_s w0_sig_s w_busy_ms"
if [ "${1:-}" = -H ]; then
  echo "app,size,nthreads,opts,secs,rc,$(echo $FIELDS | tr ' ' ,)"
  exit 0
fi
[ $# -ge 5 ] || { echo "usage: $0 APP SIZE THREADS WORKDIR NCL_OPTS... | -H" >&2; exit 2; }
APP=$1 SIZE=$2 NT=$3 WORK=$4; shift 4
OPTS="$*"
PARSEC=${PARSEC:-$ROOT/../parsec/parsec-3.0}
NCL_LIB=${NCL_LIB:-$ROOT/build/libncl_interpose.so}
APP_TIMEOUT=${APP_TIMEOUT:-600}
D=$PARSEC/ext/splash2x/apps/$APP
PKG=""
if [ ! -d "$D" ]; then
  for k in apps kernels; do [ -d "$PARSEC/pkgs/$k/$APP" ] && PKG=$PARSEC/pkgs/$k/$APP; done
  [ -n "$PKG" ] || { echo "ncl_app: unknown app $APP" >&2; exit 2; }
  D=$PKG
fi
BIN=$D/inst/amd64-linux.gcc-pthreads/bin/$APP
[ -x "$BIN" ] || { echo "ncl_app: $BIN not built" >&2; exit 2; }

# Arguments per input size, as in PARSEC's run.sh of each program.
args() {
  case $APP in
    barnes|fmm|water_nsquared|water_spatial) echo "$NT < input_$NT" ;;
    ocean_cp|ocean_ncp)
      case $SIZE in
        test|simdev) echo "-n258 -p$NT -e1e-07 -r20000 -t28800" ;;
        simsmall) echo "-n514 -p$NT -e1e-07 -r20000 -t28800" ;;
        simmedium) echo "-n1026 -p$NT -e1e-07 -r20000 -t28800" ;;
        simlarge) echo "-n2050 -p$NT -e1e-07 -r20000 -t28800" ;;
        native) echo "-n4098 -p$NT -e1e-07 -r10000 -t14400" ;;
      esac ;;
    radiosity)
      case $SIZE in
        test) echo "-bf 1.5e-1 -batch -room -p $NT" ;;
        simdev|simsmall) echo "-bf 1.5e-1 -batch -room -p $NT" ;;
        simmedium) echo "-bf 1.5e-2 -batch -room -p $NT" ;;
        simlarge) echo "-bf 1.5e-3 -batch -room -p $NT" ;;
        native) echo "-bf 1.5e-4 -batch -largeroom -p $NT" ;;
      esac ;;
    raytrace)
      case $SIZE in
        test|simdev) echo "-s -p$NT -a4 teapot.env" ;;
        simsmall) echo "-s -p$NT -a8 teapot.env" ;;
        simmedium) echo "-s -p$NT -a2 balls4.env" ;;
        simlarge) echo "-s -p$NT -a8 balls4.env" ;;
        native) echo "-s -p$NT -a128 car.env" ;;
      esac ;;
    volrend)
      case $SIZE in
        test|simdev) echo "$NT head-scaleddown4 4" ;;
        simsmall) echo "$NT head-scaleddown4 20" ;;
        simmedium) echo "$NT head-scaleddown2 50" ;;
        simlarge) echo "$NT head-scaleddown2 100" ;;
        native) echo "$NT head 1000" ;;
      esac ;;
    *) echo "ncl_app: unknown app $APP" >&2; exit 2 ;;
  esac
}
if [ -n "$PKG" ]; then
  # PARSEC's run configuration: sets run_args (and may export variables, e.g. vips's
  # IM_CONCURRENCY).
  CONF=$PKG/parsec/$SIZE.runconf
  [ -f "$CONF" ] || { echo "ncl_app: no $CONF" >&2; exit 2; }
  NTHREADS=$NT
  run_args=""
  . "$CONF"
  A=$run_args
else
  A=$(args) || exit 2
fi
[ -n "$A" ] || { echo "ncl_app: no arguments for $APP $SIZE" >&2; exit 2; }

mkdir -p "$WORK" && WORK=$(cd "$WORK" && pwd) || exit 2 # absolute: the run cds into RUN
RUN=$WORK/$APP.$SIZE.$NT
if [ ! -e "$RUN/.ready" ]; then
  mkdir -p "$RUN"
  if [ -f "$D/inputs/input_$SIZE.tar" ]; then
    tar xf "$D/inputs/input_$SIZE.tar" -C "$RUN" || exit 2
  fi
  if [ -f "$RUN/input.template" ]; then
    sed "s/NUMPROCS/$NT/" "$RUN/input.template" > "$RUN/input_$NT"
  fi
  touch "$RUN/.ready"
fi

cd "$RUN" || exit 2
STATS=$(mktemp)
LOG=$RUN/last.log
t0=$(date +%s.%N)
# The program runs in the background (every wrapper execs, so $! is its pid); a watchdog
# kills it after APP_TIMEOUT s, first sending SIGUSR1 so the library prints where every
# thread is (rc 124, as timeout(1) would give).
if [ "$OPTS" = plain ]; then
  ${NUMA:-} bash -c "exec $BIN $A" >"$LOG" 2>&1 &
else
  ${NUMA:-} env LD_PRELOAD="$NCL_LIB" NCL_IP_EXE="$APP" \
    NCL_OPTS="$OPTS --stats $STATS" bash -c "exec $BIN $A" >"$LOG" 2>&1 &
fi
pid=$!
HUNG=$RUN/.hung.$$
rm -f "$HUNG"
(
  for ((s = 0; s < APP_TIMEOUT; s++)); do
    sleep 1
    kill -0 "$pid" 2>/dev/null || exit 0
  done
  touch "$HUNG"
  [ "$OPTS" = plain ] || { kill -USR1 "$pid" 2>/dev/null; sleep 2; }
  kill -KILL "$pid" 2>/dev/null
) &
wd=$!
wait "$pid"
rc=$?
kill "$wd" 2>/dev/null
wait "$wd" 2>/dev/null
if [ -e "$HUNG" ]; then
  rc=124
  rm -f "$HUNG"
fi
t1=$(date +%s.%N)
secs=$(echo "$t1 - $t0" | bc)
# The report's key=value fields, in FIELDS order ("" if absent).
rep=$(grep -h "ncl_interpose: report" "$STATS" 2>/dev/null | tail -1)
rm -f "$STATS"
vals=""
for k in $FIELDS; do
  v=$(echo "$rep" | tr ' ' '\n' | sed -n "s/^$k=//p" | head -1)
  vals="$vals,$v"
done
echo "$APP,$SIZE,$NT,\"$OPTS\",$secs,$rc$vals"
if [ $rc -ne 0 ]; then
  # Keep the failed run's log: later runs of this program overwrite last.log.
  KEEP=$RUN/fail.$(date +%Y%m%d_%H%M%S).$$.log
  { echo "# rc=$rc opts=$OPTS"; cat "$LOG"; } >"$KEEP"
  echo "ncl_app: $APP exited $rc (log $KEEP)" >&2
fi
