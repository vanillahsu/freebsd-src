#!/bin/sh
# Wi-Fi speed of the Pi on one access point after the other (bands), 100 MB
# at a time, both directions, 3 times each.
#   Pi, as root (Wi-Fi goes down for a moment, so detached):
#	daemon -f sh rpi5-wifi-speed.sh pi BSSID BSSID ...
#   other machine, right after it, with the same number of BSSIDs:
#	sh rpi5-wifi-speed.sh from ADDRESS NUMBER
# BSSID/btc0 instead of BSSID: there without the Bluetooth coexistence of the
# chip (firmware variable btc_mode 0), afterwards it is put back.
# The Pi goes back to its normal network by itself, at the latest 15 minutes
# per BSSID after the other machine went silent.  Its log:
# /var/tmp/rpi5-wifi-speed.txt.
# Ports, for the first BSSID 5011 to the Pi, 5012 from it, 5018 finished,
# 5019 report; for the second 5021 and so on.
mb=${MB:-100}

if [ "$1" = from ]; then
	host=$2 bands=${3:-1}
	# connect PORT: wait for it, up to 90 s
	connect() {
		n=0
		until nc -z -G 1 "$host" "$1" > /dev/null 2>&1; do
			n=$((n + 1))
			[ $n -le 90 ] || { echo "no answer from $host port $1"; exit 1; }
			sleep 1
		done
		sleep 1
	}
	rate() {	# the last line of dd
		awk -v w="$1" -v want=$((mb * 1048576)) '/bytes transferred/ {
			ok = 1
			if ($1 != want) { printf "%s: broke off after %d bytes\n", w, $1; exit }
			printf "%s: %.1f MB/s\n", w, $1 / $5 / 1000000 }
		    END { if (!ok) print w ": failed" }'
	}
	b=0
	while [ $b -lt "$bands" ]; do
		b=$((b + 1))
		p=$((5000 + b * 10))
		echo "== network $b, waiting for the Pi"
		connect $((p + 1))
		for i in 1 2 3; do
			{ dd if=/dev/zero bs=1048576 count=$mb 2>&3 |
			    nc -G 5 -w 10 "$host" $((p + 1)) > /dev/null; } 3>&1 |
			    rate "Pi receives"
			sleep 1
			nc -d -G 5 -w 10 "$host" $((p + 2)) |
			    dd of=/dev/null bs=1048576 2>&1 | rate "Pi sends"
			sleep 1
		done
		nc -z -G 5 "$host" $((p + 8)) > /dev/null 2>&1
		sleep 4
		nc -d -G 5 -w 10 "$host" $((p + 9))
	done
	exit 0
fi

[ "$1" = pi ] && [ $# -ge 2 ] || { sed -n '2,16p' "$0" >&2; exit 2; }
shift
out=${OUT:-/var/tmp/rpi5-wifi-speed.txt}
up=${UP:-/usr/local/sbin/rpi5-wifi-up}
conf0=${CONF:-/etc/wpa_supplicant.conf}
umask 077
[ "$(id -u)" = 0 ] || { echo "run this as root" >&2; exit 1; }
grep -q 'psk=' "$conf0" || { echo "no network in $conf0" >&2; exit 1; }
[ -f "$up" ] || { echo "$up is missing" >&2; exit 1; }
ifconfig wlan0 > /dev/null || exit 1
tmp=$(mktemp -d ${RUN:-/var/run}/wifispeed.XXXXXX) || exit 1
exec > "$out" 2>&1

leave() {
	pkill -x wpa_supplicant
	pkill -f 'dhclient.*wlan0'
	sleep 1
}
# The coexistence as found: a 32-bit value of the firmware, little endian
sysctl hw.cywfm.fw_get=btc_mode > /dev/null
btc=$(sysctl -n hw.cywfm.fw_get | sed -n 's/.*word 0x\([0-9a-f]\).*/\1/p')
setbtc() { [ -z "$btc" ] || sysctl hw.cywfm.fw_get=btc_mode:0${1}000000 > /dev/null; }
servers=
stopservers() {
	[ -z "$servers" ] || kill $servers 2> /dev/null
	servers=
	pkill -f '^nc .*-l.* 50[0-9][0-9]$'
}
finish() {
	trap - EXIT
	stopservers
	setbtc "$btc"
	leave
	ifconfig wlan0 down
	sleep 1
	ifconfig wlan0 up
	sh "$up" > /dev/null 2>&1 && echo "back on the normal network" ||
	    echo "NOT back on the normal network"
	rm -rf "$tmp"
}
trap finish EXIT
trap 'exit 1' HUP INT TERM

join() {	# BSSID
	awk -v b="$1" '/^[ \t]*bssid=/ { next } { print }
	    /^[ \t]*ssid=/ { print "\tbssid=" b }' "$conf0" > "$tmp/conf"
	leave
	ifconfig wlan0 down
	sleep 1
	ifconfig wlan0 up
	wpa_supplicant -B -i wlan0 -c "$tmp/conf" > /dev/null
	n=0
	until ifconfig wlan0 | grep -q 'status: associated'; do
		n=$((n + 1))
		[ $n -le 40 ] || return 1
		sleep 1
	done
	pgrep -f 'dhclient.*wlan0' > /dev/null || dhclient wlan0 > /dev/null 2>&1
	n=0
	until ifconfig wlan0 | grep -q 'inet '; do
		n=$((n + 1))
		[ $n -le 30 ] || return 1
		sleep 1
	done
}
counts() {
	netstat -sp tcp | grep -E 'retransmit timeouts|data packets? .*retransmitted|out-of-order|duplicate packet'
	sysctl hw.cywfm.rx_errors hw.cywfm.rx_seq_lost hw.cywfm.flow_stops \
	    hw.cywfm.tx_waits hw.cywfm.rx_glom_errors | awk '{ print $2, $1 }'
}
report() {
	echo "-- $1"
	ifconfig wlan0 | grep 'channel'
	sysctl hw.cywfm.link_rssi hw.cywfm.link_noise hw.cywfm.link_rate
	for v in chanspec btc_mode; do
		sysctl hw.cywfm.fw_get=$v > /dev/null
		sysctl -n hw.cywfm.fw_get
	done
	echo "bytes received per transfer: $(tr -d ' ' < "$tmp/got" | grep -v '^0$' | tr '\n' ' ')"
	echo "change of the counters:"
	# "N words (M bytes)" lines, found again by their words
	awk '{ n = $1; k = $0; sub(/^[ \t]*[0-9]+ /, "", k)
	    gsub(/[0-9]+ bytes?/, "bytes", k); sub(/packets/, "packet", k)
	    if (NR == FNR) { a[k] = n; next }
	    print "  " n - a[k], k }' "$tmp/before" "$tmp/after"
}

sysctl hw.cywfm.f2_block hw.cywfm.glom_rx hw.cywfm.bus_hs_set hw.cywfm.poll_ms
b=0
for bssid in "$@"; do
	b=$((b + 1))
	p=$((5000 + b * 10))
	setbtc "$btc"
	if ! join "${bssid%/btc0}"; then
		echo "-- $bssid: not joined"
		continue
	fi
	[ "$bssid" = "${bssid%/btc0}" ] || setbtc 0
	: > "$tmp/got"
	counts > "$tmp/before"
	while :; do nc -d -l $((p + 1)) | wc -c >> "$tmp/got"; done &
	servers="$!"
	while :; do
		dd if=/dev/zero bs=1m count=$mb 2> /dev/null | nc -l -N $((p + 2))
	done > /dev/null 2>&1 &
	servers="$servers $!"
	timeout 900 nc -d -l $((p + 8)) > /dev/null
	counts > "$tmp/after"
	stopservers
	report "$bssid" > "$tmp/report"
	cat "$tmp/report"
	timeout 30 nc -l -N $((p + 9)) < "$tmp/report" > /dev/null
	sleep 1
done
