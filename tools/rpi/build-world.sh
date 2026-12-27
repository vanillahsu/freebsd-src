#!/bin/sh
# Cross-build the arm64 userland for the SD card image (build-image.sh).
# usage: build-world.sh [extra make args]
# FULL=1 also builds the compiler and the debugger (much slower).
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
# Next to the source tree: obj/, tools-xbin/, logs, images and the files that
# are not in the repository, see README.md
ROOT=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
OPTS="WITHOUT_TESTS=yes WITHOUT_LIB32=yes WITHOUT_DEBUG_FILES=yes"
[ -n "$FULL" ] || OPTS="$OPTS WITHOUT_TOOLCHAIN=yes WITHOUT_CLANG=yes
    WITHOUT_LLD=yes WITHOUT_LLDB=yes"
# makefs and mkimg for build-image.sh
OPTS="$OPTS WITH_DISK_IMAGE_TOOLS_BOOTSTRAP=yes"
for a in "$@"; do
	case $a in
	*[[:space:]]*) echo "white space in '$a' is not supported" >&2; exit 2 ;;
	esac
done
# Says that the last build succeeded, and how it was made
rm -f "$ROOT/obj/world.opts"
cd "$SRC" || exit 1
MAKEOBJDIRPREFIX="$ROOT/obj" python3 tools/build/make.py \
    --cross-bindir="$ROOT/tools-xbin" TARGET=arm64 TARGET_ARCH=aarch64 \
    -j"${JOBS:-10}" buildworld -DWITHOUT_CLEAN $OPTS "$@" \
    > "$ROOT/world.log" 2>&1
rc=$?
echo "rc=$rc"
[ $rc = 0 ] && echo "$OPTS $*" > "$ROOT/obj/world.opts"
grep -n ' error:\|\*\*\* \[' "$ROOT/world.log" | head -40
exit $rc
