#!/bin/sh
# rpi5-check.sh -- check which Raspberry Pi 5 drivers work and collect a report.
#
# usage: sh rpi5-check.sh [-t] [-o report]
#   -t  also run short active tests (disk read, ping of the gateway).
#       Nothing is written to a disk except the report.
#   -o  where to write the report (default: /var/tmp/rpi5-report-<time>.txt)
#
# Changes no settings.  MAC addresses, IP addresses, serial numbers, the host
# name and Wi-Fi names are removed from the report.
#
# Exit status: 0 no failure, 1 at least one FAIL, 2 usage or no root.

PATH=/sbin:/bin:/usr/sbin:/usr/bin
export PATH
LC_ALL=C
export LC_ALL
umask 077

active=0
out=
while getopts to: opt; do
	case $opt in
	t) active=1 ;;
	o) out=$OPTARG ;;
	*) echo "usage: $0 [-t] [-o report]" >&2; exit 2 ;;
	esac
done
if [ "$(uname -s)" != FreeBSD ]; then
	echo "$0: this must run on FreeBSD on the Raspberry Pi 5" >&2
	exit 2
fi
if [ "$(id -u)" != 0 ]; then
	echo "$0: run this as root" >&2
	exit 2
fi
: "${out:=/var/tmp/rpi5-report-$(date +%Y%m%d-%H%M%S).txt}"
tmp=$(mktemp -d /tmp/rpi5check.XXXXXX) || exit 2
trap 'rm -rf "$tmp"' EXIT
trap 'exit 2' HUP INT TERM

npass=0 nwarn=0 nfail=0 ninfo=0
say() {
	printf '%-4s  %-22s %s\n' "$1" "$2" "$3"
	printf '%-4s  %-22s %s\n' "$1" "$2" "$3" >> "$tmp/summary"
}
pass() { npass=$((npass + 1)); say PASS "$@"; }
warn() { nwarn=$((nwarn + 1)); say WARN "$@"; }
fail() { nfail=$((nfail + 1)); say FAIL "$@"; }
info() { ninfo=$((ninfo + 1)); say INFO "$@"; }

sysctl dev > "$tmp/dev" 2>/dev/null
if [ -s /var/run/dmesg.boot ]; then
	cat /var/run/dmesg.boot > "$tmp/dmesg"
else
	dmesg -a > "$tmp/dmesg"
fi
dmesg -a > "$tmp/dmesg.now"
devinfo -v > "$tmp/devinfo" 2>/dev/null
# Only these properties, others identify the board or are random seeds.
{
	ofwdump -P reg /memory@0
	for p in bootargs stdout-path; do ofwdump -S -P $p /chosen; done
	for p in version build-timestamp update-timestamp boot-mode partition \
	    tryboot; do
		ofwdump -P $p /chosen/bootloader
	done
	ofwdump -a -P status
} > "$tmp/ofw" 2>/dev/null

# unit DESC: the names (driver and unit) of the devices with this description
unit() {
	sed -n "s|^dev\.\([^.]*\)\.\([0-9]*\)\.%desc: $1.*|\1\2|p" "$tmp/dev" |
	    tr '\n' ' ' | sed 's/ $//'
}
# drv NAME: the attached units of a driver
drv() {
	sed -n "s/^dev\.\($1\)\.\([0-9][0-9]*\)\.%desc: .*/\1\2/p" "$tmp/dev" |
	    tr '\n' ' ' | sed 's/ $//'
}
# need LABEL DESC / opt LABEL DESC HINT
need() {
	u=$(unit "$2")
	if [ -n "$u" ]; then pass "$1" "$u"; else fail "$1" "not attached"; fi
}
opt() {
	u=$(unit "$2")
	if [ -n "$u" ]; then pass "$1" "$u"; else info "$1" "not attached ($3)"; fi
}
val() { sysctl -n "$1" 2>/dev/null; }

echo "== Board and boot"
model=$(val hw.fdt.model)
case $model in
*"Pi 5"*|*"Compute Module 5"*|*"Pi 500"*) pass board "$model" ;;
"") fail board "no device tree, booted with ACPI?" ;;
*) fail board "not a Raspberry Pi 5: $model" ;;
esac
info kernel "$(uname -K) $(uname -i) $(uname -r)"
ncpu=$(val hw.ncpu)
if [ "$ncpu" = 4 ]; then pass cpus 4; else fail cpus "$ncpu of 4 started"; fi
info firmware "revision $(val dev.bcm2835_firmware.0.revision)"
info memory "$(($(val hw.physmem) / 1048576)) MB"

echo "== SoC"
need "GPIO" "BCM2712 GPIO"
need "MSI controller" "BCM2712 MSI-X"
need "reset controller" "Broadcom STB reset"
need "mailbox" "BCM2835 VideoCore Mailbox"
need "firmware" "BCM2835 Firmware"
need "watchdog" "BCM2708/2835 Watchdog"
need "random numbers" "Broadcom BCM2835/BCM2838 RNG"
opt "pin controller" "BCM2712 pin" "missing in some device trees"
f=$(val dev.cpu.0.freq)
if [ -n "$f" ]; then
	pass "CPU frequency" "$f MHz, levels $(val dev.cpu.0.freq_levels)"
else
	fail "CPU frequency" "no driver"
fi

echo "== PCIe and RP1"
need "PCIe" "BCM2712 PCI-express"
grep -q 'pcie2 link up' "$tmp/dmesg" &&
    pass "RP1 link" "$(sed -n 's/.*\(pcie2 link up.*\)/\1/p' "$tmp/dmesg" | tail -1)" ||
    fail "RP1 link" "no 'pcie2 link up' message"
if grep -q 'pcie1 link up' "$tmp/dmesg"; then
	pass "external PCIe" \
	    "$(sed -n 's/.*\(pcie1 link up.*\)/\1/p' "$tmp/dmesg" | tail -1)"
else
	info "external PCIe" "nothing connected or dtparam=pciex1 missing"
fi
need "RP1" "Raspberry Pi RP1 south"
need "RP1 clocks" "RP1 clock"
need "RP1 GPIO" "RP1 GPIO"
opt "RP1 PWM" "RP1 PWM" "only with the vendor device tree"
opt "RP1 ADC" "RP1 ADC" "only with the vendor device tree"
opt "RP1 I2C" "DesignWare I2C" "needs dtparam=i2c_arm=on"
opt "RP1 SPI" "DesignWare SPI" "needs dtparam=spi=on"
opt "RP1 I2S" "RP1 DesignWare I2S controller" "needs dtoverlay=rpi5-i2s"

echo "== Ethernet, USB, storage"
u=$(drv cgem)
if [ -z "$u" ]; then
	fail Ethernet "cgem not attached"
else
	st=$(ifconfig cgem0 2>/dev/null | sed -n 's/.*media: //p;s/.*status: /status: /p' | tr '\n' ' ')
	case $st in
	*"status: active"*) pass Ethernet "$st" ;;
	*) warn Ethernet "attached, no link (cable?) $st" ;;
	esac
	for c in _rxdmamapfails _txdmamapfails _dmaerrs _resets _rxoverruns \
	    _rxnobufs; do
		v=$(val "dev.cgem.0.$c")
		[ -z "$v" ] || [ "$v" = 0 ] || warn "cgem $c" "$v"
	done
	e=$(val dev.cgem.0.stats.rx_frames_fcs_errs)
	[ -z "$e" ] || [ "$e" = 0 ] || warn "cgem FCS errors" "$e"
fi
# The class is called after the glue driver; xhciN would be a PCIe card.
u=$(unit "Synopsys Designware DWC3")
n=$(echo "$u" | wc -w | tr -d ' ')
if [ "$n" -ge 2 ]; then
	pass "USB controllers" "$u"
else
	fail "USB controllers" "$n of 2 attached"
fi
info "USB devices" "$(usbconfig list 2>/dev/null | grep -vci "root hub") connected"
# mmc_at ADDRESS: the attached controller of this device tree node
mmc_at() {
	sed -n "s/^dev\.\(sdhci_[a-z0-9]*\)\.\([0-9]*\)\.%pnpinfo: .*name=mmc@$1 .*/\1\2/p" \
	    "$tmp/dev"
}
u=$(mmc_at fff000)
if [ -n "$u" ]; then pass "SD controller" "$u"; else fail "SD controller" "not attached"; fi
u=$(mmc_at 1100000)
if [ -n "$u" ]; then pass "Wi-Fi controller" "$u"; else info "Wi-Fi controller" "not attached"; fi
s=$(sed -n 's/^\(mmcsd[0-9]*\): \(.*\)/\1: \2/p' "$tmp/dmesg" |
    grep -E 'MB|GB' | sed 's/SN [0-9A-Fa-f]* //' | tail -1)
if [ -n "$s" ]; then pass "SD card" "$s"; else info "SD card" "none"; fi
u=$(drv nvme)
if [ -n "$u" ]; then pass NVMe "$u"; else info NVMe none; fi

echo "== Firmware services"
t=$(val dev.cpu.0.temperature)
[ -n "$t" ] && info "CPU temperature" "$t"
r=$(val dev.rpi_throttle.0.raw)
if [ -z "$r" ]; then
	fail "throttle state" "driver not attached"
elif [ $((r)) = 0 ]; then
	pass "power and throttling" "no problem since boot"
else
	warn "power and throttling" \
	    "state $r: under-voltage or throttling, see dev.rpi_throttle.0"
fi
need "real-time clock" "Raspberry Pi RTC"
opt "PMIC sensors" "Raspberry Pi PMIC" "needs a recent EEPROM firmware"
if [ -n "$(unit 'Raspberry Pi fan')" ]; then
	pass fan "level $(val dev.rpi_fan.0.level), $(val dev.rpi_fan.0.rpm) rpm"
else
	info fan "not attached (vendor device tree and dtparam=cooling_fan)"
fi
y=$(date +%Y)
if [ "$y" -ge 2026 ]; then
	pass "date" "$(date)"
else
	warn "date" "$(date): clock is not set"
fi

echo "== Wi-Fi and Bluetooth (off unless configured)"
if kldstat -q -n cywfm.ko; then
	s=$(sed -n 's/.*cywfm[0-9]*: \(stage .*\)/\1/p' "$tmp/dmesg.now" | tail -1)
	case $s in
	"stage net80211"*) pass Wi-Fi "$s" ;;
	*) fail Wi-Fi "stopped at: ${s:-no message}" ;;
	esac
else
	info Wi-Fi "cywfm not loaded"
fi
if grep -q 'compat=brcm,bcm7271-uart' "$tmp/dev"; then
	pass "Bluetooth UART" attached
else
	info "Bluetooth UART" "not attached"
fi
if service rpibt onestatus > "$tmp/bt" 2>&1; then
	pass Bluetooth running
else
	info Bluetooth "not running"
fi

echo "== HDMI audio, camera and GPU (off unless configured)"
if [ "$(val hw.bcm2712_hdmi_audio.enable)" = 1 ]; then
	u=$(unit "Raspberry Pi 5 HDMI")
	if [ -n "$u" ]; then
		pass "HDMI audio" "$u, link clock from $(sed -n \
		    's/^dev\.bcm2712_hdmi_audio\.[0-9]*\.tmds_source: //p' \
		    "$tmp/dev" | tr '\n' ' ')"
	else
		fail "HDMI audio" "$(sed -n \
		    's/.*\(HDMI[01] has no audio, [^(]*\).*/\1/p' \
		    "$tmp/dmesg" | tr '\n' ' ')"
	fi
else
	info "HDMI audio" "off, see hw.bcm2712_hdmi_audio.enable"
fi
u=$(unit "RP1 camera receiver")
if [ -z "$u" ]; then
	info camera "not attached (needs dtoverlay=imx219 or imx519)"
elif ls /dev/video[0-9]* > /dev/null 2>&1; then
	pass camera "$u, $(unit 'Sony IMX[0-9]*')"
else
	fail camera "$u, but the sensor did not answer"
fi
u=$(val dev.v3d.0.state)
case $u in
"") info GPU "v3d not loaded" ;;
ready) pass GPU "powered up, self-test $(val dev.v3d.0.selftest) (-1: not run, 0: passed)" ;;
disabled) info GPU "loaded, but not powered up" ;;
*) fail GPU "$u, see dmesg | grep v3d" ;;
esac
opt "Virtual GIC v2" "Virtual GIC v2" "only with vmm loaded, for bhyve"
opt "HEVC decoder" "BCM2712 HEVC decoder" "off by default, see hw.rpi_hevc.enable"
opt "BCM2712 IOMMU" "BCM2712 IOMMU" "off by default, see hw.bcm2712_iommu.enable"

echo "== Messages that point to a problem"
# Without the always-on GPIOs there is no activity LED.
# The device tree is from Raspberry Pi, not from FreeBSD.
expected='WITNESS option enabled|freebsd,dts-version property'
if [ "$(val hw.bcm2712_gpio.aon)" != 1 ]; then
	expected="$expected|<ACT> failed to map pin"
fi
grep -vE "$expected" "$tmp/dmesg.now" | grep -nEi 'panic|lock order reversal|witness|KASSERT|stray interrupt|interrupt storm|timed? ?out|cannot |failed|uncorrect|SError|trap [0-9]' |
    sort -u -t: -k2 | head -60 > "$tmp/bad"
if [ -s "$tmp/bad" ]; then
	warn "kernel messages" "$(wc -l < "$tmp/bad" | tr -d ' ') suspicious lines, see the report"
else
	pass "kernel messages" "nothing suspicious"
fi

if [ $active = 1 ]; then
	echo "== Active tests"
	# Largest disk of each kind, read only
	for d in $(sysctl -n kern.disks); do
		case $d in mmcsd[0-9]|nda[0-9]|nvd[0-9]|da[0-9]) ;; *) continue ;; esac
		m=$(diskinfo "$d" 2>/dev/null | cut -f3)
		if [ "${m:-0}" = 0 ]; then
			info "read $d" "no medium"
			continue
		fi
		if dd if="/dev/$d" of=/dev/null bs=1m count=256 2> "$tmp/dd"; then
			pass "read $d" "$(tail -1 "$tmp/dd")"
		else
			fail "read $d" "$(head -1 "$tmp/dd")"
		fi
	done
	gw=$(route -n get default 2>/dev/null | sed -n 's/.*gateway: //p')
	if [ -z "$gw" ]; then
		info "ping gateway" "no default route"
	elif ping -q -i 0.05 -c 200 -s 1400 -t 30 "$gw" > "$tmp/ping" 2>&1; then
		l=$(sed -n 's/.*received, //p' "$tmp/ping")
		case $l in
		0.0%*) pass "ping gateway" "$l" ;;
		*) warn "ping gateway" "$l" ;;
		esac
	else
		fail "ping gateway" "no reply"
	fi
fi

# Everything that identifies the board, the network or the owner goes.
host=$(hostname -s | sed 's/[^A-Za-z0-9_-]//g')
domain=$(hostname | sed -n 's/^[^.]*\.//p' | sed -e 's/[^A-Za-z0-9_.-]//g' \
    -e 's/\./\\./g')
clean() {
	sed -E \
	    -e 's,[^ ]+@[^ ]+:/[^ ]*,<builder>,g' \
	    -e 's/([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}/<mac>/g' \
	    -e 's/([0-9]{1,3}\.){3}[0-9]{1,3}/<ipv4>/g' \
	    -e 's/[[:<:]](fe[89ab][0-9a-f]|f[cd][0-9a-f]{2}|[23][0-9a-f]{3}):[0-9a-f:]*:[0-9a-f:]*(%[a-z0-9]+)?/<ipv6>/g' \
	    -e 's,/[^ ]*/src/sys/,sys/,g' \
	    -e 's,/(Users|home)/[^/ ]+,/\1/<user>,g' \
	    -e 's/^([^=]*([Pp]ass(word|phrase|wd)|[Ss]ecret|[Pp]sk)[^=]*=).*/\1<removed>/' \
	    -e 's/(cywfm[0-9]*: join of )".*"/\1<ssid>/' \
	    -e 's,(diskid/[A-Za-z]+-)[^ ]+,\1<serial>,g' \
	    -e 's/(nda[0-9]+: <.*) [^ >]+>/\1 <serial>>/' \
	    -e 's,( s/n ).*( detached),\1<serial>\2,' \
	    -e 's/(= Serial )[0-9]+ [0-9a-f]{16}/\1<serial>/' \
	    -e 's/([[:<:]][Ss]erial([ _-]?[Nn](umber|o))?[:= ]+)[^ ,<>][^ ,>]*/\1<serial>/g' \
	    -e 's/[[:<:]](sernum|serial|board_serial|hostuuid|uuid)=("[^"]*"|[^ ]*)/\1=<removed>/g' \
	    -e 's/(board_serial: ).*/\1<removed>/' \
	    -e 's/ SN [0-9A-Fa-f]+/ SN <serial>/g' \
	    -e 's/(ssid|SSID) ("[^"]*"|[^ ]+)/\1 <ssid>/g' |
	    sed "s/${domain:-no domain}/<domain>/g" |
	    # Not the default name, it is part of the names of the kernels.
	    if [ -n "$host" ] && [ "$host" != rpi5 ]; then
		sed "s/[[:<:]]${host}[[:>:]]/<host>/g"
	    else
		cat
	    fi
}
section() { printf '\n===== %s =====\n' "$1"; }
{
	echo "rpi5-check report, $(date -u +%Y-%m-%dT%H:%MZ)"
	uname -a
	section summary;	cat "$tmp/summary"
	section "suspicious messages"; cat "$tmp/bad"
	section "active options"
	for f in /boot/loader.conf /boot/loader.conf.local \
	    /boot/efi/config.txt /boot/efi/config.user.txt; do
		[ -r $f ] && { echo "-- $f"; grep -v '^[[:space:]]*#' $f; }
	done
	section "console";	sysctl kern.console
	section "Pi sensors"
	sysctl dev.rpi_throttle dev.rpi_pmic dev.rpi_fan dev.rpi_rtc \
	    dev.rp1_adc dev.cpufreq dev.bcm2835_firmware 2>/dev/null
	section "HDMI audio, camera, GPU"
	cat /dev/sndstat 2>/dev/null
	sysctl dev.bcm2712_hdmi_audio dev.rp1_csi dev.v3d dev.rpi_hevc dev.bcm2712_iommu 2>/dev/null
	section interrupts;	vmstat -ia
	section pciconf;	pciconf -lvbce
	section "PCIe links";	grep -E 'link_(speed|width)' "$tmp/dev"
	section usb;		usbconfig list
	section geom;		gpart show; swapinfo; df -h
	section network;	ifconfig -a; grep '^dev\.cgem' "$tmp/dev"
	section Bluetooth;	cat "$tmp/bt"
	section modules;	kldstat
	section "device tree nodes"; cat "$tmp/ofw"
	section devinfo;	cat "$tmp/devinfo"
	section "boot messages"; cat "$tmp/dmesg"
	section "messages now";	tail -200 "$tmp/dmesg.now"
} 2>&1 | clean > "$out" || { echo "cannot write $out" >&2; exit 2; }

echo
echo "PASS $npass  WARN $nwarn  FAIL $nfail  INFO $ninfo"
echo "Report: $out"
[ $nfail = 0 ]
