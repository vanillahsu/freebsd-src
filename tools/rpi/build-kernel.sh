#!/bin/sh
# Cross-build an arm64 kernel. usage: build-kernel.sh [KERNCONF] [extra make args]
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
# Next to the source tree: obj/, tools-xbin/, logs, images and the files that
# are not in the repository, see README.md
ROOT=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
CONF=${1:-GENERIC}; [ $# -gt 0 ] && shift
# iwlwifi and rtw89 (PCIe Wi-Fi cards) need a newer clang than the one of Xcode.
SKIP=${SKIP_MODULES-iwlwifi rtw89}
cd "$SRC" || exit 1
rm -f "$ROOT/obj/kernel.$CONF.ok"
# Repair dangling legacy rm symlink left by macOS/cross-build staging so builds
# do not fail with "rm: command not found".
rm_link="$ROOT/obj$SRC/arm64.aarch64/tmp/legacy/bin/rm"
if [ -L "$rm_link" ] && [ ! -e "$rm_link" ]; then
    ln -sf /bin/rm "$rm_link"
fi
MAKEOBJDIRPREFIX="$ROOT/obj" python3 tools/build/make.py \
    --cross-bindir="$ROOT/tools-xbin" TARGET=arm64 TARGET_ARCH=aarch64 \
    -j${JOBS:-10} buildkernel KERNCONF="$CONF" -DWITHOUT_CLEAN \
    WITHOUT_MODULES="$SKIP" "$@" \
    > "$ROOT/kernel-$CONF.log" 2>&1
rc=$?
[ $rc != 0 ] || : > "$ROOT/obj/kernel.$CONF.ok"
echo "rc=$rc"
grep -n 'error:\|\*\*\* \[' "$ROOT/kernel-$CONF.log" | head -40
exit $rc
