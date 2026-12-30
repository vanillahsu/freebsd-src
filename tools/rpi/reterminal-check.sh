#!/bin/sh
# reterminal-check.sh -- read-only Phase 0 check for Seeed reTerminal (CM4).
#
# usage: sh reterminal-check.sh [path/to/retermsens]
#
# Strictly read-only: never writes I2C registers or modifies system state.
# Exit status: 0 on completion, 2 on usage or non-FreeBSD environment.

PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin
export PATH
LC_ALL=C
export LC_ALL

if [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
	echo "usage: $0 [path/to/retermsens]" >&2
	exit 0
fi

retermsens_bin=
if [ $# -ge 1 ]; then
	retermsens_bin=$1
elif command -v retermsens >/dev/null 2>&1; then
	retermsens_bin=$(command -v retermsens)
fi

if [ "$(uname -s)" != "FreeBSD" ]; then
	echo "$0: this must run on FreeBSD on the Seeed reTerminal (CM4)" >&2
	exit 2
fi

section() {
	printf '\n== %s ==\n' "$1"
}

val() {
	sysctl -n "$1" 2>/dev/null
}

show_sysctl_if_present() {
	key=$1
	if sysctl "$key" >/dev/null 2>&1; then
		sysctl "$key"
	fi
}

section "System (uname)"
uname -a
printf 'kernel: %s %s %s\n' "$(uname -K)" "$(uname -i)" "$(uname -r)"

section "Boot and DTB"
model=$(val hw.fdt.model)
if [ -n "$model" ]; then
	printf 'hw.fdt.model: %s\n' "$model"
else
	echo "hw.fdt.model: (not set)"
fi
for f in /boot/efi/config.txt /boot/efi/config.user.txt; do
	if [ -r "$f" ]; then
		printf -- '-- %s (reterminal / i2c / dt lines) --\n' "$f"
		grep -E '^(dtoverlay|dtparam|enable_uart|otg_mode)' "$f" || true
	fi
done
if command -v ofwdump >/dev/null 2>&1; then
	for path in /chosen /soc/i2c@7e804000 /soc/i2c@7e205600; do
		if ofwdump -P status "$path" >/dev/null 2>&1 || \
		    ofwdump -P compatible "$path" >/dev/null 2>&1; then
			printf -- '-- ofwdump %s --\n' "$path"
			ofwdump -P compatible "$path" 2>/dev/null || echo "compatible: (absent)"
			ofwdump -P status "$path" 2>/dev/null || echo "status: (absent)"
		else
			printf -- '-- ofwdump %s: absent --\n' "$path"
		fi
	done
else
	echo "ofwdump: not available"
fi

section "I2C device nodes"
for dev in /dev/iic1 /dev/iic3; do
	if [ -e "$dev" ]; then
		ls -l "$dev"
	else
		printf '%s: absent\n' "$dev"
	fi
done

section "Kernel modules"
for mod in nxprtc mcp23008 tca64xx ltr303 lis3dh reterm_stm32 gt911; do
	if kldstat -q -n "${mod}.ko" 2>/dev/null || kldstat -q -n "$mod" 2>/dev/null; then
		printf '%-14s loaded\n' "$mod"
	else
		printf '%-14s not loaded\n' "$mod"
	fi
done

section "Opt-in tunables (if present)"
found_tunable=0
for t in hw.ltr303.enable hw.lis3dh.enable hw.reterm_stm32.enable hw.gt911.enable; do
	if sysctl "$t" >/dev/null 2>&1; then
		sysctl "$t"
		found_tunable=1
	fi
done
[ "$found_tunable" = 1 ] || echo "(none set / exported)"

section "Driver sysctl state (if present)"
found_drv=0
for d in dev.nxprtc dev.mcp23008 dev.tca64xx dev.ltr303 dev.lis3dh \
    dev.reterm_stm32 dev.gt911; do
	if sysctl "$d" >/dev/null 2>&1; then
		sysctl "$d"
		found_drv=1
	fi
done
[ "$found_drv" = 1 ] || echo "(no reTerminal driver sysctls present)"

section "GPIO (gpioctl -l)"
if command -v gpioctl >/dev/null 2>&1; then
	gpioctl -l 2>&1 || echo "gpioctl -l failed (need root or gpio device?)"
else
	echo "gpioctl: not available"
fi

section "RTC and date"
date
date -u
show_sysctl_if_present kern.timecounter.hardware
show_sysctl_if_present machdep.rtc_save_period
show_sysctl_if_present dev.nxprtc.0.%desc
if [ -r /var/run/dmesg.boot ]; then
	grep -iE 'nxprtc|pcf8563|rtc' /var/run/dmesg.boot | tail -10 || true
else
	dmesg 2>/dev/null | grep -iE 'nxprtc|pcf8563|rtc' | tail -10 || true
fi

section "retermsens --scan (read-only)"
if [ -n "$retermsens_bin" ]; then
	if [ -x "$retermsens_bin" ]; then
		if [ -e /dev/iic1 ]; then
			"$retermsens_bin" --scan || true
		else
			echo "/dev/iic1 not present; skipping retermsens --scan"
		fi
	else
		printf '%s: not executable\n' "$retermsens_bin"
	fi
else
	echo "retermsens not found in PATH (pass path as first argument)"
fi

exit 0
