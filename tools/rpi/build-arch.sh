#!/bin/sh
# Check that a kernel for another platform still builds.
# usage: build-arch.sh TARGET TARGET_ARCH KERNCONF
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
# Next to the source tree: obj/, tools-xbin/, logs, images and the files that
# are not in the repository, see README.md
ROOT=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
cd "$SRC" || exit 1
L="$ROOT/kernel-$1-$3.log"
: > "$L"
for t in kernel-toolchain "buildkernel KERNCONF=$3 -DNO_MODULES"; do
	MAKEOBJDIRPREFIX="$ROOT/obj" python3 tools/build/make.py \
	    --cross-bindir="$ROOT/tools-xbin" TARGET=$1 TARGET_ARCH=$2 \
	    -j${JOBS:-5} $t -DWITHOUT_CLEAN >> "$L" 2>&1 || { echo "$1 $3: failed in $t"; grep -n 'error:\|\*\*\* \[' "$L" | head; exit 1; }
done
echo "$1 $3: ok"
