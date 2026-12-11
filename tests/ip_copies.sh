#!/bin/sh
# ctest ip_copies: two copies of ncl_ip_test under the interposer's --host mode, sharing one
# region in a /dev/shm file (the shared device's stand-in): one --create, then both copies
# at once. Both must pass, and report their static mutexes placed without fallback.
#   ip_copies.sh LIB TEST_BIN
LIB=$1 BIN=$2
f=$(mktemp /dev/shm/ncl.ipc.XXXXXX) || exit 1
out=$(mktemp -d) || exit 1
trap 'rm -f -- "$f"; rm -rf -- "$out"' EXIT
NCL_RUN_ID=ipc.$$
export NCL_RUN_ID
O="-a reactive -b cached-flush -M local -n 4 -t 2 -l 16384 --nopin --dev $f"
LD_PRELOAD=$LIB NCL_IP_EXE=true NCL_OPTS="$O --host 0/2 --create" /bin/true || exit 1
for h in 0 1; do
  LD_PRELOAD=$LIB NCL_IP_EXE=ncl_ip_test NCL_OPTS="$O --host $h/2 --stats $out/st$h" \
    timeout 100 "$BIN" 4 20000 16 20000 >"$out/log$h" 2>&1 &
  eval "p$h=\$!"
done
rc=0
wait "$p0" || rc=1
wait "$p1" || rc=1
cat "$out/log0" "$out/log1"
grep -h 'report' "$out/st0" "$out/st1" | tr ' ' '\n' | grep -E '^(host|static_locks|nondet_locks|acquires)='
grep -q 'nondet_locks=0' "$out/st0" && grep -q 'nondet_locks=0' "$out/st1" || rc=1
[ $rc -eq 0 ] && echo "ip_copies: PASS" || echo "ip_copies: FAIL"
exit $rc
