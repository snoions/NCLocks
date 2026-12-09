#!/bin/bash
# Prints what the multi-host setup needs to know about this host (read-only, no root needed).
# Run on every host and send back the output:
#   scripts/host_probe.sh [OTHER_HOST ...]   # OTHER_HOSTs: checks password-less ssh to them
set -u
sec() { printf '\n== %s\n' "$*"; }
sec host; hostname; uname -r; cat /etc/os-release 2>/dev/null | grep -E '^PRETTY_NAME'
sec cpu
lscpu | grep -E '^(Model name|Socket|Core|Thread|CPU\(s\)|NUMA node)'
for f in clwb clflushopt; do grep -qw $f /proc/cpuinfo && echo "$f: yes" || echo "$f: NO"; done
sec numa; numactl -H 2>/dev/null || echo "numactl missing"
sec "dax devices"
ls -l /dev/dax* 2>/dev/null || echo "no /dev/dax*"
for d in /dev/dax*; do
  [ -c "$d" ] || continue
  mm=$(printf '%d:%d' 0x$(stat -c %t "$d") 0x$(stat -c %T "$d")); s=/sys/dev/char/$mm
  echo "$d: size=$(cat $s/size 2>/dev/null) align=$(cat $s/align 2>/dev/null)" \
       "target_node=$(cat $s/target_node 2>/dev/null) numa_node=$(cat $s/numa_node 2>/dev/null)" \
       "access=$( [ -r "$d" ] && [ -w "$d" ] && echo rw || echo NO)"
done
sec daxctl; daxctl list -D -R 2>&1 | head -60 || true
sec cxl; cxl list -M -D -R 2>&1 | head -60 || true
sec "memory nodes online as RAM"
for n in /sys/devices/system/node/node*; do
  echo "$(basename $n): $(grep MemTotal $n/meminfo | awk '{print $4,$5}') cpus=$(cat $n/cpulist)"
done
sec storage; df -h "$HOME" . /tmp /dev/shm 2>/dev/null; stat -f -c 'cwd fs: %T' .
sec tools; for t in cmake gcc make ssh flock setarch numactl daxctl; do
  printf '%-8s %s\n' $t "$(command -v $t || echo MISSING)"; done
sec "ssh to other hosts"
for h in "$@"; do
  if ssh -o BatchMode=yes -o ConnectTimeout=5 "$h" 'hostname; ls -d '"$PWD"' 2>/dev/null || echo "no $PWD there"' 2>&1; then
    :; else echo "$h: ssh failed"; fi
done
