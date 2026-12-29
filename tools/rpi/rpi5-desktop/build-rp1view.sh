#!/bin/sh
# Cross-compiles rp1view, the live picture of the camera for the desktop.  Needs
# the results of build-world.sh, and the packages wayland and wayland-protocols
# from rpi5-ab/packages.py fetch, only to link with.  Installs nothing.
# usage: sh build-rp1view.sh package-directory work-directory
# The work directory gets the program.
set -e
T=$(cd "$(dirname "$0")" && pwd); SRC=$(cd "$T/../../.." && pwd)
R=$(cd "${RPI_WORK:-$SRC/..}" && pwd); C=$SRC/tools/tools/rp1cam
[ $# = 2 ] || { echo "usage: sh build-rp1view.sh package-directory work-directory" >&2; exit 2; }
P=$(cd "$1" && pwd); mkdir -p "$2/wl"; W=$(cd "$2" && pwd); Y=$W/wl/usr/local
[ ! -d "$P/All" ] || P=$P/All
for p in wayland wayland-protocols; do
	f=$(ls "$P/$p"-[0-9]*.pkg)
	[ -f "$f" ] || { echo "not exactly one package $p in $P" >&2; exit 1; }
	tar xf "$f" -C "$W/wl" '/usr/local/*'
done
set --
for x in stable/xdg-shell/xdg-shell stable/viewporter/viewporter \
    unstable/xdg-decoration/xdg-decoration-unstable-v1; do
	n=$(basename "$x" -unstable-v1); x=$Y/share/wayland-protocols/$x.xml
	python3 -I "$T/../mesa-rpi5/wayland-scanner.py" --include-core-only \
	    client-header "$x" "$W/$n-client-protocol.h"
	python3 -I "$T/../mesa-rpi5/wayland-scanner.py" --include-core-only \
	    private-code "$x" "$W/$n.c"
	set -- "$@" "$W/$n.c"
done
"$R/tools-xbin/clang" -target aarch64-unknown-freebsd16.0 \
    --sysroot="$R/obj$SRC/arm64.aarch64/tmp" -B"$R/tools-xbin" \
    --ld-path="$R/tools-xbin/ld.lld" -mcpu=cortex-a76 -O2 -Wall -Wextra \
    -I"$W" -I"$Y/include" -o "$W/rp1view" "$C/rp1view.c" "$C/camera.c" \
    "$C/convert.c" "$C/png.c" "$@" -L"$Y/lib" -lwayland-client -lz -lm \
    -Wl,-rpath,/usr/local/lib -Wl,--allow-shlib-undefined -s
