#!/bin/sh
# Does the flag "tryboot" of the Raspberry Pi firmware survive a restart of
# FreeBSD?  With it, the firmware starts once with tryboot.txt instead of
# config.txt.  Here, tryboot.txt is a copy of config.txt, so that both starts are
# the same; the device tree tells them apart.  See docs/specs/ab-update.md.
#
# usage: sh test.sh check | arm | clean
#   check   what the firmware reports; changes nothing
#   arm     writes tryboot.txt and sets the flag, then restart: shutdown -r now
#   clean   clears the flag and removes tryboot.txt
#
# Expected of "check": tryboot 0 now, 1 after "arm" and a restart, and 0 again
# after another restart.  A 0 means that the flag was lost only if exactly one
# restart, with shutdown and without pulling the plug, came after "arm".
# If the board does not start: pull the power plug and put it in again, the
# flag is used up then.
# Never remove tryboot.txt by hand while the flag is set: a Raspberry Pi 5 was
# reported not to start without the file, even after the power was off.
set -u
umask 022
PATH=/sbin:/bin:/usr/sbin:/usr/bin
cd "$(dirname "$0")" || exit 1
EFI=/boot/efi
usage() { sed -n '/^# usage/,/^#   clean/s/^# \{0,1\}//p' test.sh >&2; exit 2; }
die() { echo "ERROR: $*" >&2; exit 1; }

[ $# = 1 ] || usage
[ "$(id -u)" = 0 ] || die "run this as root"

# number NAME: a value of the boot loader in the device tree
number() {
	v=$(ofwdump -R -P "$1" /chosen/bootloader 2> /dev/null | od -An -v -tx1 |
	    tr -d ' \n')
	case ${#v} in
	8) echo $((0x$v)) ;;
	0) echo "not reported" ;;
	*) echo "0x$v" ;;
	esac
}
text() {
	ofwdump -R -P "$1" /chosen/bootloader 2> /dev/null | tr -d '\0' | head -c 80
}
board() {
	case $(ofwdump -R -P compatible / 2> /dev/null | tr '\0' ' ') in
	*raspberrypi,5-model-b*) ;;
	*) die "this is not a Raspberry Pi 5" ;;
	esac
}
mounted() {
	mount -p | awk -v d=$EFI '$2 == d && $3 == "msdosfs" { f = 1 } END { exit !f }' ||
	    die "$EFI is not mounted: mount $EFI"
	[ -s $EFI/config.txt ] || die "there is no $EFI/config.txt"
}

case $1 in
check)
	board
	t=$(number build-timestamp)
	echo "boot loader:  $(text version)"
	case $t in
	*[!0-9]*) echo "built:        $t" ;;
	*) echo "built:        $(date -u -r "$t" +%Y-%m-%d)" ;;
	esac
	echo "partition:    $(number partition)"
	echo "tryboot:      $(number tryboot)"
	echo "capabilities: $(number capabilities) (bit 3, value 8: tryboot)"
	./tryboot get
	mounted
	(cd $EFI && ls -l config.txt; ls -l tryboot.txt autoboot.txt 2> /dev/null)
	echo "started:      $(sysctl -n kern.boottime | sed 's/.*} //')"
	[ ! -e armed ] || echo "armed:        $(head -1 armed)"
	last reboot | head -4
	;;
arm)
	board
	mounted
	[ ! -e $EFI/autoboot.txt ] || die "there is an autoboot.txt"
	# Some versions of the boot loader misread it, even in a comment.
	! grep -qi tryboot $EFI/config.txt || die "config.txt mentions tryboot"
	[ "$(number tryboot)" = 0 ] ||
	    die "the boot loader reports tryboot $(number tryboot) for this start, not 0"
	# Asks before anything is written: does the firmware know the flag?
	./tryboot get || exit 1
	if [ -e $EFI/tryboot.txt ]; then
		cmp -s $EFI/config.txt $EFI/tryboot.txt ||
		    die "there is another tryboot.txt, move it away"
	else
		cp $EFI/config.txt $EFI/tryboot.new && fsync $EFI/tryboot.new &&
		    cmp $EFI/config.txt $EFI/tryboot.new &&
		    mv $EFI/tryboot.new $EFI/tryboot.txt || {
			rm -f $EFI/tryboot.new
			die "cannot write tryboot.txt"
		}
	fi
	fsync $EFI/tryboot.txt || die "cannot write tryboot.txt"
	sync
	./tryboot set || {
		./tryboot clear && die "the flag is not set"
		die "the flag may still be set, keep tryboot.txt"
	}
	{ date; sysctl -n kern.boottime; } > armed && fsync armed
	echo "Now: shutdown -r now"
	;;
clean)
	board
	mounted
	./tryboot clear || die "the flag may still be set, tryboot.txt stays"
	rm -f armed
	if [ -e $EFI/tryboot.txt ]; then
		cmp -s $EFI/config.txt $EFI/tryboot.txt ||
		    die "tryboot.txt is not a copy of config.txt, it stays"
		rm $EFI/tryboot.txt || exit 1
		sync
	fi
	echo "clean"
	;;
*) usage ;;
esac
