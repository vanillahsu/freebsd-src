# Functions for build-image.sh, which reads this file.  It sets HERE SRC ROOT
# board doc obj work log dest meta, and die().

mk() {
	(cd "$SRC" && MAKEOBJDIRPREFIX="$ROOT/obj" python3 \
	    tools/build/make.py --cross-bindir="$ROOT/tools-xbin" \
	    TARGET=arm64 TARGET_ARCH=aarch64 -j"${JOBS:-10}" -DNO_ROOT \
	    DESTDIR="$dest" METALOG="$meta" "$@") >> "$log" 2>&1 ||
	    die "make $1 failed, see $log"
}
# dir PATH MODE / put PATH MODE [OWNER]: record a directory or file
dir() {
	mkdir -p "$dest/$1"
	echo "./$1 type=dir uname=${3:-root} gname=${3:-wheel} mode=$2" >> "$meta"
}
put() {
	grep -v "^\./$1 " "$meta" > "$meta.new" || :
	mv "$meta.new" "$meta"
	echo "./$1 type=file uname=${3:-root} gname=${3:-wheel} mode=$2" >> "$meta"
}

# wifi SOURCE PATH: the scripts have the name of the board in all names
wifi() {
	sed "s/rpi5\([-_]wifi\)/$board\1/g" "$HERE/$1" > "$dest/$2"
	put "$2" 0555
}

# tool DIRECTORY PROGRAM PATH: build and install a program of the source tree
tool() {
	echo "building $2"
	(cd "$SRC" && MAKEOBJDIRPREFIX="$ROOT/obj" python3 tools/build/make.py \
	    --cross-bindir="$ROOT/tools-xbin" TARGET=arm64 TARGET_ARCH=aarch64 \
	    buildenv BUILDENV_SHELL="make -C $1 obj all" \
	    $(cat "$ROOT/obj/world.opts")) >> "$log" 2>&1 ||
	    die "building $2 failed, see $log"
	cp "$obj/$1/$2" "$dest/$3"
	put "$3" 0555
}

# The login screen, for an image with its packages
desktop_files() {
	d=$HERE/rpi5-desktop s=usr/local/share/rpi5-desktop
	for f in etc/rc.d/rpi5_desktop sbin/rpi5-desktop \
	    libexec/rpi5-desktop-greeter libexec/rpi5-desktop-session \
	    libexec/rpi5-desktop-startup libexec/rpi5-input-method \
	    libexec/rpi5-camera; do
		cp "$d/${f##*/}" "$dest/usr/local/$f"
		put usr/local/$f 0555
	done
	for f in $s $s/greeter $s/sessions $s/xdg $s/xdg/labwc; do
		dir $f 0755
	done
	cp "$d/menu.xml" "$dest/$s/xdg/labwc/"
	cp "$d/rpi5-labwc.desktop" "$dest/$s/sessions/"
	cp "$d/greeter/rc.xml" "$d/greeter/menu.xml" "$dest/$s/greeter/"
	for f in sessions/rpi5-labwc.desktop greeter/rc.xml greeter/menu.xml \
	    xdg/labwc/menu.xml; do
		put $s/$f 0444
	done
	gcin=$ROOT/rpi5-test-kernel/gcin.txz
	if [ -f "$gcin" ]; then
		echo "installing gcin"
		tar tf "$gcin" > "$work/gcin.list" && tar xf "$gcin" -C "$dest" ||
		    die "cannot unpack $gcin"
		sed 's|/$||' "$work/gcin.list" | while read -r f; do
			if [ -L "$dest/$f" ]; then
				echo "./$f type=link uname=root gname=wheel mode=0755 link=$(readlink "$dest/$f")" >> "$meta"
			elif [ -d "$dest/$f" ]; then
				dir "$f" 0755
			elif [ -x "$dest/$f" ]; then
				put "$f" 0555
			else
				put "$f" 0444
			fi
		done
	else
		echo "without Chinese input, there is no $gcin"
		sed -i.orig '/label="Chinese Input"/,/<\/item>/d' "$dest/$s/xdg/labwc/menu.xml"
		rm "$dest/$s/xdg/labwc/menu.xml.orig"
	fi
	echo "building rp1view"
	sh "$d/build-rp1view.sh" "$pkgs" "$work/view" >> "$log" 2>&1 ||
	    die "building rp1view failed, see $log"
	cp "$work/view/rp1view" "$dest/usr/local/bin/"
	put usr/local/bin/rp1view 0555
}

# Everything that the image has in addition to FreeBSD, except settings
board_files() {
	# Radio firmware and its licences
	dir boot/firmware 0755
	for f in "$ROOT"/firmware-rpi5-wifi/*; do
		cp "$f" "$dest/boot/firmware/"
		put "boot/firmware/${f##*/}" 0444
	done
	if [ $board = rpi5 ]; then
		dir boot/firmware/rpibt 0755
		for f in BCM4345C0.hcd LICENCE.cypress; do
			cp "$ROOT/firmware-rpi5-bluetooth/$f" "$dest/boot/firmware/rpibt/"
			put boot/firmware/rpibt/$f 0444
		done
	fi
	# The on-board Wi-Fi at boot, as rpi5-wifi-boot/install.sh installs it
	for d in usr/local usr/local/bin usr/local/etc usr/local/etc/rc.d \
	    usr/local/libexec usr/local/sbin; do
		dir $d 0755
	done
	wifi rpi5-wifi-boot/rpi5_wifi usr/local/etc/rc.d/${board}_wifi
	wifi rpi5-wifi-boot/rpi5-wifi-boot usr/local/libexec/$board-wifi-boot
	wifi rpi5-wifi-up.sh usr/local/sbin/$board-wifi-up
	cp "$HERE/docs/$doc" "$dest/root/"
	put root/$doc 0644

	if [ $board = rpi5 ]; then
		cp "$HERE/rpi5-check.sh" "$HERE/rpi5-nvme-root.sh" \
		    "$HERE/rpi5-wifi-join-test.sh" "$HERE/rpi5-wifi-speed.sh" "$dest/root/"
		put root/rpi5-wifi-join-test.sh 0755
		put root/rpi5-wifi-speed.sh 0755
		put root/rpi5-check.sh 0755
		# Not in /root, which updates of an A/B system leave as it is
		cp "$HERE/rpi5-sd-uhs-test.sh" "$dest/usr/local/sbin/rpi5-sd-uhs-test"
		put usr/local/sbin/rpi5-sd-uhs-test 0555
		put root/rpi5-nvme-root.sh 0755
		cp "$HERE/rpi5-gpu-boot/rpi5_gpu" "$dest/usr/local/etc/rc.d/"
		put usr/local/etc/rc.d/rpi5_gpu 0555
		gpu=$ROOT/rpi5-test-kernel/rpi5-kms-test.txz
		if [ -f "$gpu" ]; then
			echo "installing OpenGL ES"
			cp "$HERE/rpi5-gpu-boot/rpi5-gpu-run" "$dest/usr/local/bin/"
			put usr/local/bin/rpi5-gpu-run 0555
			mkdir "$work/gpu"
			# Without its modules: the image uses those of its own kernels.
			tar xf "$gpu" -C "$work/gpu" --exclude 'kms/RPI5*' ||
			    die "cannot unpack $gpu"
			cp "$HERE/mesa-rpi5/kms-test.sh" "$work/gpu/kms/test.sh"
			cp "$HERE/mesa-rpi5/desktop.sh" "$work/gpu/kms/"
			mkdir -p "$work/gpu/kms/bin"
			cp "$HERE/mesa-rpi5/gpu-run" "$HERE/mesa-rpi5/cpu-run" "$work/gpu/kms/bin/"
			for f in mesa-26.3.3/docs/license.rst libdrm-2.4.134/xf86drm.h; do
				tar xf "$ROOT/mesa-rpi5/distfiles/${f%%/*}.tar.xz" \
				    -C "$work/gpu" "$f" || die "no $f"
			done
			cp "$work/gpu/mesa-26.3.3/docs/license.rst" \
			    "$work/gpu/kms/LICENCE.mesa"
			sed -n '/^ \* Copyright/,/\*\//p' \
			    "$work/gpu/libdrm-2.4.134/xf86drm.h" \
			    > "$work/gpu/kms/LICENCE.libdrm"
			cp -R "$work/gpu/kms" "$dest/usr/local/rpi5-gpu"
			(cd "$dest" && find usr/local/rpi5-gpu -type d) | sort |
			    while read -r f; do dir "$f" 0755; done
			(cd "$dest" && find usr/local/rpi5-gpu -type f) | sort |
			    while read -r f; do
				case $f in
				*/LICENCE.*) put "$f" 0444 ;;
				*) put "$f" 0555 ;;
				esac
			done
		else
			echo "without OpenGL ES, there is no $gpu"
		fi
		vk=$ROOT/rpi5-test-kernel/rpi5-vulkan-test.txz
		if [ -f "$vk" ]; then
			echo "installing Vulkan (v3dv)"
			mkdir "$work/vk"
			tar xf "$vk" -C "$work/vk" ||
			    die "cannot unpack $vk"
			cp -R "$work/vk/vulkan" "$dest/usr/local/rpi5-vulkan"
			dir usr/local/share 0755
			dir usr/local/share/vulkan 0755
			dir usr/local/share/vulkan/icd.d 0755
			sed 's|"library_path"[[:space:]]*:[[:space:]]*"[^"]*"|"library_path": "/usr/local/rpi5-vulkan/lib/libvulkan_broadcom.so"|' \
			    "$work/vk/vulkan/share/vulkan/icd.d/broadcom_icd.aarch64.json" \
			    > "$dest/usr/local/share/vulkan/icd.d/broadcom_icd.aarch64.json"
			put usr/local/share/vulkan/icd.d/broadcom_icd.aarch64.json 0444
			(cd "$dest" && find usr/local/rpi5-vulkan -type d) | sort |
			    while read -r f; do dir "$f" 0755; done
			(cd "$dest" && find usr/local/rpi5-vulkan -type f) | sort |
			    while read -r f; do
				case $f in
				*.json|*/LICENCE.*) put "$f" 0444 ;;
				*) put "$f" 0555 ;;
				esac
			done
		else
			echo "without Vulkan (v3dv): $vk is missing; image will not include v3dv (build with WITH_VULKAN=1 mesa-rpi5/build.sh and copy it there)"
		fi
		tool tools/tools/rp1cam rp1cam usr/local/bin/rp1cam
	fi
}
