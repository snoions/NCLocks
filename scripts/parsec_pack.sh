#!/bin/bash
# Pack only what scripts/ncl_app.sh needs from a built PARSEC tree, for copying to a host
# without room for the whole tree (~11 GB):
#
#   parsec_pack.sh SIZE OUT.tar.gz APP...       APP: a program name, "splash" or "parsec"
#
# Per program: its gcc-pthreads binary, inputs/input_SIZE.tar and, for PARSEC packages,
# parsec/SIZE.runconf. Unpack on the target with `tar xzf OUT.tar.gz -C DIR` and point
# PARSEC at DIR/parsec-3.0 (or unpack next to the repo: ../parsec/parsec-3.0). The binaries
# link only the system's libc/libm/libstdc++, so the target needs a compatible glibc.
# Environment: PARSEC (default ../parsec/parsec-3.0 next to this repo).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
[ $# -ge 3 ] || { echo "usage: $0 SIZE OUT.tar.gz APP... (APP: name, splash, parsec)" >&2; exit 2; }
SIZE=$1 OUT=$2; shift 2
PARSEC=${PARSEC:-$ROOT/../parsec/parsec-3.0}
PARSEC=$(cd "$PARSEC" && pwd)
SPLASH="barnes fmm ocean_cp ocean_ncp radiosity raytrace volrend water_nsquared water_spatial"
PKGS="fluidanimate streamcluster dedup bodytrack vips ferret"
apps=""
for a in "$@"; do
  case $a in splash) apps="$apps $SPLASH" ;; parsec) apps="$apps $PKGS" ;; *) apps="$apps $a" ;; esac
done
PLAT=amd64-linux.gcc-pthreads
files=()
for a in $apps; do
  if [ -d "$PARSEC/ext/splash2x/apps/$a" ]; then
    d=ext/splash2x/apps/$a
  elif [ -d "$PARSEC/pkgs/apps/$a" ]; then
    d=pkgs/apps/$a
  elif [ -d "$PARSEC/pkgs/kernels/$a" ]; then
    d=pkgs/kernels/$a
  else
    echo "parsec_pack: unknown program $a" >&2; exit 2
  fi
  [ -x "$PARSEC/$d/inst/$PLAT/bin/$a" ] || { echo "parsec_pack: $a not built" >&2; exit 2; }
  files+=("$d/inst/$PLAT/bin/$a")
  [ -f "$PARSEC/$d/inputs/input_$SIZE.tar" ] && files+=("$d/inputs/input_$SIZE.tar")
  [ -f "$PARSEC/$d/parsec/$SIZE.runconf" ] && files+=("$d/parsec/$SIZE.runconf")
done
tar czf "$OUT" -C "$(dirname "$PARSEC")" "${files[@]/#/$(basename "$PARSEC")/}"
echo "$OUT: $(du -h "$OUT" | cut -f1), ${#files[@]} files"
