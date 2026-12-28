#!/bin/sh
# Tries the UHS-I modes of the SD card slot of a Raspberry Pi 5.  Run as root.
#
# usage: rpi5-sd-uhs-test start 1|2 | check | status | clean
#   start 1   write a test file, then restart with SDR50 (100 MHz) for ONE boot
#   start 2   the same with SDR104 (200 MHz)
#   check     after the restart: speed, contents and errors.  Run it again
#             after the next restart, that verifies what UHS-I has written.
#   status    the mode of this boot, and the results so far
#   clean     remove the files of this test
#
# The setting is in /boot/nextboot.conf.  The loader marks it as used before the
# kernel starts, so every other start uses the normal mode again: a restart, a
# panic or a power cut.  When nothing happens for some minutes, disconnect the
# power: a card that was left in 1.8 V signaling needs that.
set -u
umask 077
PATH=/sbin:/bin:/usr/sbin:/usr/bin
D=/var/db/rpi5-sd-uhs
NB=/boot/nextboot.conf
MB=${MB:-512}
T=/tmp/rpi5-sd-uhs
GUARD=/var/run/rpi5-sd-uhs.guard
GUARD_TIME=${GUARD_TIME:-900}

die() { echo "ERROR: $*" >&2; exit 1; }
usage() { sed -n '/^# usage/,/^#   clean/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
fails=0
say() { echo "$*"; echo "$(date '+%F %T') $*" >> $D/log; }
ok() { say "ok    $*"; }
bad() { say "FAIL  $*"; fails=$((fails + 1)); }

# The root of an A/B system is read-only.
ro=no
root_rw() {
	mount -p | awk '$2 == "/" && $4 ~ /(^|,)ro(,|$)/ { f = 1 } END { exit !f }' ||
	    return 0
	ro=yes
	mount -uw / || die "cannot write to /"
}
root_ro() {
	[ $ro = yes ] || return 0
	ro=no
	mount -ur / || echo "WARNING: / is still writable, restart when you are done" >&2
}

disk() {
	d=$(mount -p | awk '$2 == "/" { print $1 }')
	case $d in
	/dev/ufs/*) d=$(glabel status -s | awk -v l="${d#/dev/}" '$1 == l { print $3 }') ;;
	esac
	echo "${d#/dev/}" | sed 's/s[0-9][a-z]*$//'
}
level() { kenv -q hw.sdhci_bcm2712.uhs || echo 0; }
# The messages of this boot: older ones can survive a restart
messages() {
	dmesg -a | awk '/---<<BOOT>>---/ { n = 0 } { l[n++] = $0 }
	    END { for (i = 0; i < n; i++) print l[i] }'
}
clock() {
	messages | sed -n "s/^$(disk): .* \([0-9.]*MHz\/[0-9]bit\).*/\1/p" | tail -1
}
# Messages of the card and its slot that mean trouble
errors() {
	messages | grep -E '^(mmcsd|mmc|sdhci)[a-z0-9_-]*:' |
	    grep -iE 'error|fail|timeout|crc|cannot|falling|abort|re-?tun|did not' | sort -u
}
# speed FILE MB: megabytes per second of a read
speed() {
	dd if="$1" of=/dev/null bs=1m count="$2" 2>&1 |
	    sed -n 's/.*(\([0-9]*\) bytes\/sec).*/\1/p' |
	    awk '{ printf "%.1f", $1 / 1000000 }'
}

# A card that no longer answers stops everything that needs a file.  This
# program is in memory then, and restarts the board.
guard_on() {
	mkdir -p $T && cp /sbin/reboot $T/ || die "cannot write to $T"
	daemon -f -p $GUARD /bin/sh -c \
	    "sleep $GUARD_TIME; exec $T/reboot -f -q -n"
}
guard_off() {
	[ ! -s $GUARD ] || pkill -g "$(ps -o pgid= -p "$(cat $GUARD)" | tr -d ' ')"
	rm -rf $GUARD /tmp/rpi5-sd-uhs
}

start() {
	case ${1-} in 1|2) ;; *) usage ;; esac
	sysctl -n hw.sdhci_bcm2712.uhs > /dev/null 2>&1 ||
	    die "this kernel has no UHS-I driver for the SD card"
	[ "$(level)" = 0 ] || die "this boot has UHS-I already, restart first"
	if [ -r /usr/local/libexec/rpi5-ab.subr ]; then
		. /usr/local/libexec/rpi5-ab.subr
		! in_trial || die "an update is being tried, wait until it is confirmed"
		# Otherwise the setting waits here for a start of this system.
		/usr/local/sbin/rpi5-ab status | awk '/^running:/ { r = $3 } /^default:/ { d = $3 }
		    END { sub(/,.*/, "", r); exit !(r != "" && r == d) }' ||
		    die "the running system is not the default, restart first"
	fi
	case $(disk) in
	mmcsd[0-9]*|${UHS_TEST_DISK:-mmcsd0}) ;;
	*) die "the root file system is not on the SD card" ;;
	esac
	[ ! -e $NB ] || grep -q '^nextboot_enable="NO"' $NB ||
	    die "$NB is there already"
	mkdir -p $D || exit 1
	[ "$(df -m $D | awk 'NR == 2 { print $4 }')" -gt $((MB * 3)) ] ||
	    die "$D needs $((MB * 3)) MB"

	echo "writing $MB MB for the comparison"
	dd if=/dev/random of=$D/normal bs=1m count=$MB status=none && fsync $D/normal &&
	    sha256 -q $D/normal > $D/normal.sum || die "cannot write to $D"
	say "normal mode: $(clock), reads $(speed "/dev/$(disk)" $MB) MB/s"

	errors > $D/errors
	rm -f $D/uhs $D/uhs.sum

	trap root_ro EXIT
	trap 'exit 1' HUP INT TERM
	root_rw
	# Not the regulators, either: nothing but the SD driver may turn them off.
	nextboot -e hw.sdhci_bcm2712.uhs="$1" -e hw.bcm2712_gpio.aon=1 \
	    -e hw.regulator.disable_unused=0 &&
	    [ "$(head -1 $NB)" = 'nextboot_enable="YES"' ] ||
	    { rm -f $NB; die "cannot write $NB"; }
	root_ro
	echo "$1" > $D/started
	say "restarting with UHS-I level $1, once"
	sync
	shutdown -r now
}

# The loader could not mark the setting as used: do not start with it again.
used() {
	[ ! -e $NB ] || grep -q '^nextboot_enable="NO"' $NB && return
	root_rw
	rm -f $NB && fsync /boot
	root_ro
	bad "the loader did not mark the setting as used, removed it now"
}

check() {
	[ -s $D/normal.sum ] || die "run this first: $0 start 1"
	trap 'root_ro; guard_off' EXIT
	trap 'exit 1' HUP INT TERM
	used
	want=$(cat $D/started 2> /dev/null)
	now=$(level)
	if [ "$now" = 0 ]; then
		if [ "$want" = checking ]; then
			bad "the board restarted during the check with UHS-I"
			rm -f $D/started
		elif [ "$want" = interrupted ]; then
			say "the check with UHS-I was interrupted, start again"
			rm -f $D/started
		elif [ -n "$want" ]; then
			bad "UHS-I level $want: the board started without it, so that boot failed"
			rm -f $D/started
		elif [ -s $D/uhs.sum ]; then
			if [ "$(sha256 -q $D/uhs)" = "$(cat $D/uhs.sum)" ]; then
				ok "what UHS-I has written is right, read in normal mode"
			else
				bad "what UHS-I has written is WRONG"
			fi
		else
			echo "normal mode, nothing to check"
		fi
		return
	fi

	echo checking > $D/started
	fsync $D/started
	trap 'echo interrupted > $D/started; exit 1' HUP INT TERM
	guard_on
	c=$(clock)
	say "UHS-I level $now: $c"
	case $now:$c in
	1:100.0MHz/4bit|2:200.0MHz/4bit) ok "the card uses the fast mode" ;;
	2:100.0MHz/4bit)
		# The best mode that both have, so see what the controller has.
		caps=$(sysctl -n dev.sdhci_bcm2712.0.slot0.debug.dumpcaps 2> /dev/null)
		case $caps in
		*": 200MHz"*UHS-I:*SDR104*) ok "SDR50, the controller has SDR104 but the card did not offer it" ;;
		*UHS-I:*SDR104*) bad "the clock of the controller is too slow for SDR104" ;;
		*UHS-I:*) bad "SDR50, the controller does not report SDR104" ;;
		*) bad "SDR50 instead of SDR104, for an unknown reason" ;;
		esac
		echo "$caps" ;;
	*) bad "the card does not use the fast mode" ;;
	esac
	# With more than one user of the supply, the card cannot be turned off at the
	# end, and the board may not be able to start from it.
	n=$(sysctl -n hw.regulator.vcc-sd.enable_cnt 2> /dev/null)
	[ "${n:-1}" = 1 ] || bad "the power of the card has $n users instead of 1"
	# Not in memory yet after a restart
	echo "reading"
	if [ "$(sha256 -q $D/normal)" = "$(cat $D/normal.sum)" ]; then
		ok "$MB MB written in normal mode are read right"
	else
		bad "$MB MB written in normal mode are read WRONG"
	fi
	raw=/dev/$(disk)
	say "reads $(speed "$raw" $MB), $(speed "$raw" $MB), $(speed "$raw" $MB) MB/s"

	echo "writing, with a read at the same time"
	dd if="$raw" of=/dev/null bs=1m count=$((MB * 4)) skip=$MB status=none &
	r=$!
	b=$(date +%s)
	rm -f $D/uhs.sum
	if dd if=/dev/random bs=1m count=$MB status=none | tee $D/uhs |
	    sha256 -q > $D/uhs.new && fsync $D/uhs $D/uhs.new &&
	    [ "$(stat -f %z $D/uhs)" = $((MB * 1048576)) ]; then
		s=$(($(date +%s) - b))
		say "wrote $MB MB in $s s"
		mv $D/uhs.new $D/uhs.sum
	else
		bad "cannot write"
	fi
	wait $r || bad "a read failed"

	errors | comm -23 - $D/errors > $T/new
	if [ -s $T/new ]; then
		bad "messages of the driver that the normal mode does not have:"
		tee -a $D/log < $T/new
	else
		ok "no errors of the driver"
	fi
	rm -f $D/started
	fsync $D/log $D
	echo
	[ $fails = 0 ] || echo "$fails problems."
	echo "Now restart, which goes back to the normal mode:  shutdown -r now"
	echo "Then run this again:  $0 check"
}

status() {
	case $(level) in
	0) echo "this boot: normal mode, $(clock)" ;;
	*) echo "this boot: UHS-I level $(level), $(clock)" ;;
	esac
	[ ! -e $NB ] || echo "$NB: $(head -1 $NB)"
	[ ! -s $D/log ] || { echo; tail -40 $D/log; }
	errors
}

[ "$(id -u)" = 0 ] || die "run this as root"
case ${1-} in
start) start "${2-}" ;;
check) check; [ $fails = 0 ] ;;
status) status ;;
clean) rm -rf /var/db/rpi5-sd-uhs; echo "removed $D" ;;
*) usage ;;
esac
