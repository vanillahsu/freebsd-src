#!/bin/sh
# How well do joins work?  Leaves and joins the network again and again, as
# root, about 6 minutes with 10 rounds, and compares:
#   new   the driver's own settings: a join without an answer is repeated
#   old   no repeats (hw.cywfm.join_tries=1, join_fw_retry=0)
# ONLY=new leaves out the second one, 40 rounds then take about 8 minutes.
# The frame counters of the chip tell what a failed join missed.
# Wi-Fi is down in between, so start it detached:
#   daemon -f sh rpi5-wifi-join-test.sh 10
# With BSSIDs it compares these access points instead of the conditions:
#   daemon -f sh rpi5-wifi-join-test.sh 6 BSSID BSSID ...
# The result is in /var/tmp/rpi5-wifi-join.txt.  Settings are put back.
rounds=${1:-6}
[ $# -eq 0 ] || shift
out=${OUT:-/var/tmp/rpi5-wifi-join.txt}
msgs=${MSGS:-/var/log/messages}
up=${UP:-/usr/local/sbin/rpi5-wifi-up}
conf0=${CONF:-/etc/wpa_supplicant.conf}
conf=$conf0
umask 077
tmp=$(mktemp -d ${RUN:-/var/run}/wifijoin.XXXXXX) || exit 1

[ "$(id -u)" = 0 ] || { echo "run this as root" >&2; exit 1; }
grep -q 'psk=' "$conf0" || { echo "no network in $conf0" >&2; exit 1; }
[ -f "$up" ] || { echo "$up is missing" >&2; exit 1; }
ifconfig wlan0 > /dev/null || exit 1
count0=$(sysctl -n hw.cywfm.join_counters) || exit 1

tries0=$(sysctl -n hw.cywfm.join_tries) || exit 1	# not in an old driver
retry0=$(sysctl -n hw.cywfm.join_fw_retry) || exit 1

finish() {
	trap - EXIT
	sysctl hw.cywfm.join_counters=$count0 hw.cywfm.join_tries=$tries0 \
	    hw.cywfm.join_fw_retry=$retry0 > /dev/null
	# The join by hand starts it again, with the configuration in /etc
	pkill -x wpa_supplicant
	sleep 1
	rm -rf "$tmp"
	ifconfig wlan0 up
	sh "$up" > /dev/null 2>&1
	echo "finished $(date '+%T')" >> "$out"
}
# A copy of the configuration that allows only the access point $1
pin() {
	awk -v b="$1" '/^[ \t]*bssid=/ { next } { print }
	    /^[ \t]*ssid=/ { print "\tbssid=" b }' "$conf0" > "$tmp/$1"
	conf=$tmp/$1
}
trap finish EXIT
trap 'exit 1' HUP INT TERM

# One line per join attempt from the "join counters" lines: acks of the access
# point for our frames, answers (management frames for us) and beacons heard.
# The driver logs 24 words at most, so a counter past the last one is "?".
counters() {
	awk -v name="$1" '
	function get(o) { return (o in c) ? c[o] : (cut && o > last) ? "?" : 0 }
	/cywfm: join: .* status [0-9]+ after [0-9]+ ms/ {
		for (i = 1; i < NF; i++) if ($i == "after") ms = $(i + 1)
	}
	/cywfm: join counters, authentication status/ {
		split("", c); last = 0; st = n = "?"
		for (i = 1; i <= NF; i++) {
			if ($i == "status") { st = $(i + 1); sub(":", "", st) }
			if ($i == "changed") n = $(i - 1)
			if ($i ~ /^[0-9]+:[+-][0-9]+$/) {
				split($i, a, ":"); c[a[1]] = a[2] + 0
				last = a[1] + 0
			}
		}
		cut = n > 24
		b = get(344); d = get(352)
		b = (b == "?" || d == "?") ? "?" : b + d
		printf "  %s status %s: sent %s, acks heard %s, answers %s, beacons %s, ack timeouts %s, after %s ms\n", \
		    name, st, get(196), get(308), get(292), b, get(356), ms
	}'
}
failed() { grep -c 'cywfm: join failed' "$msgs"; }

# round NAME JOIN_TRIES JOIN_FW_RETRY
round() {
	pkill -x wpa_supplicant
	pkill -f 'dhclient.*wlan0'
	sleep 1
	ifconfig wlan0 down
	sleep 2
	sysctl hw.cywfm.join_tries=$2 hw.cywfm.join_fw_retry=$3 > /dev/null
	before=$(failed)
	line=$(wc -l < "$msgs")
	ifconfig wlan0 up
	wpa_supplicant -B -i wlan0 -c "$conf" > /dev/null 2>&1
	n=0 state=joined
	until ifconfig wlan0 | grep -q 'status: associated'; do
		n=$((n + 1))
		[ $n -le 40 ] || { state="NOT joined"; break; }
		sleep 1
	done
	sleep 2
	echo "$1 failed: $(($(failed) - before)) $state after ${n}s" >> "$out"
	tail -n +$((line + 1)) "$msgs" | counters "$1" >> "$out"
}

sysctl hw.cywfm.join_counters=1 > /dev/null
echo "started $(date '+%T'), $rounds rounds, join_tries $tries0, join_fw_retry $retry0" > "$out"
i=0
while [ $i -lt $rounds ]; do
	i=$((i + 1))
	if [ $# -gt 0 ]; then
		for b in "$@"; do
			pin "$b"
			round "$b" "$tries0" "$retry0"
		done
		continue
	fi
	round new "$tries0" "$retry0"
	[ "$ONLY" = new ] || round old 1 0
done
[ $# -gt 0 ] || set -- new ${ONLY:-old}
[ "$1" != "$2" ] || shift
for v in "$@"; do
	awk -v v=$v '$1 == v && $2 == "failed:" {
		r++; t = $NF + 0; s += t; f += $3
		if (/NOT joined/) no++
		if (t > max) max = t }
	    END { printf "SUM %-17s %d joins, %d not joined, %.1f s on average, %d s at most, %d timeouts\n",
		v, r, no, r ? s / r : 0, max, f }' "$out"
done > "$out.sum"
cat "$out.sum" >> "$out"; rm -f "$out.sum"
