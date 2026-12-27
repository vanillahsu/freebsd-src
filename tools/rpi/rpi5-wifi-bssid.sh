#!/bin/sh
# Join one access point (one band) by its BSSID, go back if that fails.
# usage: nohup sh rpi5-wifi-bssid.sh SSID BSSID > /root/wifi5.log 2>&1 &
# The first configuration is kept in /etc/wpa_supplicant.conf.old.
conf=${CONF:-/etc/wpa_supplicant.conf}
ssid=$1
bssid=$2
[ -n "$bssid" ] || { echo "usage: $0 SSID BSSID" >&2; exit 2; }
umask 077

[ -f "$conf.old" ] || cp "$conf" "$conf.old" || exit 1
if ! grep -q "ssid=\"$ssid\"" "$conf.old" || ! grep -q 'psk=' "$conf.old"; then
    echo "$conf.old has no complete entry for this network, nothing changed"
    exit 1
fi
awk -v b="$bssid" -v s="ssid=\"$ssid\"" '
    /^[ \t]*bssid=/ { next }
    { print }
    /^[ \t]*ssid=/ && index($0, s) { print "    bssid=" b }
' "$conf.old" > "$conf.new" || exit 1
grep -q "bssid=$bssid" "$conf.new" || { echo "nothing changed"; exit 1; }
[ -z "$DRYRUN" ] || exit 0
mv "$conf.new" "$conf"

join() {
    pkill -x wpa_supplicant
    pkill -f 'dhclient.*wlan0'
    sleep 2
    wpa_supplicant -B -i wlan0 -c "$conf"
    n=0
    while [ $n -lt 40 ]; do
        sleep 1
        n=$((n + 1))
        if ifconfig wlan0 | grep -q 'status: associated'; then
            dhclient wlan0
            return 0
        fi
    done
    return 1
}

if join; then
    echo "joined"
else
    echo "failed, going back"
    cp "$conf.old" "$conf"
    join
fi
ifconfig wlan0 | grep -E 'channel|status'
