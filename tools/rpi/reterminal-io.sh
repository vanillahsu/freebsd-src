#!/bin/sh
# Helper around FreeBSD gpioctl(8) for the Seeed Studio reTerminal's 8-bit
# I2C GPIO expander (mcp23008 or nxp,pca9554 via tca64xx).
#
# WARNING: Default pin numbers below are placeholders. Verify against your
# board schematic / hardware revision before driving outputs on hardware.
#
# Environment variables:
#   GPIO_DEV     Override gpioc device path (same as -f /dev/gpiocN)
#   PIN_KEY_F1   Button F1 pin       (default: 0)  [verify against schematic]
#   PIN_KEY_F2   Button F2 pin       (default: 1)  [verify against schematic]
#   PIN_KEY_F3   Button F3 pin       (default: 2)  [verify against schematic]
#   PIN_KEY_O    Button O pin        (default: 3)  [verify against schematic]
#   PIN_LED_STA  Status LED pin      (default: 4)  [verify against schematic]
#   PIN_LED_USR  User LED pin        (default: 5)  [verify against schematic]
#   PIN_BUZZER   Buzzer output pin   (default: 6)  [verify against schematic]
#
# Usage:
#   reterminal-io.sh [-f /dev/gpiocN] [-n|--dry-run] <command> [args...]
#
# Commands:
#   status                      Show current state of all configured pins
#   keys                        Read F1, F2, F3, and O button pin levels
#   led <sta|usr> <on|off|toggle>
#                               Configure LED pin as OUT and set/toggle it
#   buzzer <on|off|beep [ms]>   Control buzzer pin (default beep: 100 ms)
#   list                        List pins via gpioctl -lv

set -eu

PIN_KEY_F1=${PIN_KEY_F1:-0}
PIN_KEY_F2=${PIN_KEY_F2:-1}
PIN_KEY_F3=${PIN_KEY_F3:-2}
PIN_KEY_O=${PIN_KEY_O:-3}
PIN_LED_STA=${PIN_LED_STA:-4}
PIN_LED_USR=${PIN_LED_USR:-5}
PIN_BUZZER=${PIN_BUZZER:-6}

GPIO_DEV=${GPIO_DEV:-}
DRY_RUN=0

usage() {
	cat <<EOF
Usage: $(basename "$0") [-f /dev/gpiocN] [-n|--dry-run] <command> [args...]

Options:
  -f <dev>        GPIO controller device (e.g. /dev/gpioc1)
  -n, --dry-run   Print gpioctl commands without touching hardware
  -h, --help      Show this help text

Commands:
  status                        Show state of all configured pins
  keys                          Read F1, F2, F3, O button pin levels
  led <sta|usr> <on|off|toggle> Control STA or USR LED output
  buzzer <on|off|beep [ms]>     Control buzzer output (default beep: 100 ms)
  list                          List pins using gpioctl -lv

Pin environment variables (verify against board schematic / revision):
  PIN_KEY_F1=$PIN_KEY_F1  PIN_KEY_F2=$PIN_KEY_F2  PIN_KEY_F3=$PIN_KEY_F3  PIN_KEY_O=$PIN_KEY_O
  PIN_LED_STA=$PIN_LED_STA  PIN_LED_USR=$PIN_LED_USR  PIN_BUZZER=$PIN_BUZZER
EOF
}

die() {
	printf '%s: %s\n' "$(basename "$0")" "$*" >&2
	exit 1
}

is_uint() {
	case $1 in
	''|*[!0-9]*) return 1 ;;
	*) return 0 ;;
	esac
}

validate_pins() {
	for _name in PIN_KEY_F1 PIN_KEY_F2 PIN_KEY_F3 PIN_KEY_O \
	    PIN_LED_STA PIN_LED_USR PIN_BUZZER; do
		eval "_val=\$$_name"
		is_uint "$_val" || die "invalid pin number for $_name: '$_val'"
	done
}

ms_to_sec() {
	_ms=$1
	printf '%d.%03d' $((_ms / 1000)) $((_ms % 1000))
}

detect_dev() {
	if [ -n "$GPIO_DEV" ]; then
		return 0
	fi

	# Walk gpiocN -> gpiobusM -> gpioX and match expander pnpinfo or desc.
	for _d in /dev/gpioc[0-9]*; do
		[ -e "$_d" ] || continue
		_n=${_d#/dev/gpioc}
		_bus=$(sysctl -n "dev.gpioc.$_n.%parent" 2>/dev/null || true)
		case $_bus in
		gpiobus[0-9]*) ;;
		*) continue ;;
		esac
		_bus_n=${_bus#gpiobus}
		_ctrl=$(sysctl -n "dev.gpiobus.$_bus_n.%parent" 2>/dev/null || true)
		case $_ctrl in
		gpio[0-9]*) ;;
		*) continue ;;
		esac
		_ctrl_n=${_ctrl#gpio}
		_pnp=$(sysctl -n "dev.gpio.$_ctrl_n.%pnpinfo" 2>/dev/null || true)
		_desc=$(sysctl -n "dev.gpio.$_ctrl_n.%desc" 2>/dev/null || true)
		case "$_pnp $_desc" in
		*microchip,mcp23008*|*nxp,pca9554*|*MCP23008*|*PCA9554*)
			GPIO_DEV=$_d
			return 0
			;;
		esac
	done

	if [ "$DRY_RUN" -eq 1 ]; then
		GPIO_DEV=/dev/gpiocX
		printf '%s: warning: no mcp23008/tca64xx gpioc found; using %s for dry-run\n' \
		    "$(basename "$0")" "$GPIO_DEV" >&2
		return 0
	fi

	die "could not auto-detect mcp23008/tca64xx gpioc device; specify -f /dev/gpiocN"
}

run_gpioctl() {
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '+ gpioctl -f %s' "$GPIO_DEV"
		for _arg in "$@"; do
			printf ' %s' "$_arg"
		done
		printf '\n'
		return 0
	fi
	gpioctl -f "$GPIO_DEV" "$@"
}

read_pin() {
	_label=$1
	_pin=$2
	if [ "$DRY_RUN" -eq 1 ]; then
		run_gpioctl "$_pin"
		return 0
	fi
	_val=$(gpioctl -f "$GPIO_DEV" "$_pin")
	printf '%-10s (pin %s): %s\n' "$_label" "$_pin" "$_val"
}

cmd_status() {
	printf 'Device: %s\n' "$GPIO_DEV"
	read_pin "KEY_F1"  "$PIN_KEY_F1"
	read_pin "KEY_F2"  "$PIN_KEY_F2"
	read_pin "KEY_F3"  "$PIN_KEY_F3"
	read_pin "KEY_O"   "$PIN_KEY_O"
	read_pin "LED_STA" "$PIN_LED_STA"
	read_pin "LED_USR" "$PIN_LED_USR"
	read_pin "BUZZER"  "$PIN_BUZZER"
}

cmd_keys() {
	read_pin "KEY_F1" "$PIN_KEY_F1"
	read_pin "KEY_F2" "$PIN_KEY_F2"
	read_pin "KEY_F3" "$PIN_KEY_F3"
	read_pin "KEY_O"  "$PIN_KEY_O"
}

cmd_led() {
	[ $# -eq 2 ] || die "usage: led <sta|usr> <on|off|toggle>"
	_which=$1
	_action=$2
	case $_which in
	sta|STA) _pin=$PIN_LED_STA ;;
	usr|USR) _pin=$PIN_LED_USR ;;
	*) die "unknown led '$_which' (expected sta or usr)" ;;
	esac
	case $_action in
	on)
		run_gpioctl -c "$_pin" OUT
		run_gpioctl "$_pin" 1
		;;
	off)
		run_gpioctl -c "$_pin" OUT
		run_gpioctl "$_pin" 0
		;;
	toggle)
		run_gpioctl -c "$_pin" OUT
		run_gpioctl -t "$_pin"
		;;
	*)
		die "unknown led action '$_action' (expected on, off, or toggle)"
		;;
	esac
}

cmd_buzzer() {
	[ $# -ge 1 ] || die "usage: buzzer <on|off|beep [ms]>"
	_action=$1
	shift
	case $_action in
	on)
		[ $# -eq 0 ] || die "usage: buzzer on"
		run_gpioctl -c "$PIN_BUZZER" OUT
		run_gpioctl "$PIN_BUZZER" 1
		;;
	off)
		[ $# -eq 0 ] || die "usage: buzzer off"
		run_gpioctl -c "$PIN_BUZZER" OUT
		run_gpioctl "$PIN_BUZZER" 0
		;;
	beep)
		_ms=${1:-100}
		[ $# -le 1 ] || die "usage: buzzer beep [ms]"
		is_uint "$_ms" && [ "$_ms" -gt 0 ] || \
		    die "invalid beep duration (ms): '$_ms'"
		_sec=$(ms_to_sec "$_ms")
		run_gpioctl -c "$PIN_BUZZER" OUT
		run_gpioctl "$PIN_BUZZER" 1
		if [ "$DRY_RUN" -eq 1 ]; then
			printf '+ sleep %s\n' "$_sec"
		else
			sleep "$_sec"
		fi
		run_gpioctl "$PIN_BUZZER" 0
		;;
	*)
		die "unknown buzzer action '$_action' (expected on, off, or beep)"
		;;
	esac
}

cmd_list() {
	[ $# -eq 0 ] || die "usage: list"
	run_gpioctl -lv
}

# Parse options
while [ $# -gt 0 ]; do
	case $1 in
	-f)
		[ $# -ge 2 ] || die "-f requires a device argument"
		GPIO_DEV=$2
		shift 2
		;;
	-f?*)
		GPIO_DEV=${1#-f}
		shift
		;;
	-n|--dry-run)
		DRY_RUN=1
		shift
		;;
	-h|--help)
		usage
		exit 0
		;;
	--)
		shift
		break
		;;
	-*)
		die "unknown option: $1"
		;;
	*)
		break
		;;
	esac
done

[ $# -ge 1 ] || { usage >&2; exit 1; }
CMD=$1
shift

validate_pins
detect_dev

if [ "$DRY_RUN" -eq 0 ] && ! command -v gpioctl >/dev/null 2>&1; then
	die "gpioctl not found in PATH (use --dry-run to preview commands)"
fi

case $CMD in
status) [ $# -eq 0 ] || die "usage: status"; cmd_status ;;
keys)   [ $# -eq 0 ] || die "usage: keys"; cmd_keys ;;
led)    cmd_led "$@" ;;
buzzer) cmd_buzzer "$@" ;;
list)   cmd_list "$@" ;;
*)      die "unknown command: $CMD (try --help)" ;;
esac
