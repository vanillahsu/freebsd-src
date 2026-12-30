#!/bin/sh
# Make an SD card image for the Raspberry Pi 5, or for the Raspberry Pi 4 and
# Compute Module 4.  Needs no root.  Writes only next to the source tree.
# Run setup.sh, build-world.sh and build-kernel.sh for RPI5 and RPI5-NODEBUG (or RPI4 and
# RPI4-NODEBUG) first.
#
# The image for the Raspberry Pi 5 also gets OpenGL ES and the tests of the GPU
# from rpi5-test-kernel/rpi5-kms-test.txz, if it exists (mesa-rpi5/build.sh).
#
# usage: build-image.sh [-A] [-B board] [-b bootdir] [-k key.pub] [-K conf]
#                       [-o image] [-P packages] [-s size] [-S keys.pub]
#   -B  rpi5 (default) or rpi4, which is also for the CM4
#   -b  files for the FAT partition: u-boot.bin, *.dtb, overlays/ ...
#       (default: boot-<board>).  Without u-boot.bin the image boots in QEMU only.
#   -k  SSH public key.  Creates the user "freebsd" and enables sshd.  Without
#       it nothing can log in over the network.
#   -K  the default kernel, for example RPI5-NODEBUG (default: RPI5 or RPI4)
#   -A  two read-only systems and a data partition, so that the board can be
#       updated without a new SD card, see docs/RPI5.md.  Raspberry Pi 5 only.
#   -P  only with -A: also the official packages of rpi5-ab/packages.list, from
#       this directory (rpi5-ab/packages.py fetch DIR).  Needs QEMU.
#   -o  the image (default: <board>.img, with -A <board>-ab.img)
#   -s  size of the root file system (default: 3g), it grows on the first boot
#   -S  only with -A: the system takes only updates that one of these public keys
#       has signed, see sign-update.sh.  Without it, it takes any.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
# Next to the source tree: obj/, tools-xbin/, logs, images and the files that
# are not in the repository, see README.md
ROOT=$(cd "${RPI_WORK:-$SRC/..}" && pwd)
board=rpi5 bootdir= key= conf= out= size=3g ab=no pkgs= sign=
usage() { sed -n '/^# usage/,/^#       has signed/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
while getopts AB:b:k:K:o:P:s:S: opt; do
	case $opt in
	A) ab=yes ;;
	B) board=$OPTARG ;;
	b) bootdir=$OPTARG ;;
	k) key=$OPTARG ;;
	K) conf=$OPTARG ;;
	o) out=$OPTARG ;;
	P) pkgs=$OPTARG ;;
	s) size=$OPTARG ;;
	S) sign=$OPTARG; [ -n "$sign" ] || usage ;;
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
[ $ab = no ] || [ $board = rpi5 ] || die "-A is for the Raspberry Pi 5 only"
[ -z "$pkgs" ] || [ $ab = yes ] || die "-P is for images with -A only"
[ -z "$pkgs" ] || [ -f "$ROOT/rpi5-test-kernel/rpi5-kms-test.txz" ] ||
    die "-P needs $ROOT/rpi5-test-kernel/rpi5-kms-test.txz, see mesa-rpi5/build.sh"
if [ -n "$sign" ]; then
	[ $ab = yes ] || die "-S is for images with -A only"
	[ -r "$sign" ] || die "cannot read $sign"
	grep -q 'PRIVATE KEY' "$sign" && die "$sign is a private key, use the .pub"
	grep -vE '^[[:space:]]*(#|$)' "$sign" > /dev/null || die "no key in $sign"
	! grep -vE '^[[:space:]]*(#|$)' "$sign" |
	    grep -qvE '^(ssh-ed25519|sk-ssh-ed25519@openssh\.com) [A-Za-z0-9+/=]+( |$)' ||
	    die "$sign must have public keys of the type ed25519 only"
fi
: "${bootdir:=$ROOT/boot-$board}" "${conf:=$kern}"
if [ -z "$out" ]; then
	out=$ROOT/$board.img
	[ $ab = no ] || out=$ROOT/$board-ab.img
fi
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

. "$HERE/board-files.sh"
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
# V3D features tested on a board (desktop-11, desktop-12)
hw.v3d.csd=1
hw.v3d.multisync=1
hw.v3d.tfu=1
hw.v3d.cpu_queue=1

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

board_files

if [ -n "$pkgs" ]; then
	. "$HERE/rpi5-ab/packages.sh"
	packages "$pkgs"
	desktop_files
	cat >> "$dest/etc/rc.conf" <<'EOF'

# Login screen and desktop on the monitor, see RPI5.md: rpi5-desktop enable USER
#rpi5_desktop_enable="YES"
EOF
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

if [ $ab = yes ]; then
	. "$HERE/rpi5-ab/image.sh"
	ab_root
fi

echo "making the file systems"
# Sorted, because a directory must come before its contents.
LC_ALL=C sort -u "$meta" | sed -E 's/ (size|time)=[^ ]*//g' > "$dest/METALOG"
# These keep their times: compiled files of Python and the font cache need them.
[ -z "$pkgs" ] || cat "$work/pk/out/METALOG" >> "$dest/METALOG"
ufs="-s $size -f 100000 -o softupdates=1,label=rootfs"
# Nothing is written to a read-only system, so it needs no free space.
[ $ab = no ] || ufs="-b 1%"
(cd "$dest" && "$makefs" -t ffs -D -N "$dest/etc" -B little $ufs \
    -o version=2,bsize=32768,fsize=4096 \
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
# IMX519 module (16 megapixels) on the same connectors
#dtoverlay=imx519
#dtoverlay=imx519,cam0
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
if [ $board = rpi5 ] && [ $ab = no ] && [ -s "$fat/u-boot.bin" ]; then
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
if [ $ab = yes ]; then
	ab_image
	exit
fi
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
