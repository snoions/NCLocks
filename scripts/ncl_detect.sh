#!/bin/bash
# Negative-test driver for bugs that are caught only probabilistically.
#
#   ncl_detect.sh N cmd args...
#
# Runs cmd up to N times and exits 1 as soon as one run fails (the injected bug
# was detected); exits 0 only if all N runs passed (the bug went unnoticed).
# Use it with WILL_FAIL, as for a single run. A single run of e.g.
# hot_detects_stale_hot_mode catches the bug every time on an idle machine but
# missed it in about half the runs with four copies at once (ctest -j4): the bad
# interleaving needs a hot claim inside a cold node's stale window, and
# oversubscription makes it rare. N attempts turn a miss probability p into p^N.
set -u
n=$1; shift
for ((i = 1; i <= n; i++)); do
    "$@"
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "ncl_detect: detected in attempt $i of $n (exit $rc)"
        exit 1
    fi
    echo "ncl_detect: attempt $i of $n passed, bug not detected"
done
echo "ncl_detect: not detected in $n attempts"
exit 0
