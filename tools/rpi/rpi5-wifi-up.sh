#!/bin/sh
# Start the on-board Wi-Fi by hand, as root, once after a boot.
# The network is in /etc/wpa_supplicant.conf.
conf=/etc/wpa_supplicant.conf
grep -q 'psk=' $conf || { echo "no network in $conf" >&2; exit 1; }
sysctl net.route.algo.inet6.algo=radix6 > /dev/null
kldstat -q -n cywfm.ko || kldload cywfm || exit 1
ifconfig wlan0 > /dev/null 2>&1 ||
    ifconfig wlan0 create wlandev cywfm0 country TW || exit 1
# A scan sometimes misses our access point.  net80211 answers the next ones
# from the same results for 60 seconds, 10 is the smallest value it takes.
ifconfig wlan0 scanvalid 10
pgrep -x wpa_supplicant > /dev/null || wpa_supplicant -B -i wlan0 -c $conf
n=0
until ifconfig wlan0 | grep -q 'status: associated'; do
    n=$((n + 1))
    [ $n -le 90 ] || { echo "not associated after 90 seconds" >&2; exit 1; }
    sleep 1
done
pgrep -f 'dhclient.*wlan0' > /dev/null || dhclient wlan0
# devd(8) may have started dhclient, which then works in the background
n=0
until ifconfig wlan0 | grep -q 'inet '; do
    n=$((n + 1))
    [ $n -le 30 ] || { echo "no IPv4 address after 30 seconds" >&2; exit 1; }
    sleep 1
done
ifconfig wlan0 | grep -E 'inet |status'
