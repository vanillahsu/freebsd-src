#!/bin/sh
# Join the on-board Wi-Fi at boot, in the background.
#   sh install.sh            install and enable
#   sh install.sh uninstall  remove it again
die() { echo "ERROR: $*" >&2; exit 1; }
cd "$(dirname "$0")" || exit 1
[ "$(id -u)" = 0 ] || die "run this as root"
case $1 in
uninstall)
	rm -f /usr/local/etc/rc.d/rpi5_wifi /usr/local/libexec/rpi5-wifi-boot \
	    /usr/local/sbin/rpi5-wifi-up /var/db/rpi5-wifi.trying
	sysrc -x rpi5_wifi_enable
	echo "removed, the current connection stays"
	exit 0 ;;
"") ;;
*) die "usage: $0 [uninstall]" ;;
esac
grep -q 'psk=' /etc/wpa_supplicant.conf ||
    die "no network in /etc/wpa_supplicant.conf"
[ -f ../rpi5-wifi-up.sh ] || die "rpi5-wifi-up.sh is missing"
grep -Eq '^(kld_list=.*cywfm|wlans_cywfm0=)' /etc/rc.conf &&
    die "rc.conf already starts cywfm, remove that first"
mkdir -p /usr/local/etc/rc.d /usr/local/libexec /usr/local/sbin
install -o root -g wheel -m 555 rpi5_wifi /usr/local/etc/rc.d/rpi5_wifi &&
    install -o root -g wheel -m 555 rpi5-wifi-boot /usr/local/libexec/ &&
    install -o root -g wheel -m 555 ../rpi5-wifi-up.sh \
	/usr/local/sbin/rpi5-wifi-up &&
    sysrc rpi5_wifi_enable=YES && sync || die "installing failed"
echo "installed, it runs at the next boot"
