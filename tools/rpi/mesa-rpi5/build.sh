#!/bin/sh
# Cross-compiles libdrm and Mesa (OpenGL ES, V3D and softpipe) on the Mac and
# packs them with tests for the Raspberry Pi 5: off-screen (gles) and on the
# display with GBM (kms).  Needs the results of
# build-world.sh and the GPU modules of build-kernel.sh.  Installs nothing.
# usage: sh build.sh work-directory (new or empty)
# set WITH_VULKAN=1 to also build and stage the Broadcom Vulkan driver (v3dv)
set -e
T=$(cd "$(dirname "$0")" && pwd); SRC=$(cd "$T/../../.." && pwd)
R=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
[ -n "$1" ] || { echo "usage: sh build.sh work-directory"; exit 1; }
mkdir -p "$1"; W=$(cd "$1" && pwd); D=$R/mesa-rpi5/distfiles
[ -z "$(ls -A "$W")" ] || { echo "$W is not empty"; exit 1; }
A=$R/obj$SRC/arm64.aarch64; O=$A/tmp; P=/opt/v3d-mesa; J=${J:-10}; WITH_VULKAN=${WITH_VULKAN:-0}
[ -f "$D/libglvnd-1.7.0.pkg" ] || { echo "sh setup.sh mesa tells what is missing"; exit 1; }
(cd "$D" && shasum -a 256 -c -s "$T/distfiles/SHA256SUMS")

echo "== tools"
python3 -m venv "$W/venv"
"$W/venv/bin/pip" install --no-index --no-deps -q "$D"/*.whl
(cd "$W"/venv/lib/python*/site-packages && patch -s -p1 < "$T/meson-1.13.1-empty-rpath.patch")
mkdir "$W/src" "$W/bison-obj" "$W/pc"
for f in bison-3.8.2 libdrm-2.4.134 mesa-26.3.3; do tar xf "$D/$f.tar.xz" -C "$W/src"; done
(cd "$W/bison-obj" && ../src/bison-3.8.2/configure --prefix="$W/bison" --disable-nls --disable-dependency-tracking && make -j$J && make install) > "$W/bison.log" 2>&1
(cd "$W/src/libdrm-2.4.134" && patch -s -p1 < "$T/../libdrm-rpi5/libdrm-2.4.134-freebsd-platform.patch")
(cd "$W/src/mesa-26.3.3" && patch -s -p1 < "$T/mesa-26.3.3-freebsd-clock-monotonic-raw.patch")
# Official packages of FreeBSD, only to link with: nothing of them runs here.
Y=$W/wayland; mkdir "$Y"
for f in wayland-1.26.0_1 wayland-protocols-1.49 libffi-3.8.2 libepoll-shim-0.0.20240608 libglvnd-1.7.0; do
	tar xf "$D/$f.pkg" -C "$Y" '/usr/local/*'; done
for f in wayland-client wayland-server wayland-egl-backend epoll-shim libffi libglvnd; do
	sed "s|^prefix=.*|prefix=$Y/usr/local|; s|=/usr/local|=$Y/usr/local|" "$Y/usr/local/libdata/pkgconfig/$f.pc" > "$W/pc/$f.pc"; done
# libEGL has to name these two as well: its path to them does not hold for the
# libraries that libwayland-client needs.
sed "s|-lwayland-client|& -Wl,--no-as-needed -lepoll-shim -lffi -Wl,--as-needed|" "$W/pc/wayland-client.pc" > "$W/pc/new"
mv "$W/pc/new" "$W/pc/wayland-client.pc"
sed "s|^prefix=.*|prefix=$Y/usr/local|" "$Y/usr/local/share/pkgconfig/wayland-protocols.pc" > "$W/pc/wayland-protocols.pc"
printf '#!/bin/sh\nexec python3 -I "%s" "$@"\n' "$T/wayland-scanner.py" > "$W/venv/bin/wayland-scanner"
chmod 755 "$W/venv/bin/wayland-scanner"
export PATH="$W/venv/bin:$W/bison/bin:$PATH"
cat > "$W/cross.ini" <<E
[constants]
f = ['--target=aarch64-unknown-freebsd16.0', '--sysroot=$O', '-B$R/tools-xbin', '-mcpu=cortex-a76']
[binaries]
c = '/usr/bin/clang'
cpp = '/usr/bin/clang++'
ar = '$O/usr/bin/llvm-ar'
nm = '$O/usr/bin/llvm-nm'
strip = '$O/usr/bin/llvm-strip'
c_ld = '$R/tools-xbin/ld.lld'
cpp_ld = '$R/tools-xbin/ld.lld'
pkg-config = 'pkgconf'
[built-in options]
c_args = f + ['-Wno-unused-command-line-argument']
cpp_args = f + ['-Wno-unused-command-line-argument', '-stdlib=libc++']
c_link_args = f + ['-Wl,--undefined-version', '-Wl,-z,origin', '-Wl,-rpath,\$ORIGIN/wayland:\$ORIGIN/../wayland:\$ORIGIN/..']
cpp_link_args = f + ['-Wl,--undefined-version', '-Wl,-z,origin', '-Wl,-rpath,\$ORIGIN/wayland:\$ORIGIN/../wayland:\$ORIGIN/..', '-stdlib=libc++']
[properties]
pkg_config_libdir = ['$W/pc']
needs_exe_wrapper = true
[host_machine]
system = 'freebsd'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
E

build() {	# name source options...
	n=$1; s=$2; shift 2
	echo "== $n"
	{ meson setup "$W/$n" "$W/src/$s" --cross-file "$W/cross.ini" --prefix=$P --libdir=lib --buildtype=release --wrap-mode=nodownload "$@" &&
	    ninja -C "$W/$n" -j$J && DESTDIR=$DEST meson install -C "$W/$n"; } > "$W/$n.log" 2>&1 || { tail -20 "$W/$n.log"; exit 1; }
}
DEST=$W/stage; build libdrm libdrm-2.4.134 -Dauto_features=disabled -Dtests=false -Dudev=false
sed "s|^prefix=.*|prefix=$W/stage$P|" "$W/stage$P/libdata/pkgconfig/libdrm.pc" > "$W/pc/libdrm.pc"
sed "s|=/usr|=$O/usr|; s|=/lib|=$O/lib|" "$O/usr/libdata/pkgconfig/zlib.pc" > "$W/pc/zlib.pc"
mesa() {	# name glvnd
	build $1 mesa-26.3.3 -Dglvnd=$2 -Dgallium-drivers=v3d,softpipe -Dvulkan-drivers= -Dplatforms=wayland -Dlegacy-wayland= -Degl-native-platform=surfaceless \
    -Degl=enabled -Dgles2=enabled -Dgles1=disabled -Dopengl=true -Dgbm=enabled -Dglx=disabled \
    -Dllvm=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dzstd=disabled -Dzlib=enabled -Dshader-cache=enabled \
    -Dlibunwind=disabled -Dvalgrind=disabled -Dlmsensors=disabled -Ddisplay-info=disabled -Dxlib-lease=disabled \
    -Dspirv-tools=disabled -Dbuild-tests=false -Dvideo-codecs= -Dallow-kcmp=disabled
}
# The second one is for programs that use the libraries of the package libglvnd.
# Only its libEGL_mesa differs, which works with the libgallium of the first.
DEST=$W/stage; mesa mesa disabled
DEST=$W/stage-glvnd; mesa mesa-glvnd enabled
if [ "$WITH_VULKAN" = 1 ]; then
	# Separate opt-in stage for the Broadcom Vulkan ICD (v3dv).
	DEST=$W/stage-vulkan; build mesa-vulkan mesa-26.3.3 \
	    -Dglvnd=disabled -Dgallium-drivers= -Dvulkan-drivers=broadcom -Dvulkan-layers= \
	    -Dplatforms=wayland -Dlegacy-wayland= \
	    -Degl=disabled -Dgles2=disabled -Dgles1=disabled -Dopengl=false -Dgbm=disabled -Dglx=disabled \
	    -Dllvm=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dzstd=disabled -Dzlib=enabled -Dshader-cache=enabled \
	    -Dlibunwind=disabled -Dvalgrind=disabled -Dlmsensors=disabled -Ddisplay-info=disabled -Dxlib-lease=disabled \
	    -Dspirv-tools=disabled -Dbuild-tests=false -Dvideo-codecs= -Dallow-kcmp=disabled
fi

echo "== package"
G=$W/pack/gles; L=$W/stage$P; mkdir -p "$G/lib"
"$R/tools-xbin/clang" -target aarch64-unknown-freebsd16.0 --sysroot="$O" -B"$R/tools-xbin" --ld-path="$R/tools-xbin/ld.lld" \
    -O2 -Wall -Wextra -I"$L/include" -o "$G/glestest" "$T/glestest.c" -L"$L/lib" -lEGL -lGLESv2 -lm -Wl,-rpath-link,"$L/lib"
for l in libEGL.so.1 libGLESv2.so.2 libdrm.so.2 libgallium-26.3.3.so; do
	cp -L "$L/lib/$l" "$G/lib/$l"; "$O/usr/bin/llvm-objcopy" --strip-unneeded "$G/lib/$l"; done
# For systems without the package wayland.  Its own libraries come first, as the
# programs that use Wayland load them before libEGL.
mkdir "$G/lib/wayland"
for l in libwayland-client.so.0 libepoll-shim.so.0 libffi.so.8; do
	cp -L "$Y/usr/local/lib/$l" "$G/lib/wayland/$l"; done
for f in wayland-1.26.0_1 wayland-protocols-1.49 libepoll-shim-0.0.20240608 libffi-3.8.2; do
	cp "$Y/usr/local/share/licenses/$f/MIT" "$G/lib/wayland/LICENCE.${f%%-[0-9]*}"; done
cp "$T/test.sh" "$G/"
for K in RPI5 RPI5-NODEBUG; do mkdir "$G/$K"; cp "$A/sys/$K/modules$SRC/sys/modules/v3d/v3d.ko" "$G/$K/"; done
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 --uname root --gname wheel -cJf "$W/rpi5-gles-test.txz" -C "$W/pack" gles

k=$W/packk/kms; mkdir -p "$k"; cp -R "$G/lib" "$G/glestest" "$G/RPI5" "$G/RPI5-NODEBUG" "$k/"; mkdir "$k/lib/gbm"
CC="$R/tools-xbin/clang -target aarch64-unknown-freebsd16.0 --sysroot=$O -B$R/tools-xbin --ld-path=$R/tools-xbin/ld.lld -O2 -Wall -Wextra"
for l in libgbm.so.1 gbm/dri_gbm.so; do
	cp -L "$L/lib/$l" "$k/lib/$l"; "$O/usr/bin/llvm-objcopy" --strip-unneeded "$k/lib/$l"; done
mkdir "$k/lib/glvnd"; cp "$k/lib/libdrm.so.2" "$k/lib/libgbm.so.1" "$k/lib/glvnd/"
cp -L "$W/stage-glvnd$P/lib/libEGL_mesa.so.0" "$W/stage-glvnd$P/share/glvnd/egl_vendor.d/50_mesa.json" "$k/lib/glvnd/"
"$O/usr/bin/llvm-objcopy" --strip-unneeded "$k/lib/glvnd/libEGL_mesa.so.0"
$CC -I"$L/include" -o "$k/gpubench" "$T/gpubench.c" -L"$L/lib" -lEGL -lGLESv2 -Wl,-rpath-link,"$L/lib"
$CC -I"$L/include" -I"$L/include/libdrm" -o "$k/kmsgles" "$T/kmsgles.c" -L"$L/lib" -lEGL -lGLESv2 -lgbm -ldrm -lm -Wl,-rpath-link,"$L/lib"
for x in stable/xdg-shell/xdg-shell unstable/xdg-decoration/xdg-decoration-unstable-v1; do
	n=$(basename "$x" -unstable-v1); x=$Y/usr/local/share/wayland-protocols/$x.xml
	wayland-scanner --include-core-only client-header "$x" "$W/$n-client-protocol.h"
	wayland-scanner --include-core-only private-code "$x" "$W/$n.c"; done
mkdir "$k/bin"; cp "$T/gpu-run" "$T/cpu-run" "$k/bin/"
$CC -I"$L/include" -I"$Y/usr/local/include" -I"$W" -o "$k/bin/wlgles" "$T/wlgles.c" "$W/xdg-shell.c" "$W/xdg-decoration.c" -L"$L/lib" -L"$Y/usr/local/lib" \
    -lEGL -lGLESv2 -lwayland-egl -lwayland-client -lm -Wl,-rpath-link,"$L/lib:$Y/usr/local/lib"
$CC -DDESKTOP_GL -I"$L/include" -I"$Y/usr/local/include" -I"$W" -o "$k/bin/wlgl" "$T/wlgles.c" "$W/xdg-shell.c" "$W/xdg-decoration.c" -L"$L/lib" -L"$Y/usr/local/lib" \
    -lEGL -lGL -lwayland-egl -lwayland-client -lm -Wl,-rpath-link,"$L/lib:$Y/usr/local/lib" -Wl,--allow-shlib-undefined
$CC -o "$k/fbprobe" "$T/fbprobe.c"
for t in kmstest drmtest drmjob; do $CC -Wno-unused-const-variable -Wno-unused-parameter -I"$SRC/sys" -o "$k/$t" "$SRC/tools/tools/v3dtest/$t.c"; done
$CC -o "$k/asuser" "$T/asuser.c" -lutil
cp "$T/kms-test.sh" "$k/test.sh"; cp "$T/desktop.sh" "$k/"
for K in RPI5 RPI5-NODEBUG; do cp "$A/sys/$K/modules$SRC/sys/modules/rpi_kms/rpi_kms.ko" "$k/$K/"; done
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 --uname root --gname wheel -cJf "$W/rpi5-kms-test.txz" -C "$W/packk" kms
if [ "$WITH_VULKAN" = 1 ]; then
	echo "== vulkan package"
	VKL=$(echo "$R"/packages-desktop/All/vulkan-loader-*.pkg)
	[ -f "$VKL" ] || { echo "missing $R/packages-desktop/All/vulkan-loader-*.pkg" >&2; exit 1; }
	mkdir -p "$W/vulkan-loader"
	tar xf "$VKL" -C "$W/vulkan-loader" '/usr/local/*'
	V=$W/packv/vulkan; VL=$W/stage-vulkan$P
	mkdir -p "$V/bin" "$V/lib/wayland" "$V/share/vulkan/icd.d"
	cp -L "$VL/lib/libvulkan_broadcom.so" "$V/lib/libvulkan_broadcom.so"
	"$O/usr/bin/llvm-objcopy" --strip-unneeded "$V/lib/libvulkan_broadcom.so"
	cp -L "$L/lib/libdrm.so.2" "$V/lib/wayland/libdrm.so.2"
	"$O/usr/bin/llvm-objcopy" --strip-unneeded "$V/lib/wayland/libdrm.so.2"
	for l in libwayland-client.so.0 libepoll-shim.so.0 libffi.so.8; do
		cp -L "$Y/usr/local/lib/$l" "$V/lib/wayland/$l"
	done
	sed 's|"library_path"[[:space:]]*:[[:space:]]*"[^"]*"|"library_path": "../../../lib/libvulkan_broadcom.so"|' \
	    "$VL/share/vulkan/icd.d/broadcom_icd.aarch64.json" \
	    > "$V/share/vulkan/icd.d/broadcom_icd.aarch64.json"
	VKCC="$R/tools-xbin/clang -target aarch64-unknown-freebsd16.0 --sysroot=$O -B$R/tools-xbin --ld-path=$R/tools-xbin/ld.lld -O2 -Wall -Wextra -Werror"
	$VKCC -I"$W/src/mesa-26.3.3/include" -o "$V/bin/vkgfxtest" "$T/vkgfxtest.c" \
	    -L"$W/vulkan-loader/usr/local/lib" -lvulkan
	$VKCC -I"$W/src/mesa-26.3.3/include" -I"$Y/usr/local/include" -I"$W" \
	    -o "$V/bin/vkwsi" "$T/vkwsi.c" "$W/xdg-shell.c" \
	    -L"$W/vulkan-loader/usr/local/lib" -L"$Y/usr/local/lib" \
	    -lvulkan -lwayland-client -Wl,-rpath-link,"$Y/usr/local/lib"
	cp "$W/src/mesa-26.3.3/docs/license.rst" "$V/LICENCE.mesa"
	sed -n '/^ \* Copyright/,/\*\//p' "$W/src/libdrm-2.4.134/xf86drm.h" \
	    > "$V/LICENCE.libdrm"
	cp "$Y/usr/local/share/licenses/wayland-1.26.0_1/MIT" "$V/LICENCE.wayland"
	cp "$Y/usr/local/share/licenses/libffi-3.8.2/MIT" "$V/LICENCE.libffi"
	cp "$Y/usr/local/share/licenses/libepoll-shim-0.0.20240608/MIT" \
	    "$V/LICENCE.libepoll-shim"
	COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 --uname root --gname wheel -cJf "$W/rpi5-vulkan-test.txz" -C "$W/packv" vulkan
fi
ls -l "$W"/rpi5-*-test.txz
