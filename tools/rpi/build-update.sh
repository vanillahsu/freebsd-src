#!/bin/sh
# Make a package that updates a running Raspberry Pi 5 without a new SD card:
# a kernel with its modules, and the files that the image adds to FreeBSD.
# Run build-kernel.sh first.  FreeBSD's own programs are not updated.
# On the board, rpi5-update.sh installs it; that script explains how.
#
# usage: build-update.sh [-f] [-K conf] [-o package]
#   -f  also when the kernel does not match the source
#   -K  the kernel (default: RPI5-NODEBUG)
#   -o  the package (default: rpi5-update.txz next to the source tree)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
board=rpi5 doc=RPI5.md force= conf=RPI5-NODEBUG out=$ROOT/rpi5-update.txz
usage() { sed -n '/^# usage/,/^#   -o/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
while getopts fK:o: opt; do
	case $opt in
	f) force=yes ;;
	K) conf=$OPTARG ;;
	o) out=$OPTARG ;;
	*) usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# = 0 ] || usage
die() { echo "build-update.sh: $*" >&2; exit 1; }
case $conf in RPI5|RPI5-NODEBUG) ;; *) die "unknown kernel $conf" ;; esac
case $out in /*) ;; *) out=$PWD/$out ;; esac
obj=$ROOT/obj$SRC/arm64.aarch64
[ -f "$ROOT/obj/world.opts" ] || die "run build-world.sh first"
kernel=$obj/sys/$conf/kernel
# build-kernel.sh writes the second one when the kernel and all modules are built.
[ -f "$kernel" ] && [ -f "$ROOT/obj/kernel.$conf.ok" ] ||
    die "run build-kernel.sh $conf first"

commit=$(git -C "$SRC" rev-parse --short=11 HEAD)
# The commit that the kernel names, without the date and the directory
built=$(strings "$kernel" |
    sed -n 's/^@(#)FreeBSD [^ ]* #[0-9]* \([^:]*\):.*/\1/p' | head -1)
[ -n "$built" ] || die "cannot read the version of $kernel"
mismatch() {
	[ -n "$force" ] || die "$* (-f to go on)"
	echo "WARNING: $*" >&2
}
case $built in *-dirty) mismatch "the kernel was built with changes that are not committed" ;; esac
from=${built%-dirty}; from=${from##*-}
if ! git -C "$SRC" diff --quiet "$from" -- sys 2> /dev/null; then
	mismatch "the kernel is from $built, but sys/ has changed since then"
fi
id=$(date -u +%Y%m%d-%H%M%S)-$commit

work=$(mktemp -d "$ROOT/update.XXXXXX")
trap 'chmod -R u+w "${work:?}" 2>/dev/null; rm -rf "${work:?}"' EXIT
trap 'exit 1' HUP INT TERM
log=$ROOT/update.log
: > "$log"
dest=$work/root meta=$work/METALOG pkg=$work/rpi5-update
mkdir -p "$dest/root" "$pkg/files"
. "$HERE/board-files.sh"

echo "installing the kernel $conf"
mk installkernel KERNCONF=$conf KODIR=/boot/kernel.new \
    WITHOUT_KERNEL_SYMBOLS=yes WITHOUT_MODULES="${SKIP_MODULES-iwlwifi rtw89}"
mv "$dest/boot/kernel.new" "$pkg/kernel"
[ -s "$pkg/kernel/kernel" ] || die "no kernel was installed"
# The files of the image, and nothing else
: > "$meta"
board_files
# mode and path of each file
sed -n 's/^\.\/\([^ ]*\) type=file .* mode=0*\([0-7]*\)$/\2 \1/p' "$meta" |
    LC_ALL=C sort -k 2 > "$pkg/MODES"
[ -s "$pkg/MODES" ] || die "no files"
[ -z "$(find "$dest/usr" "$dest/root" "$dest/boot/firmware" -type l)" ] ||
    die "symbolic links are not supported"
while read -r mode path; do
	mkdir -p "$pkg/files/${path%/*}"
	cp "$dest/$path" "$pkg/files/$path"
done < "$pkg/MODES"
# Modules that were copied by hand for tests.  They hide those of the kernel.
for k in RPI5 RPI5-NODEBUG; do
	for m in v3d rpi_kms; do
		echo "usr/local/rpi5-gpu/$k/$m.ko"
	done
done > "$pkg/OBSOLETE"
osreldate=$(sed -n 's/^#define[[:space:]]*__FreeBSD_version[[:space:]]*\([0-9]*\).*/\1/p' \
    "$SRC/sys/sys/param.h")
case $osreldate in ""|*[!0-9]*) die "cannot read __FreeBSD_version" ;; esac
cat > "$pkg/VERSION" <<EOT
id=$id
conf=$conf
built=$built
osreldate=$osreldate
EOT
cp "$HERE/rpi5-update.sh" "$HERE/rpi5_update" "$pkg/"
chmod -R u+w "$pkg"
# Some modules are links to others.  Files are checked by SUMS, links by this.
(cd "$pkg" && find . -type l | LC_ALL=C sort |
    while read -r f; do echo "$f $(readlink "$f")"; done) > "$pkg/LINKS"
(cd "$pkg" && find . -type f ! -name SUMS | LC_ALL=C sort |
    while read -r f; do shasum -a 256 "$f"; done) > "$work/SUMS"
[ "$(wc -l < "$work/SUMS")" -eq "$(find "$pkg" -type f | wc -l)" ] ||
    die "cannot make the checksums"
mv "$work/SUMS" "$pkg/SUMS"
echo "packing"
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
    --uname root --gname wheel -cJf "$work/out.txz" -C "$work" rpi5-update
mv "$work/out.txz" "$out"
cat "$pkg/VERSION"
ls -l "$out"
