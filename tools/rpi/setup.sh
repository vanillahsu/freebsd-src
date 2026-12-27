#!/bin/sh
# Prepares the directory next to the source tree, on macOS: makes obj/ and
# tools-xbin/, and checks the files that are not in the repository.  Downloads nothing.
# usage: setup.sh [rpi5|rpi4|mesa ...]   (default: rpi5)
#   LLD=path   the linker, if it is not found
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "${RPI_WORK:-$SRC/..}" && pwd) || exit 1
[ $# != 0 ] || set -- rpi5
for b; do
	case $b in rpi5|rpi4|mesa) ;; *) echo "unknown: $b" >&2; exit 2 ;; esac
done
bad=0
mkdir -p "$ROOT/obj" || exit 1

t=$ROOT/tools-xbin
if [ -x "$t/clang" ] && [ -x "$t/ld.lld" ]; then
	echo "ok       tools-xbin"
else
	# The clang of Xcode has no lld, the one of Rust works as well.
	[ -n "$LLD" ] || LLD=$(command -v ld.lld)
	[ -n "$LLD" ] || for f in /opt/homebrew/opt/lld/bin/ld.lld \
	    "$(rustc --print sysroot 2> /dev/null)"/lib/rustlib/*/bin/rust-lld; do
		[ -x "$f" ] && { LLD=$f; break; }
	done
	if [ -x "$LLD" ]; then
		mkdir -p "$t"
		printf '#!/bin/sh\nexec /usr/bin/clang "$@"\n' > "$t/clang"
		printf '#!/bin/sh\nexec /usr/bin/clang++ "$@"\n' > "$t/clang++"
		printf '#!/bin/sh\nexec /usr/bin/clang --driver-mode=cpp "$@"\n' \
		    > "$t/clang-cpp"
		chmod 755 "$t/clang" "$t/clang++" "$t/clang-cpp"
		ln -sf "$LLD" "$t/ld.lld"
		echo "made     tools-xbin, with $LLD"
	else
		echo "MISSING  ld.lld: install lld or Rust, or set LLD"
		bad=1
	fi
fi

# Lines of external.sha256: what it is for, SHA-256, file
while read -r use sum file; do
	case $use in ''|\#*) continue ;; esac
	for b; do
		case ,$use, in *,$b,*) ;; *) continue ;; esac
		if [ ! -f "$ROOT/$file" ]; then
			echo "MISSING  $file"; bad=1
		elif [ "$(shasum -a 256 < "$ROOT/$file" | cut -d' ' -f1)" != "$sum" ]; then
			echo "DIFFERS  $file"; bad=1
		else
			echo "ok       $file"
		fi
		break
	done
done < "$HERE/external.sha256"
[ $bad = 0 ] || echo "The sources of the files are in README.md."
exit $bad
