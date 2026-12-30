#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
#
# reterminal-auto.sh - Auto-backlight and auto-rotation daemon/helper for
# Seeed reTerminal (CM4) consuming `retermsens --watch <ms> --quiet`.
#
# Expected input line format from `retermsens --quiet`:
#   lux=<val|NA> ax_mg=<val|NA> ay_mg=<val|NA> az_mg=<val|NA> orient=<str>

set -u

PROG=${0##*/}

DO_BACKLIGHT=0
DO_ROTATE=0
DRY_RUN=0
USE_STDIN=0
VERBOSE=0

OUTPUT=DSI-1
BACKEND=auto
INTERVAL_MS=500
DEVICE=
RETERMSENS=retermsens

MIN_BRIGHT=10
MAX_BRIGHT=100
LUX_DEBOUNCE=2
DEBOUNCE=3

# Runtime state
CUR_BAND=
CUR_BRIGHT=
PENDING_BAND=
PENDING_BAND_COUNT=0
CUR_ORIENT=
PENDING_ORIENT=
PENDING_COUNT=0
CHILD_PID=
FIFO_DIR=
STOP=0

usage() {
	cat <<EOF
usage: $PROG [options]

Consume 'retermsens --watch <ms> --quiet' to drive auto-backlight and/or
auto-rotation on Seeed reTerminal.

At least one of -b/--backlight or -r/--rotate must be enabled.

Options:
  -b, --backlight         Enable auto-backlight via backlight(8)
  -r, --rotate            Enable auto-rotation via wlr-randr or xrandr
  -o, --output <name>     Display output name for rotation (default: $OUTPUT)
  -B, --backend <name>    Rotation backend: auto, wlr-randr, xrandr (default: $BACKEND)
  -i, --interval <ms>     Sensor poll interval in ms, >= 50 (default: $INTERVAL_MS)
  -d, --device <path>     I2C device path passed to retermsens -d
      --retermsens <bin>  Path to retermsens binary (default: $RETERMSENS)
      --min-bright <pct>  Minimum backlight percent, 1..100 (default: $MIN_BRIGHT)
      --max-bright <pct>  Maximum backlight percent, 1..100 (default: $MAX_BRIGHT)
      --lux-debounce <n>  Consecutive samples before changing lux band, >= 1 (default: $LUX_DEBOUNCE)
      --debounce <n>      Consecutive samples before rotating, >= 1 (default: $DEBOUNCE)
      --stdin             Read sensor lines from stdin instead of retermsens
  -n, --dry-run           Print actions without executing backlight/randr commands
  -v, --verbose           Log parsed samples and state transitions to stderr
  -h, --help              Show this help and exit

Lux bands (with hysteresis deadband to prevent flicker):
  Band 0: < 5 lux       -> 10%   (up >= 6)
  Band 1: 5..24 lux     -> 25%   (down <= 3,   up >= 30)
  Band 2: 25..99 lux    -> 45%   (down <= 20,  up >= 120)
  Band 3: 100..299 lux  -> 65%   (down <= 80,  up >= 360)
  Band 4: 300..999 lux  -> 85%   (down <= 240, up >= 1200)
  Band 5: >= 1000 lux   -> 100%  (down <= 800)

Orientation mapping (flat-up, flat-down, and unknown are ignored):
  portrait           -> wlr-randr: normal  | xrandr: normal
  portrait-inverted  -> wlr-randr: 180     | xrandr: inverted
  landscape          -> wlr-randr: 90      | xrandr: left
  landscape-inverted -> wlr-randr: 270     | xrandr: right
EOF
}

die() {
	printf '%s: %s\n' "$PROG" "$*" >&2
	exit 1
}

log() {
	[ "$VERBOSE" -eq 1 ] && printf '%s: %s\n' "$PROG" "$*" >&2 || true
	return 0
}

is_uint() {
	case $1 in
	''|*[!0-9]*) return 1 ;;
	*) return 0 ;;
	esac
}

require_arg() {
	if [ "$#" -lt 2 ]; then
		die "option $1 requires an argument"
	fi
}

cleanup() {
	if [ -n "$CHILD_PID" ]; then
		kill "$CHILD_PID" 2>/dev/null || true
		wait "$CHILD_PID" 2>/dev/null || true
		CHILD_PID=
	fi
	if [ -n "$FIFO_DIR" ] && [ -d "$FIFO_DIR" ]; then
		rm -rf "$FIFO_DIR"
		FIFO_DIR=
	fi
}

on_signal() {
	trap '' INT TERM HUP PIPE
	STOP=1
	log "signal received, shutting down" || true
	cleanup
	exit 0
}

resolve_rot_backend() {
	case $BACKEND in
	wlr-randr|xrandr)
		if [ "$DRY_RUN" -eq 0 ] && ! command -v "$BACKEND" >/dev/null 2>&1; then
			die "rotation backend '$BACKEND' not found in PATH"
		fi
		ROT_BACKEND=$BACKEND
		;;
	auto)
		if [ -n "${WAYLAND_DISPLAY:-}" ] && command -v wlr-randr >/dev/null 2>&1; then
			ROT_BACKEND=wlr-randr
		elif [ -n "${DISPLAY:-}" ] && command -v xrandr >/dev/null 2>&1; then
			ROT_BACKEND=xrandr
		elif command -v wlr-randr >/dev/null 2>&1; then
			ROT_BACKEND=wlr-randr
		elif command -v xrandr >/dev/null 2>&1; then
			ROT_BACKEND=xrandr
		elif [ "$DRY_RUN" -eq 1 ]; then
			ROT_BACKEND=wlr-randr
		else
			die "no rotation backend found (install wlr-randr or xrandr)"
		fi
		;;
	*)
		die "invalid backend: $BACKEND (expected auto, wlr-randr, or xrandr)"
		;;
	esac
}

band_to_bright() {
	case $1 in
	0) echo 10 ;;
	1) echo 25 ;;
	2) echo 45 ;;
	3) echo 65 ;;
	4) echo 85 ;;
	5) echo 100 ;;
	*) echo 65 ;;
	esac
}

clamp_bright() {
	val=$1
	if [ "$val" -lt "$MIN_BRIGHT" ]; then
		val=$MIN_BRIGHT
	fi
	if [ "$val" -gt "$MAX_BRIGHT" ]; then
		val=$MAX_BRIGHT
	fi
	echo "$val"
}

# Initial band selection without hysteresis.
lux_to_band_initial() {
	lux=$1
	if [ "$lux" -lt 5 ]; then
		echo 0
	elif [ "$lux" -lt 25 ]; then
		echo 1
	elif [ "$lux" -lt 100 ]; then
		echo 2
	elif [ "$lux" -lt 300 ]; then
		echo 3
	elif [ "$lux" -lt 1000 ]; then
		echo 4
	else
		echo 5
	fi
}

# Apply lux band hysteresis relative to the current band.
lux_to_band_hyst() {
	lux=$1
	band=$2

	if [ -z "$band" ]; then
		lux_to_band_initial "$lux"
		return
	fi

	# Step up if above the upper hysteresis threshold(s).
	while :; do
		case $band in
		0) [ "$lux" -ge 6 ] && band=1 || break ;;
		1) [ "$lux" -ge 30 ] && band=2 || break ;;
		2) [ "$lux" -ge 120 ] && band=3 || break ;;
		3) [ "$lux" -ge 360 ] && band=4 || break ;;
		4) [ "$lux" -ge 1200 ] && band=5 || break ;;
		*) break ;;
		esac
	done

	# Step down if below the lower hysteresis threshold(s).
	while :; do
		case $band in
		5) [ "$lux" -le 800 ] && band=4 || break ;;
		4) [ "$lux" -le 240 ] && band=3 || break ;;
		3) [ "$lux" -le 80 ] && band=2 || break ;;
		2) [ "$lux" -le 20 ] && band=1 || break ;;
		1) [ "$lux" -le 3 ] && band=0 || break ;;
		*) break ;;
		esac
	done

	echo "$band"
}

apply_backlight() {
	pct=$1
	if [ "$DRY_RUN" -eq 1 ]; then
		printf '[dry-run] backlight %s\n' "$pct" || true
	else
		log "running: backlight $pct"
		if ! backlight "$pct"; then
			printf '%s: backlight %s failed\n' "$PROG" "$pct" >&2 || true
		fi
	fi
}

handle_lux() {
	raw=$1
	# Strip decimal part; ignore NA or non-numeric readings.
	lux_int=${raw%%.*}
	if ! is_uint "$lux_int"; then
		log "ignoring non-numeric lux=$raw"
		return
	fi

	new_band=$(lux_to_band_hyst "$lux_int" "$CUR_BAND")
	if [ "$new_band" = "$CUR_BAND" ]; then
		PENDING_BAND=
		PENDING_BAND_COUNT=0
		log "lux=$raw (band=$CUR_BAND unchanged)"
		return
	fi

	# Apply the first valid reading immediately; debounce later transitions.
	if [ -n "$CUR_BAND" ]; then
		if [ "$new_band" = "$PENDING_BAND" ]; then
			PENDING_BAND_COUNT=$((PENDING_BAND_COUNT + 1))
		else
			PENDING_BAND=$new_band
			PENDING_BAND_COUNT=1
		fi

		log "lux=$raw -> band=$new_band (pending $PENDING_BAND_COUNT/$LUX_DEBOUNCE)"
		if [ "$PENDING_BAND_COUNT" -lt "$LUX_DEBOUNCE" ]; then
			return
		fi
	fi

	PENDING_BAND=
	PENDING_BAND_COUNT=0
	CUR_BAND=$new_band
	target=$(band_to_bright "$new_band")
	pct=$(clamp_bright "$target")

	if [ "$pct" = "$CUR_BRIGHT" ]; then
		log "lux=$raw -> band=$new_band (clamped brightness=$pct% unchanged)"
		return
	fi

	CUR_BRIGHT=$pct
	apply_backlight "$pct"
}

apply_rotation() {
	orient=$1
	# Note: physical mounting of the 5" 720x1280 panel and LIS3xx axes
	# determines whether landscape maps to 90/left or 270/right.
	case $ROT_BACKEND in
	wlr-randr)
		case $orient in
		portrait)           arg=normal ;;
		portrait-inverted)  arg=180 ;;
		landscape)          arg=90 ;;
		landscape-inverted) arg=270 ;;
		*) return ;;
		esac
		if [ "$DRY_RUN" -eq 1 ]; then
			printf '[dry-run] wlr-randr --output %s --transform %s\n' "$OUTPUT" "$arg" || true
		else
			log "running: wlr-randr --output $OUTPUT --transform $arg"
			if ! wlr-randr --output "$OUTPUT" --transform "$arg"; then
				printf '%s: wlr-randr failed for %s\n' "$PROG" "$orient" >&2 || true
			fi
		fi
		;;
	xrandr)
		case $orient in
		portrait)           arg=normal ;;
		portrait-inverted)  arg=inverted ;;
		landscape)          arg=left ;;
		landscape-inverted) arg=right ;;
		*) return ;;
		esac
		if [ "$DRY_RUN" -eq 1 ]; then
			printf '[dry-run] xrandr --output %s --rotate %s\n' "$OUTPUT" "$arg" || true
		else
			log "running: xrandr --output $OUTPUT --rotate $arg"
			if ! xrandr --output "$OUTPUT" --rotate "$arg"; then
				printf '%s: xrandr failed for %s\n' "$PROG" "$orient" >&2 || true
			fi
		fi
		;;
	esac
}

handle_orient() {
	orient=$1
	case $orient in
	portrait|portrait-inverted|landscape|landscape-inverted)
		;;
	*)
		# flat-up, flat-down, unknown: hold current orientation and reset debounce.
		log "ignoring orient=$orient"
		PENDING_ORIENT=
		PENDING_COUNT=0
		return
		;;
	esac

	if [ "$orient" = "$CUR_ORIENT" ]; then
		PENDING_ORIENT=
		PENDING_COUNT=0
		log "orient=$orient (unchanged)"
		return
	fi

	if [ "$orient" = "$PENDING_ORIENT" ]; then
		PENDING_COUNT=$((PENDING_COUNT + 1))
	else
		PENDING_ORIENT=$orient
		PENDING_COUNT=1
	fi

	log "orient=$orient (pending $PENDING_COUNT/$DEBOUNCE)"
	if [ "$PENDING_COUNT" -ge "$DEBOUNCE" ]; then
		CUR_ORIENT=$orient
		PENDING_ORIENT=
		PENDING_COUNT=0
		apply_rotation "$orient"
	fi
}

process_line() {
	line=$1
	lux_val=
	orient_val=

	for tok in $line; do
		case $tok in
		lux=*)    lux_val=${tok#lux=} ;;
		orient=*) orient_val=${tok#orient=} ;;
		esac
	done

	if [ "$DO_BACKLIGHT" -eq 1 ] && [ -n "$lux_val" ]; then
		handle_lux "$lux_val"
	fi
	if [ "$DO_ROTATE" -eq 1 ] && [ -n "$orient_val" ]; then
		handle_orient "$orient_val"
	fi
}

# Parse command-line arguments.
while [ "$#" -gt 0 ]; do
	case $1 in
	-b|--backlight)
		DO_BACKLIGHT=1
		shift
		;;
	-r|--rotate)
		DO_ROTATE=1
		shift
		;;
	-o|--output)
		require_arg "$@"
		OUTPUT=$2
		shift 2
		;;
	--output=*)
		OUTPUT=${1#*=}
		shift
		;;
	-B|--backend)
		require_arg "$@"
		BACKEND=$2
		shift 2
		;;
	--backend=*)
		BACKEND=${1#*=}
		shift
		;;
	-i|--interval)
		require_arg "$@"
		INTERVAL_MS=$2
		shift 2
		;;
	--interval=*)
		INTERVAL_MS=${1#*=}
		shift
		;;
	-d|--device)
		require_arg "$@"
		DEVICE=$2
		shift 2
		;;
	--device=*)
		DEVICE=${1#*=}
		shift
		;;
	--retermsens)
		require_arg "$@"
		RETERMSENS=$2
		shift 2
		;;
	--retermsens=*)
		RETERMSENS=${1#*=}
		shift
		;;
	--min-bright)
		require_arg "$@"
		MIN_BRIGHT=$2
		shift 2
		;;
	--min-bright=*)
		MIN_BRIGHT=${1#*=}
		shift
		;;
	--max-bright)
		require_arg "$@"
		MAX_BRIGHT=$2
		shift 2
		;;
	--max-bright=*)
		MAX_BRIGHT=${1#*=}
		shift
		;;
	--lux-debounce)
		require_arg "$@"
		LUX_DEBOUNCE=$2
		shift 2
		;;
	--lux-debounce=*)
		LUX_DEBOUNCE=${1#*=}
		shift
		;;
	--debounce)
		require_arg "$@"
		DEBOUNCE=$2
		shift 2
		;;
	--debounce=*)
		DEBOUNCE=${1#*=}
		shift
		;;
	--stdin)
		USE_STDIN=1
		shift
		;;
	-n|--dry-run)
		DRY_RUN=1
		shift
		;;
	-v|--verbose)
		VERBOSE=1
		shift
		;;
	-h|--help)
		usage
		exit 0
		;;
	--)
		shift
		if [ "$#" -gt 0 ]; then
			die "unexpected argument: $1"
		fi
		;;
	-*)
		die "unknown option: $1 (try --help)"
		;;
	*)
		die "unexpected argument: $1 (try --help)"
		;;
	esac
done

# Validate arguments.
if [ "$DO_BACKLIGHT" -eq 0 ] && [ "$DO_ROTATE" -eq 0 ]; then
	die "nothing to do: specify -b/--backlight and/or -r/--rotate (try --help)"
fi

is_uint "$INTERVAL_MS" && [ "$INTERVAL_MS" -ge 50 ] ||
	die "invalid interval '$INTERVAL_MS' (must be integer >= 50)"
is_uint "$MIN_BRIGHT" && [ "$MIN_BRIGHT" -ge 1 ] && [ "$MIN_BRIGHT" -le 100 ] ||
	die "invalid min-bright '$MIN_BRIGHT' (must be 1..100)"
is_uint "$MAX_BRIGHT" && [ "$MAX_BRIGHT" -ge 1 ] && [ "$MAX_BRIGHT" -le 100 ] ||
	die "invalid max-bright '$MAX_BRIGHT' (must be 1..100)"
[ "$MIN_BRIGHT" -le "$MAX_BRIGHT" ] ||
	die "min-bright ($MIN_BRIGHT) must be <= max-bright ($MAX_BRIGHT)"
is_uint "$LUX_DEBOUNCE" && [ "$LUX_DEBOUNCE" -ge 1 ] ||
	die "invalid lux-debounce '$LUX_DEBOUNCE' (must be integer >= 1)"
is_uint "$DEBOUNCE" && [ "$DEBOUNCE" -ge 1 ] ||
	die "invalid debounce '$DEBOUNCE' (must be integer >= 1)"

ROT_BACKEND=
if [ "$DO_ROTATE" -eq 1 ]; then
	[ -n "$OUTPUT" ] || die "output name must not be empty"
	resolve_rot_backend
fi

if [ "$DO_BACKLIGHT" -eq 1 ] && [ "$DRY_RUN" -eq 0 ]; then
	command -v backlight >/dev/null 2>&1 || die "backlight(8) not found in PATH"
fi

if [ "$USE_STDIN" -eq 0 ] && ! command -v "$RETERMSENS" >/dev/null 2>&1; then
	die "$RETERMSENS not found in PATH"
fi

trap on_signal INT TERM HUP PIPE
trap cleanup EXIT

rc=0
if [ "$USE_STDIN" -eq 1 ]; then
	while [ "$STOP" -eq 0 ] && IFS= read -r line; do
		process_line "$line"
	done
else
	FIFO_DIR=$(mktemp -d "${TMPDIR:-/tmp}/reterminal-auto.XXXXXX") ||
		die "mktemp failed"
	FIFO="$FIFO_DIR/in"
	mkfifo "$FIFO" || die "mkfifo failed"

	if [ -n "$DEVICE" ]; then
		"$RETERMSENS" -d "$DEVICE" --watch "$INTERVAL_MS" --quiet >"$FIFO" &
	else
		"$RETERMSENS" --watch "$INTERVAL_MS" --quiet >"$FIFO" &
	fi
	CHILD_PID=$!

	while [ "$STOP" -eq 0 ] && IFS= read -r line; do
		process_line "$line"
	done <"$FIFO"

	if [ "$STOP" -eq 0 ]; then
		wait "$CHILD_PID" || rc=$?
		CHILD_PID=
	fi
	cleanup
fi

exit "$rc"
