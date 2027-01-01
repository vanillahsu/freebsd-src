#!/bin/sh
# Cross-compiles the Chinese input method gcin with its bridge for Wayland.
# Needs the results of build-world.sh, cmake, ninja and pkgconf, and the packages
# of rpi5-ab/packages.py fetch, only to link with.  Installs nothing.
# usage: sh build-gcin.sh gcin-source package-directory work-directory [more-packages]
#
# The tables are made by programs for FreeBSD, so there are two steps:
#   1. this script, which makes work-directory/tables.tar
#   2. on FreeBSD (arm64) with the packages of the image, as any user:
#      tar xf tables.tar && sh gcin/tables.sh		makes gcin.txz
# gcin.txz has the files to install, as usr/local/...
#
# The modules for GTK 3 and Qt 6 are always made, those for GTK 4 and Qt 5 if the
# directory more-packages has gtk4, qt5-core and qt5-gui with what they need.
#
# The modules for Qt also need the output of moc, a program for FreeBSD.  Step 1
# makes work-directory/moc.tar for it and leaves a module out as long as its files
# are not in work-directory/moc-out.tar: on FreeBSD with qt6-base, qt5-buildtools
#      tar xf moc.tar && sh moc/moc.sh			makes moc-out.tar
# and then step 1 again.
set -e
T=$(cd "$(dirname "$0")" && pwd); SRC=$(cd "$T/../../.." && pwd)
R=$(cd "${RPI_WORK:-$SRC/..}" && pwd); O=$R/obj$SRC/arm64.aarch64/tmp
[ $# = 3 ] || [ $# = 4 ] ||
    { echo "usage: sh build-gcin.sh gcin-source package-directory work-directory [more-packages]" >&2; exit 2; }
M=; [ $# = 3 ] || M=$(cd "$4" && pwd)
G=$(cd "$1" && pwd); P=$(cd "$2" && pwd); mkdir -p "$3"; W=$(cd "$3" && pwd)
[ ! -d "$P/All" ] || P=$P/All
[ -f "$G/wayland/gcin-wayland.c" ] || { echo "$G is not gcin with gcin-wayland" >&2; exit 1; }
rm -rf "$W/pkgs" "$W/build" "$W/stage" "$W/gcin" "$W/bin" \
    "$W/moc" "$W/qt"
# pkgconf puts the directory of the packages before those of the base system, too.
mkdir -p "$W/pkgs/usr/include" "$W/pkgs/usr/lib" "$W/bin" "$W/gcin"

# Headers and libraries of the packages
gtk4=OFF
for f in "$P"/*.pkg ${M:+"$M"/*.pkg}; do
	case ${f##*/} in
	gtk4-*) gtk4=ON ;;
	llvm*|mesa*|qt[56]*|python3*|noto*|sddm*|spirv*) continue ;;
	esac
	tar -xf "$f" -C "$W/pkgs" --include '/usr/local/include/*' \
	    --include '/usr/local/lib/*' --include '/usr/local/libdata/pkgconfig/*' \
	    --include '/usr/local/share/pkgconfig/*' 2>> "$W/extract.log" || :
done

# GTK 3 loads modules from the directory of its version only.
GTK3=gtk-3.0/$(sed -n 's/^gtk_binary_version=//p' "$W/pkgs/usr/local/libdata/pkgconfig/gtk+-3.0.pc")

cat > "$W/bin/wayland-scanner" <<E2
#!/bin/sh
exec python3 -I "$T/../mesa-rpi5/wayland-scanner.py" "\$@"
E2
chmod 755 "$W/bin/wayland-scanner"
cat > "$W/toolchain.cmake" <<E2
set(CMAKE_SYSTEM_NAME FreeBSD)
set(CMAKE_SYSTEM_VERSION 16.0)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER $R/tools-xbin/clang)
set(CMAKE_C_COMPILER_TARGET aarch64-unknown-freebsd16.0)
set(CMAKE_SYSROOT $O)
set(CMAKE_C_FLAGS_INIT "-B$R/tools-xbin -mcpu=cortex-a76 -ffile-prefix-map=$G=gcin -ffile-prefix-map=$W=build")
foreach(t EXE SHARED MODULE)
  set(CMAKE_\${t}_LINKER_FLAGS_INIT "--ld-path=$R/tools-xbin/ld.lld -Wl,--allow-shlib-undefined")
endforeach()
set(CMAKE_AR $O/usr/bin/llvm-ar)
set(CMAKE_RANLIB $O/usr/bin/llvm-ranlib)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH $O $W/pkgs)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_SKIP_BUILD_RPATH ON)
E2
export PATH="$W/bin:$PATH" PKG_CONFIG_SYSROOT_DIR="$W/pkgs"
export PKG_CONFIG_LIBDIR="$W/pkgs/usr/local/libdata/pkgconfig:$W/pkgs/usr/local/share/pkgconfig:$O/usr/libdata/pkgconfig"
cmake -G Ninja -S "$G" -B "$W/build" --toolchain "$W/toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local \
    -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_INSTALL_MANDIR=/usr/local/share/man \
    -DGCIN_USE_WAYLAND=ON -DGCIN_DOC_VERSION_DIR=OFF -DGCIN_USE_INDICATOR=OFF \
    -DGCIN_USE_ANTHY=OFF -DGCIN_USE_CHEWING=OFF -DGCIN_USE_GTK2_IM=OFF \
    -DGCIN_USE_GTK3_IM=ON -DGCIN_GTK3_IM_DIR=/usr/local/lib/$GTK3/immodules \
    -DGCIN_USE_GTK4_IM=$gtk4 -DGCIN_USE_QT5=OFF \
    -DGCIN_USE_QT6=OFF

# Everything except the tables
set -- $(ninja -C "$W/build" -t targets all | sed -n 's/: \(C_[A-Z_]*LINKER__.*\)$//p' |
    grep -v '\.a$')
ninja -k 0 -C "$W/build" "$@"

# cmake leaves it out without a word when a package is missing.
[ $gtk4 = OFF ] || [ -f "$W/build/gtk4-im/libim-gcin.so" ] ||
    { pkgconf --print-errors --exists gtk4 || :; echo "no module for GTK 4" >&2; exit 1; }

# The modules for Qt.  Its cmake files ask for a Qt of the computer that compiles.
qt_flags() {	# VERSION DIRECTORY
	v=$(cd "$W/qt/usr/local/include/qt$1/QtGui" && echo [0-9]*)
	echo "-DQT$1 -I. -I$2 -I$2/QtCore -I$2/QtCore/$v -I$2/QtCore/$v/QtCore" \
	    "-I$2/QtGui -I$2/QtGui/$v -I$2/QtGui/$v/QtGui"
}
mkdir "$W/moc" "$W/qt"
echo 'set -e; cd "$(dirname "$0")"' > "$W/moc/moc.sh"
qts=
for q in 6 5; do
	for f in "$P"/qt$q-*.pkg ${M:+"$M"/qt$q-*.pkg}; do
		case ${f##*/} in qt6-base-*|qt5-core-*|qt5-gui-*) ;; *) continue ;; esac
		tar -xf "$f" -C "$W/qt" --include "/usr/local/include/qt$q/*" \
		    --include "/usr/local/lib/qt$q/libQt*" 2>> "$W/extract.log"
	done
	[ -d "$W/qt/usr/local/include/qt$q/QtGui" ] || continue
	qts="$qts $q"
	# pkg makes this file of Qt 5 when it installs the packages.
	h=$W/qt/usr/local/include/qt5/QtCore
	[ $q = 6 ] || (cd "$h" && for f in modules/qconfig-*.h; do
		echo "#include <QtCore/$f>"
	done > qconfig-modules.h)
	mkdir "$W/moc/qt$q"
	cp "$G"/qt$q-im/*.h "$G/qt$q-im/gcin.json" "$W/moc/qt$q/"
	moc=/usr/local/lib/qt5/bin/moc; [ $q = 5 ] || moc=/usr/local/libexec/qt6/moc
	for f in gcin-qt$q qgcinplatforminputcontext; do
		echo "(cd qt$q && $moc $(qt_flags $q /usr/local/include/qt$q) $f.h -o moc_$f.cpp)"
	done >> "$W/moc/moc.sh"
done
echo 'tar -cf ../moc-out.tar qt*/moc_*.cpp' >> "$W/moc/moc.sh"
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs -cf "$W/moc.tar" -C "$W" moc
[ ! -f "$W/moc-out.tar" ] || tar xf "$W/moc-out.tar" -C "$W/moc"
qtmodule=libgcinplatforminputcontextplugin.so
for q in $qts; do
	[ -f "$W/moc/qt$q/moc_gcin-qt$q.cpp" ] ||
	    { echo "without the module for Qt $q, it is not in $W/moc-out.tar"; continue; }
	(cd "$W/moc/qt$q" && "$R/tools-xbin/clang" --driver-mode=g++ -target aarch64-unknown-freebsd16.0 \
	    --sysroot="$O" -B"$R/tools-xbin" --ld-path="$R/tools-xbin/ld.lld" \
	    -mcpu=cortex-a76 -O2 -std=c++17 -fPIC -shared -DNDEBUG -DDEBUG=0 \
	    -DQT_SHARED -DQT_IMMODULE -D_REENTRANT -DQT_NO_DEBUG \
	    -ffile-prefix-map="$G=gcin" -ffile-prefix-map="$W=build" \
	    $(qt_flags $q "$W/qt/usr/local/include/qt$q") -I"$G/im-client" -I"$G" \
	    -I"$W/pkgs/usr/local/include" moc_*.cpp "$G"/qt$q-im/*.cpp \
	    -Wl,-z,relro,-z,now,--allow-shlib-undefined,-rpath,/usr/local/lib/gcin \
	    -L"$W/qt/usr/local/lib/qt$q" -lQt${q}Gui -lQt${q}Core \
	    "$(find "$W/build" -name 'libgcin-im-client.so')" -o $qtmodule)
done

# What makes the tables, as commands for FreeBSD
mkdir "$W/gcin/build" "$W/gcin/source"
(cd "$W/build" && tar cf - --exclude CMakeFiles --exclude .ninja_log "$@") |
    tar xf - -C "$W/gcin/build"
cp -R "$G/data" "$W/gcin/source/"
{
	echo '#!/bin/sh'
	echo 'set -e; cd "$(dirname "$0")"; umask 022; D=$PWD'
	echo 'export LD_LIBRARY_PATH="$D/stage/usr/local/lib/gcin:/usr/local/lib"'
	echo 'mkdir -p "$D/build/data"'
	ninja -C "$W/build" -t commands data_tables | grep "$W/build/data" |
	    sed -e "s|[^ ]*/cmake -E copy|cp|g" -e "s|[^ ]*/cmake -E env|env|g" \
		-e "s|$W/build|\$D/build|g" -e "s|$G|\$D/source|g"
} > "$W/gcin/tables.sh"
# The list of the files is that of gcin, with empty tables.
mkdir -p "$W/build/data"
grep -o "\"$W/build/data/[^\"]*\"" "$W/build/data/cmake_install.cmake" | tr -d '"' |
    while read -r f; do : > "$f"; done
DESTDIR=$W/stage cmake --install "$W/build" > "$W/install.log"
find "$W/stage/usr/local/bin" "$W/stage/usr/local/lib" -type f -size 0 | grep . && exit 1
mkdir -p "$W/stage/usr/local/share/doc/gcin"
cp "$G/LICENSE" "$W/stage/usr/local/share/doc/gcin/"
for q in $qts; do
	[ -f "$W/moc/qt$q/$qtmodule" ] || continue
	d=$W/stage/usr/local/lib/qt$q/plugins/platforminputcontexts
	mkdir -p "$d"
	cp "$W/moc/qt$q/$qtmodule" "$d/"
done
mv "$W/stage" "$W/gcin/stage"
echo "GTK3=$GTK3" >> "$W/gcin/tables.sh"
cat >> "$W/gcin/tables.sh" <<'E2'
S=$D/stage/usr/local/share/gcin/table
for f in "$S"/*; do
	[ -s "$f" ] || cat "$D/build/data/${f##*/}" > "$f"
	[ -s "$f" ] || { echo "empty: $f" >&2; exit 1; }
done
# GTK 3 only knows the modules in a list.  The list of its package stays as it is,
# rpi5-desktop-session selects this one.  The last words are the languages that a
# module is the default for: gcin for all of them, in programs for X11.
/usr/local/bin/gtk-query-immodules-3.0 /usr/local/lib/$GTK3/immodules/*.so \
    "$D/stage/usr/local/lib/$GTK3/immodules/im-gcin.so" > "$D/list"
sed -e '/^#/d' -e "s|$D/stage||" -e '/^"xim"/s/"[^"]*" *$/""/' \
    -e '/^"gcin"/s/"[^"]*" *$/"zh:ja:*"/' "$D/list" > "$D/stage/usr/local/lib/gcin/immodules.cache"
grep -q '^"gcin"' "$D/stage/usr/local/lib/gcin/immodules.cache"
tar --uid 0 --gid 0 -cJf "$D/../gcin.txz" -C "$D/stage" usr
echo "made gcin.txz"
E2
COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs -cf "$W/tables.tar" -C "$W" gcin
ls -l "$W/tables.tar"
