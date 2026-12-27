#!/bin/sh
# Make an SD card image for the Raspberry Pi 5, or for the Raspberry Pi 4 and
# Compute Module 4.  Needs no root.  Writes only next to the source tree.
# Run setup.sh, build-world.sh and build-kernel.sh for RPI5 and RPI5-NODEBUG (or RPI4 and
# RPI4-NODEBUG) first.
#
# The image for the Raspberry Pi 5 also gets OpenGL ES and the tests of the GPU
# from rpi5-test-kernel/rpi5-kms-test.txz, if it exists (mesa-rpi5/build.sh).
#
# usage: build-image.sh [-B board] [-b bootdir] [-k key.pub] [-K conf]
#                       [-o image] [-s size]
#   -B  rpi5 (default) or rpi4, which is also for the CM4
#   -b  files for the FAT partition: u-boot.bin, *.dtb, overlays/ ...
#       (default: boot-<board>).  Without u-boot.bin the image boots in QEMU only.
#   -k  SSH public key.  Creates the user "freebsd" and enables sshd.  Without
#       it nothing can log in over the network.
#   -K  the default kernel, for example RPI5-NODEBUG (default: RPI5 or RPI4)
#   -o  the image (default: <board>.img)
#   -s  size of the root file system (default: 3g), it grows on the first boot
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
# Next to the source tree: obj/, tools-xbin/, logs, images and the files that
# are not in the repository, see README.md
ROOT=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
board=rpi5 bootdir= key= conf= out= size=3g
usage() { sed -n '/^# usage/,/^#   -s/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
while getopts B:b:k:K:o:s: opt; do
	case $opt in
	B) board=$OPTARG ;;
	b) bootdir=$OPTARG ;;
	k) key=$OPTARG ;;
	K) conf=$OPTARG ;;
	o) out=$OPTARG ;;
	s) size=$OPTARG ;;
	*) usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# = 0 ] || usage
die() { echo "build-image.sh: $*" >&2; exit 1; }
case $board in
rpi5) kern=RPI5 title="Raspberry Pi 5" dtbs='bcm2712*.dtb' doc=RPI5.md ;;
rpi4) kern=RPI4 title="Raspberry Pi 4 / CM4" dtbs='bcm2711*.dtb' doc=RPI4.md ;;
*) die "unknown board $board" ;;
esac
: "${bootdir:=$ROOT/boot-$board}" "${conf:=$kern}" "${out:=$ROOT/$board.img}"
case $conf in
$kern) other=$kern-NODEBUG ;;
$kern-NODEBUG) other=$kern ;;
*) die "unknown kernel $conf for $board" ;;
esac
if [ -n "$key" ]; then
	[ -r "$key" ] || die "cannot read $key"
	# A private key must never end up in the image.
	grep -q 'PRIVATE KEY' "$key" && die "$key is a private key, use the .pub"
	grep -qE '^(ssh-|ecdsa-|sk-)[^ ]+ [A-Za-z0-9+/=]+' "$key" ||
	    die "$key is not an SSH public key"
fi
case $out in /*) ;; *) out=$PWD/$out ;; esac

obj=$ROOT/obj$SRC/arm64.aarch64
tools=$obj/tmp/legacy/bin
[ -f "$ROOT/obj/world.opts" ] || die "run build-world.sh first"
for k in $kern $kern-NODEBUG; do
	[ -f "$obj/sys/$k/kernel" ] || die "run build-kernel.sh $k first"
done
makefs=
for t in "$tools/makefs" "$obj/tmp/legacy/usr/sbin/makefs"; do
	[ -x "$t" ] && makefs=$t
done
[ -n "$makefs" ] && [ -x "$tools/mkimg" ] ||
    die "makefs or mkimg missing, run build-world.sh"

work=$(mktemp -d "$ROOT/image.XXXXXX")
trap 'chmod -R u+w "$work" 2>/dev/null; rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
log=$ROOT/image.log
: > "$log"
dest=$work/root meta=$work/METALOG
mkdir "$dest"

mk() {
	(cd "$SRC" && MAKEOBJDIRPREFIX="$ROOT/obj" python3 \
	    tools/build/make.py --cross-bindir="$ROOT/tools-xbin" \
	    TARGET=arm64 TARGET_ARCH=aarch64 -j"${JOBS:-10}" -DNO_ROOT \
	    DESTDIR="$dest" METALOG="$meta" "$@") >> "$log" 2>&1 ||
	    die "make $1 failed, see $log"
}
echo "installing the userland"
# The same options as in build-world.sh
mk installworld $(cat "$ROOT/obj/world.opts")
mk distribution $(cat "$ROOT/obj/world.opts")
echo "installing the kernels"
skip="${SKIP_MODULES-iwlwifi rtw89}"
mk installkernel KERNCONF=$conf WITHOUT_KERNEL_SYMBOLS=yes \
    WITHOUT_MODULES="$skip"
mk installkernel KERNCONF=$other KODIR=/boot/kernel.$other \
    WITHOUT_KERNEL_SYMBOLS=yes WITHOUT_MODULES="$skip"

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

echo "configuring"
dir boot/kernel.$other 0755
cat > "$dest/boot/loader.conf" <<'EOF'
# @TITLE@.  The options are explained in @DOC@.
boot_multicons="YES"
boot_serial="YES"
loader_color="NO"
# Shown in the "Kernel" entry of the boot menu
kernels="kernel @OTHER@"

EOF
if [ $board = rpi5 ]; then
	cat >> "$dest/boot/loader.conf" <<'EOF'
# On, because they were tested on a board
hw.gpiokeys.poweroff=1			# the power button shuts down
hw.bcm2712_hdmi_audio.enable=1		# HDMI audio
# Faster on-board Wi-Fi: larger bus transfers, 50 MHz bus, polling every ms
hw.cywfm.f2_block=1
hw.cywfm.glom_rx=1
hw.cywfm.bus_hs=1
hw.cywfm.poll_ms=1

# Change one of these at a time, after a boot with the defaults worked.
#hw.bcm2712_gpio.aon=1			# activity LED, SD card power control
#hw.rpi_throttle.critical_poweroff=0	# no shutdown at 110 C
#hw.sdhci_bcm2712.uhs=1			# faster SD card, needs aon=1
#hw.bcm2712_pcie.1.dma32=1		# PCIe cards with 32-bit DMA only
#net.graph.maxdata=65536		# for Bluetooth
#net.graph.maxalloc=65536		# for Bluetooth
#hw.v3d.boost=0				# the GPU clock only follows the CPUs
EOF
else
	cat >> "$dest/boot/loader.conf" <<'EOF'
# Nothing here was tested on a board yet.  Change one of these at a time, after
# a boot with the defaults worked.
#hw.gpiokeys.poweroff=1		# a power button on a GPIO pin shuts down
# Faster on-board Wi-Fi: larger bus transfers, 50 MHz bus, polling every ms.
# Tested on a Raspberry Pi 5 only.
#hw.cywfm.f2_block=1
#hw.cywfm.glom_rx=1
#hw.cywfm.bus_hs=1
#hw.cywfm.poll_ms=1
EOF
fi
sed -e "s/@OTHER@/kernel.$other/" -e "s,@TITLE@,$title," -e "s/@DOC@/$doc/" \
    "$dest/boot/loader.conf" > "$work/t"
cat "$work/t" > "$dest/boot/loader.conf"
put boot/loader.conf 0644

cat > "$dest/etc/fstab" <<'EOF'
# Device		Mountpoint	FStype	Options			Dump	Pass
/dev/ufs/rootfs		/		ufs	rw			1	1
/dev/msdosfs/EFI	/boot/efi	msdosfs	rw,noatime,failok	0	0
tmpfs			/tmp		tmpfs	rw,mode=1777		0	0
EOF
put etc/fstab 0644

cat > "$dest/etc/rc.conf" <<EOF
hostname="$board"
ifconfig_DEFAULT="DHCP inet6 accept_rtadv"
growfs_enable="YES"
powerd_enable="YES"
ntpd_enable="YES"
ntpd_sync_on_start="YES"
sendmail_enable="NONE"
sshd_enable="$([ -n "$key" ] && echo YES || echo NO)"

# Resets the board when the kernel hangs.  Enable it when everything works,
# it also resets a board that waits in the debugger.
#watchdogd_enable="YES"

# On-board Wi-Fi: joined in the background after boot, as soon as there is a
# network in /etc/wpa_supplicant.conf.  Log: /var/log/$board-wifi.log
${board}_wifi_enable="YES"
EOF
if [ $board = rpi5 ]; then
	cat >> "$dest/etc/rc.conf" <<'EOF'

# On-board Bluetooth, see rpibt(8)
#rpibt_enable="YES"

# GPU and display device.  To try it once: service rpi5_gpu onestart
#rpi5_gpu_enable="YES"
EOF
fi
put etc/rc.conf 0644
cat > "$dest/etc/wpa_supplicant.conf" <<'EOF'
# The network of the on-board Wi-Fi.  Add it as root with
#	wpa_passphrase "NAME" >> /etc/wpa_supplicant.conf
# (it waits for the password), then: service @BOARD@_wifi start
ctrl_interface=/var/run/wpa_supplicant
EOF
sed "s/@BOARD@/$board/" "$dest/etc/wpa_supplicant.conf" > "$work/t"
cat "$work/t" > "$dest/etc/wpa_supplicant.conf"
put etc/wpa_supplicant.conf 0600
: > "$dest/firstboot"
put firstboot 0644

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
# wifi SOURCE PATH: the scripts have the name of the board in all names
wifi() {
	sed "s/rpi5\([-_]wifi\)/$board\1/g" "$HERE/$1" > "$dest/$2"
	put "$2" 0555
}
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
	echo "building rp1cam"
	(cd "$SRC" && MAKEOBJDIRPREFIX="$ROOT/obj" python3 tools/build/make.py \
	    --cross-bindir="$ROOT/tools-xbin" TARGET=arm64 TARGET_ARCH=aarch64 \
	    buildenv BUILDENV_SHELL='make -C tools/tools/rp1cam obj all' \
	    $(cat "$ROOT/obj/world.opts")) >> "$log" 2>&1 ||
	    die "building rp1cam failed, see $log"
	cp "$obj/tools/tools/rp1cam/rp1cam" "$dest/usr/local/bin/"
	put usr/local/bin/rp1cam 0555
fi

if [ -n "$key" ]; then
	# No password: the user logs in with the key only.  root has no
	# password on the console, and sshd refuses root and empty passwords.
	echo 'freebsd:*:1001:1001::0:0:FreeBSD User:/home/freebsd:/bin/sh' \
	    >> "$dest/etc/master.passwd"
	echo 'freebsd:*:1001:' >> "$dest/etc/group"
	sed 's/^\(wheel:.*:root\)$/\1,freebsd/' "$dest/etc/group" > "$work/t"
	cat "$work/t" > "$dest/etc/group"
	"$tools/pwd_mkdb" -i -p -d "$dest/etc" "$dest/etc/master.passwd"
	dir home 0755
	dir home/freebsd 0755 1001
	dir home/freebsd/.ssh 0700 1001
	# Without the comment, which is often user@host
	awk '/^(ssh-|ecdsa-|sk-)/ { print $1, $2 }' "$key" \
	    > "$dest/home/freebsd/.ssh/authorized_keys"
	put home/freebsd/.ssh/authorized_keys 0600 1001
	sed -i.bak -e '/^\.\/home\/freebsd/s/uname=1001 gname=1001/uid=1001 gid=1001/' "$meta"
fi

echo "making the file systems"
# Sorted, because a directory must come before its contents.
LC_ALL=C sort -u "$meta" | sed -E 's/ (size|time)=[^ ]*//g' > "$dest/METALOG"
(cd "$dest" && "$makefs" -t ffs -D -N "$dest/etc" -B little -s "$size" -f 100000 \
    -o version=2,softupdates=1,label=rootfs,bsize=32768,fsize=4096 \
    "$work/ufs.img" METALOG) >> "$log" 2>&1 || die "makefs failed, see $log"

fat=$work/fat
mkdir -p "$fat/EFI/BOOT"
cp "$dest/boot/loader_lua.efi" "$fat/EFI/BOOT/bootaa64.efi"
if [ $board = rpi5 ]; then
cat > "$fat/config.txt" <<'EOF'
# Raspberry Pi 5: the firmware loads U-Boot, U-Boot loads EFI/BOOT/bootaa64.efi
[all]
arm_64bit=1
kernel=u-boot.bin
# Debug messages on the 3-pin UART connector between the HDMI ports
enable_uart=1
# Also the messages of the firmware, remove it when everything works
uart_2ndstage=1
# U-Boot must find the device tree where the firmware leaves it
device_tree_address=
# The FreeBSD console needs 32 bits per pixel
framebuffer_depth=32
disable_overscan=1

# Uncomment what you use:
#dtparam=pciex1
#dtparam=i2c_arm=on
#dtparam=spi=on
#dtparam=cooling_fan
# Camera Module 2 on the connector CAM/DISP 1 or CAM/DISP 0
#dtoverlay=imx219
#dtoverlay=imx219,cam0
EOF
else
cat > "$fat/config.txt" <<'EOF'
# Raspberry Pi 4 and Compute Module 4: the firmware loads U-Boot, U-Boot loads
# EFI/BOOT/bootaa64.efi
[all]
arm_64bit=1
kernel=u-boot.bin
armstub=armstub8-gic.bin
# U-Boot must find the device tree here
device_tree_address=0x4000
# The SD card and the pins of the Wi-Fi chip, as FreeBSD expects them
dtoverlay=mmc
# The full UART on GPIO 14 and 15 for the console, so there is no Bluetooth
dtoverlay=disable-bt
enable_uart=1
# Also the messages of the firmware, remove it when everything works
uart_2ndstage=1
dtparam=i2c_arm=on
# HDMI works also when the screen is connected later
hdmi_force_hotplug=1
framebuffer_depth=32
disable_overscan=1
# If the screen stays black, use this instead (640x480):
#hdmi_safe=1

# Uncomment what you use:
#dtparam=spi=on

[cm4]
# The USB 2.0 ports are off without this
dtoverlay=dwc2,dr_mode=host
# The other USB controller, if the ports do not work: use this line instead
#otg_mode=1

[all]
EOF
fi
boots=yes
if [ -d "$bootdir" ]; then cp -R "$bootdir/" "$fat/"; fi
# Without this, noise on the debug UART of the Raspberry Pi 5 stops U-Boot at its
# prompt.  The Raspberry Pi 4 keeps the original: it can boot from USB, and the
# keyboard works in the boot menu.
if [ $board = rpi5 ] && [ -s "$fat/u-boot.bin" ]; then
	python3 -I "$HERE/rpi5-u-boot-fix/patch-u-boot.py" "$fat/u-boot.bin" \
	    "$work/u-boot.bin" || die "cannot patch u-boot.bin"
	cp "$work/u-boot.bin" "$fat/u-boot.bin"
fi
if [ ! -s "$fat/u-boot.bin" ] || ! ls "$fat"/$dtbs > /dev/null 2>&1; then
	boots=no
fi
# These boards load the firmware from the card, not from an EEPROM only
if [ $board = rpi4 ]; then
	for f in start4.elf fixup4.dat armstub8-gic.bin overlays/mmc.dtbo \
	    overlays/disable-bt.dtbo overlays/dwc2.dtbo; do
		[ -s "$fat/$f" ] || { boots=no; echo "$f is missing" >&2; }
	done
fi
(cd "$fat" && find . -name .DS_Store -delete)
"$makefs" -t msdos -s 128m \
    -o fat_type=32,sectors_per_cluster=1,volume_label=EFI \
    "$work/fat.img" "$fat" >> "$log" 2>&1 || die "makefs (FAT) failed, see $log"

"$tools/mkimg" -s bsd -P 4096 -p freebsd-ufs:="$work/ufs.img":64k \
    -o "$work/bsd.img" >> "$log" 2>&1 || die "mkimg failed, see $log"
"$tools/mkimg" -s mbr -a 1 -P 4096 -p fat32lba:="$work/fat.img":1m \
    -p freebsd:="$work/bsd.img%1m" -o "$out" >> "$log" 2>&1 ||
    die "mkimg failed, see $log"
ls -l "$out"
if [ $boots = no ]; then
	echo "WARNING: $bootdir is not complete, for example no u-boot.bin or $dtbs." >&2
	echo "This image boots in QEMU, but not on a $title." >&2
fi
