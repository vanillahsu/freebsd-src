#!/bin/sh
# Cross-compiles libdrm and Mesa (OpenGL ES, V3D and softpipe) on the Mac and
# packs them with tests for the Raspberry Pi 5: off-screen (gles) and on the
# display with GBM (kms).  Needs the results of
# build-world.sh and the GPU modules of build-kernel.sh.  Installs nothing.
# usage: sh build.sh work-directory (new or empty)
set -e
T=$(cd "$(dirname "$0")" && pwd); SRC=$(cd "$T/../../.." && pwd)
R=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
[ -n "$1" ] || { echo "usage: sh build.sh work-directory"; exit 1; }
mkdir -p "$1"; W=$(cd "$1" && pwd); D=$R/mesa-rpi5/distfiles
[ -z "$(ls -A "$W")" ] || { echo "$W is not empty"; exit 1; }
A=$R/obj$SRC/arm64.aarch64; O=$A/tmp; P=/opt/v3d-mesa; J=${J:-10}
(cd "$D" && shasum -a 256 -c -s "$T/distfiles/SHA256SUMS")

echo "== tools"
python3 -m venv "$W/venv"
"$W/venv/bin/pip" install --no-index --no-deps -q "$D"/*.whl
(cd "$W"/venv/lib/python*/site-packages && patch -s -p1 < "$T/meson-1.13.1-empty-rpath.patch")
mkdir "$W/src" "$W/bison-obj" "$W/pc"
for f in bison-3.8.2 libdrm-2.4.134 mesa-26.3.3; do tar xf "$D/$f.tar.xz" -C "$W/src"; done
(cd "$W/bison-obj" && ../src/bison-3.8.2/configure --prefix="$W/bison" --disable-nls --disable-dependency-tracking && make -j$J && make install) > "$W/bison.log" 2>&1
(cd "$W/src/libdrm-2.4.134" && patch -s -p1 < "$T/../libdrm-rpi5/libdrm-2.4.134-freebsd-platform.patch")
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
c_link_args = f + ['-Wl,--undefined-version']
cpp_link_args = f + ['-Wl,--undefined-version', '-stdlib=libc++']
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
	    ninja -C "$W/$n" -j$J && DESTDIR=$W/stage meson install -C "$W/$n"; } > "$W/$n.log" 2>&1 || { tail -20 "$W/$n.log"; exit 1; }
}
build libdrm libdrm-2.4.134 -Dauto_features=disabled -Dtests=false -Dudev=false
sed "s|^prefix=.*|prefix=$W/stage$P|" "$W/stage$P/libdata/pkgconfig/libdrm.pc" > "$W/pc/libdrm.pc"
sed "s|=/usr|=$O/usr|; s|=/lib|=$O/lib|" "$O/usr/libdata/pkgconfig/zlib.pc" > "$W/pc/zlib.pc"
build mesa mesa-26.3.3 -Dgallium-drivers=v3d,softpipe -Dvulkan-drivers= -Dplatforms= -Degl-native-platform=surfaceless \
    -Degl=enabled -Dgles2=enabled -Dgles1=disabled -Dopengl=true -Dgbm=enabled -Dglx=disabled -Dglvnd=disabled \
    -Dllvm=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dzstd=disabled -Dzlib=enabled -Dshader-cache=enabled \
    -Dlibunwind=disabled -Dvalgrind=disabled -Dlmsensors=disabled -Ddisplay-info=disabled -Dxlib-lease=disabled \
    -Dspirv-tools=disabled -Dbuild-tests=false -Dvideo-codecs= -Dallow-kcmp=disabled

echo "== package"
G=$W/pack/gles; L=$W/stage$P; mkdir -p "$G/lib"
"$R/tools-xbin/clang" -target aarch64-unknown-freebsd16.0 --sysroot="$O" -B"$R/tools-xbin" --ld-path="$R/tools-xbin/ld.lld" \
    -O2 -Wall -Wextra -I"$L/include" -o "$G/glestest" "$T/glestest.c" -L"$L/lib" -lEGL -lGLESv2 -lm -Wl,-rpath-link,"$L/lib"
for l in libEGL.so.1 libGLESv2.so.2 libdrm.so.2 libgallium-26.3.3.so; do
	cp -L "$L/lib/$l" "$G/lib/$l"; "$O/usr/bin/llvm-objcopy" --strip-unneeded "$G/lib/$l"; done
cp "$T/test.sh" "$G/"
for K in RPI5 RPI5-NODEBUG; do mkdir "$G/$K"; cp "$A/sys/$K/modules$SRC/sys/modules/v3d/v3d.ko" "$G/$K/"; done
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 --uname root --gname wheel -cJf "$W/rpi5-gles-test.txz" -C "$W/pack" gles

k=$W/packk/kms; mkdir -p "$k"; cp -R "$G/lib" "$G/glestest" "$G/RPI5" "$G/RPI5-NODEBUG" "$k/"; mkdir "$k/lib/gbm"
CC="$R/tools-xbin/clang -target aarch64-unknown-freebsd16.0 --sysroot=$O -B$R/tools-xbin --ld-path=$R/tools-xbin/ld.lld -O2 -Wall -Wextra"
for l in libgbm.so.1 gbm/dri_gbm.so; do
	cp -L "$L/lib/$l" "$k/lib/$l"; "$O/usr/bin/llvm-objcopy" --strip-unneeded "$k/lib/$l"; done
$CC -I"$L/include" -o "$k/gpubench" "$T/gpubench.c" -L"$L/lib" -lEGL -lGLESv2 -Wl,-rpath-link,"$L/lib"
$CC -I"$L/include" -I"$L/include/libdrm" -o "$k/kmsgles" "$T/kmsgles.c" -L"$L/lib" -lEGL -lGLESv2 -lgbm -ldrm -lm -Wl,-rpath-link,"$L/lib"
$CC -o "$k/fbprobe" "$T/fbprobe.c"
for t in kmstest drmtest drmjob; do $CC -Wno-unused-const-variable -Wno-unused-parameter -I"$SRC/sys" -o "$k/$t" "$SRC/tools/tools/v3dtest/$t.c"; done
$CC -o "$k/asuser" "$T/asuser.c" -lutil
cp "$T/kms-test.sh" "$k/test.sh"; cp "$T/desktop.sh" "$k/"
for K in RPI5 RPI5-NODEBUG; do cp "$A/sys/$K/modules$SRC/sys/modules/rpi_kms/rpi_kms.ko" "$k/$K/"; done
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 --uname root --gname wheel -cJf "$W/rpi5-kms-test.txz" -C "$W/packk" kms
ls -l "$W"/rpi5-*-test.txz
