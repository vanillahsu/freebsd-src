#!/bin/sh
# Put the root file system on an NVMe (or USB) disk.  The Raspberry Pi 5 still
# starts from the SD card, which keeps /boot with the loader and the kernel.
#
# usage: sh rpi5-nvme-root.sh disk    erase the disk and copy the system to it
#        sh rpi5-nvme-root.sh -u      go back to the root on the SD card
#
# Example: sh rpi5-nvme-root.sh nda0
#
# If the disk is missing at boot, the system on the SD card starts instead.

PATH=/sbin:/bin:/usr/sbin:/usr/bin
export PATH
LC_ALL=C
export LC_ALL
set -u -o pipefail

conf=/boot/loader.conf
mark='# added by rpi5-nvme-root.sh'
usage() { sed -n '/^# usage/,/^# Example/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
die() { echo "rpi5-nvme-root.sh: $*" >&2; exit 1; }

[ $# = 1 ] || usage
[ "$(uname -s)" = FreeBSD ] || die "this must run on FreeBSD"
[ "$(id -u)" = 0 ] || die "run this as root"

unset_root() {
	grep -vF "$mark" $conf > $conf.new && cat $conf.new > $conf &&
	    rm $conf.new
}

if [ "$1" = -u ]; then
	grep -qF "$mark" $conf || die "$conf has no line of this script"
	unset_root || die "cannot change $conf"
	echo "The next boot uses the root file system on the SD card."
	echo "Nothing on the other disk was changed."
	exit 0
fi
disk=${1#/dev/}
case $disk in
-*|*[!a-z0-9]*|'') usage ;;
esac

# component LABEL: the partition behind a label of a file system
component() { glabel status -s | awk -v l="$1" '$1 == l { print $3 }'; }
# on_disk PARTITION: whether it is on the disk
on_disk() {
	case $1 in
	"$disk"|"$disk"[ps][0-9]*) return 0 ;;
	esac
	return 1
}

[ ! -e /usr/local/share/rpi5-ab/VERSION ] ||
    die "not for an image of build-image.sh -A, see RPI5.md"
root=$(mount -p | awk '$2 == "/" { print $1 }')
[ "$root" = /dev/ufs/rootfs ] ||
    die "the root is $root, boot from the SD card first (see -u)"
sd=$(component ufs/rootfs)
[ -n "$sd" ] || die "cannot find the partition of $root"
sysctl -n kern.disks | tr ' ' '\n' | grep -qx "$disk" ||
    die "no disk $disk, there are: $(sysctl -n kern.disks).
The PCIe connector needs dtparam=pciex1 in /boot/efi/config.txt."
on_disk "$sd" && die "$disk has the running system"
old=$(component ufs/nvmeroot)
[ -z "$old" ] || on_disk "$old" ||
    die "there is another root on $old, disconnect it first"
for p in $(mount -p | awk '{ print $1 }') $(swapinfo | awk 'NR > 1 { print $1 }'); do
	p=${p#/dev/}
	c=$(component "$p")
	if on_disk "${c:-$p}"; then die "$p on $disk is in use"; fi
done

size=$(diskinfo "$disk" | cut -f3)
used=$(df -k / | awk 'NR == 2 { print $3 }')
[ $((size / 1024)) -gt $((used * 2 + 2097152)) ] || die "$disk is too small"

echo "Everything on this disk will be ERASED:"
echo
geom disk list "$disk" | grep -E 'Geom name|Mediasize|descr'
gpart show "$disk" 2>/dev/null || echo "   (no partitions)"
echo
printf 'Type the name of the disk (%s) to continue: ' "$disk"
read -r answer || answer=
[ "$answer" = "$disk" ] || die "nothing was changed"

mnt=$(mktemp -d /tmp/nvmeroot.XXXXXX) || exit 1
trap 'umount "$mnt" 2>/dev/null; rmdir "$mnt" 2>/dev/null' EXIT
trap 'exit 1' HUP INT TERM
# From here on an older copy on this disk must not be used any more.
unset_root || die "cannot change $conf"

if gpart show "$disk" > /dev/null 2>&1; then
	gpart destroy -F "$disk" || die "$disk is in use"
fi
gpart create -s gpt "$disk" || die "cannot partition $disk"
swap=
if [ "$size" -ge 32000000000 ]; then
	gpart add -t freebsd-swap -a 1m -s 4g -l nvmeswap "$disk" ||
	    die "cannot partition $disk"
	swap=/dev/gpt/nvmeswap
fi
gpart add -t freebsd-ufs -a 1m -l nvmeroot "$disk" ||
    die "cannot partition $disk"
newfs -U -t -L nvmeroot /dev/gpt/nvmeroot > /dev/null || die "newfs failed"
mount /dev/ufs/nvmeroot "$mnt" || die "cannot mount the new file system"

echo "copying, this takes some minutes (messages about sockets are harmless)"
tar --one-file-system -cf - -C / . | tar -xpf - -C "$mnt" ||
    die "the copy is not complete"

# Only one /boot, the loader reads it from the SD card.
chflags -R noschg "$mnt/boot" && rm -rf "$mnt/boot" &&
    mkdir -p "$mnt/sdcard" && ln -s sdcard/boot "$mnt/boot" ||
    die "cannot link /boot"
rm -f "$mnt/firstboot"
awk -v swap="$swap" '
	$3 == "swap" && swap != "" { next }
	$1 == "/dev/ufs/rootfs" && $2 == "/" {
		print "/dev/ufs/nvmeroot\t/\t\tufs\trw\t\t\t1\t1"
		print "# The SD card, /boot is a link to it"
		print "/dev/ufs/rootfs\t\t/sdcard\t\tufs\trw,noatime,failok\t2\t2"
		if (swap != "")
			print swap "\tnone\t\tswap\tsw\t\t\t0\t0"
		next
	}
	{ print }' /etc/fstab > "$mnt/etc/fstab" ||
    die "cannot write the new fstab"
[ "$(grep -c '^/dev/ufs/' "$mnt/etc/fstab")" = 2 ] ||
    die "/etc/fstab has no line for /dev/ufs/rootfs"
sync
umount "$mnt" || die "cannot unmount the new file system"
fsck_ffs -n /dev/ufs/nvmeroot > /dev/null || die "the new file system is damaged"

# The last step: until here the next boot uses the SD card.
echo "vfs.root.mountfrom=\"ufs:/dev/ufs/nvmeroot ufs:/dev/ufs/rootfs\" $mark" \
    >> $conf || die "cannot change $conf"
sync
cat <<EOF

Done.  After a reboot the root is on $disk, and the SD card is at /sdcard.
Leave the SD card in, the Raspberry Pi starts from it.
To go back: sh $0 -u
EOF
