#!/bin/sh
# Temperature of the Raspberry Pi 5 while the GPU works for a long time.
#
# usage: sh rpi5-gpu-temp.sh        run as root, takes about 30 minutes
#
#   idle     1 minute without work
#   shader   8 minutes of long shaders, the CPUs have little to do
#   copy     8 minutes of texture copies, which use the memory
#   all     10 minutes of both, with work on all CPUs
#   cool     3 minutes without work
#
# Needs the OpenGL ES in /usr/local/rpi5-gpu.  Loads v3d if it is not loaded,
# and unloads it again.  Draws nothing on the screen.
# Stops at LIMIT degrees C (default 85).  Ctrl-C stops the test as well.  It
# goes on when the ssh connection ends.
# Every line is in the log, on the disk: LOG, default /var/tmp/rpi5-gpu-temp.log
#
# Exit status: 0 passed, 1 failed or stopped, 2 could not start.

MIN=${MIN:-60}		# seconds in a "minute", less for a test of this script
STEP=${STEP:-10}	# seconds between two lines
LIMIT=${LIMIT:-85}
LOG=${LOG:-/var/tmp/rpi5-gpu-temp.log}
GPU=${GPU:-/usr/local/rpi5-gpu}
RC=${RC:-/usr/local/etc/rc.d/rpi5_gpu}

out=$LOG.gpubench
bench= hogs= loaded= oldboost= fails=0 phase=idle elapsed=0 seen=0

# "-" if there is no value: sysctl(8) also succeeds when a driver has an error
val() { v=$(sysctl -n "$1" 2> /dev/null); echo "${v:--}"; }
mhz() { case $1 in ''|*[!0-9]*) echo - ;; *) echo $(($1 / 1000000)) ;; esac; }
say() { echo "$*" >> "$LOG"; fsync "$LOG"; echo "$*" 2> /dev/null; }
bad() { say "FAIL  $*"; fails=$((fails + 1)); }

stop_load() {
	[ -z "$bench$hogs" ] || kill $bench $hogs 2> /dev/null
	[ -z "$bench$hogs" ] || wait $bench $hogs 2> /dev/null
	bench= hogs=
}
cleanup() {
	trap '' INT TERM
	stop_load
	[ -z "$oldboost" ] || sysctl hw.v3d.boost="$oldboost" > /dev/null
	[ -z "$loaded" ] || "$RC" onestop
}
interrupted() { say "stopped by the user"; exit 1; }

# The temperature in 0.1 degrees, empty if there is none
temp() {
	val dev.cpu.0.temperature | sed -n 's/^\([0-9]*\)\.\([0-9]\).*C$/\1\2/p'
}

# One line of numbers.  Returns 1 when the test has to stop.
sample() {
	t=$(temp)
	jobs=$(val dev.v3d.0.jobs)
	raw=$(val dev.rpi_throttle.0.raw)
	case $jobs$lastjobs in
	''|*[!0-9]*) rate=- ;;
	*) rate=$(((jobs - lastjobs) / STEP)) ;;
	esac
	lastjobs=$jobs
	# What is the case now, the upper half is what occurred since the boot
	[ "$raw" = - ] || seen=$((seen | (raw & 0xffff)))
	say "$(printf '%-7s %5s %5s %4s %5s %5s %5s %6s %6s  %s' "$phase" \
	    "$elapsed" "${t:+${t%?}.${t#"${t%?}"}}" "$(val dev.rpi_fan.0.level)" \
	    "$(val dev.rpi_fan.0.rpm)" \
	    "$(mhz "$(val dev.rpi_throttle.0.clock.v3d)")" \
	    "$(mhz "$(val dev.rpi_throttle.0.clock.arm)")" \
	    "$(val dev.rpi_pmic.0.power)" "$rate" "$raw")"
	if [ -z "$t" ]; then
		bad "the temperature cannot be read"
		return 1
	fi
	if [ "$t" -ge $((LIMIT * 10)) ]; then
		bad "$LIMIT degrees reached, the test stops"
		return 1
	fi
	return 0
}
pause() { sleep "$STEP"; elapsed=$((elapsed + STEP)); }
quiet() {	# phase minutes
	phase=$1; end=$((elapsed + $2 * MIN))
	lastjobs=$(val dev.v3d.0.jobs)
	while [ $elapsed -lt $end ]; do
		pause
		sample || return 1
	done
}
# gpubench draws with the shader first and copies then, each for this time
draw() {	# phase-of-shader phase-of-copy minutes-for-each
	phase=$1; end=$((elapsed + $3 * MIN * 2 + MIN * 2))
	lastjobs=$(val dev.v3d.0.jobs)
	: > "$out"
	LD_LIBRARY_PATH=$GPU/lib GBM_BACKENDS_PATH=$GPU/lib/gbm \
	    MESA_SHADER_CACHE_DISABLE=true \
	    "$GPU/gpubench" -r "${WORD-V3D}" -w 0 -s $(($3 * MIN)) \
	    > "$out" 2>&1 &
	bench=$!
	while pause; kill -0 $bench 2> /dev/null; do
		if [ $elapsed -gt $end ]; then
			bad "gpubench does not end"
			return 1
		fi
		! grep -q '^shader' "$out" || phase=$2
		sample || return 1
	done
	wait $bench; r=$?
	bench=
	while read -r l; do say "        $l"; done < "$out"
	[ $r = 0 ] || { bad "gpubench: exit status $r"; return 1; }
}
work() {
	quiet idle 1 || return 1
	draw shader copy 8 || return 1
	n=$(sysctl -n hw.ncpu)
	while [ "$n" -gt 0 ]; do
		# The GPU gets its work first
		nice -n 20 sh -c 'while :; do :; done' &
		hogs="$hogs $!"
		n=$((n - 1))
	done
	draw all all 5 || return 1
	stop_load
	quiet cool 3
}

[ "$(id -u)" = 0 ] || { echo "run this as root" >&2; exit 2; }
[ -x "$GPU/gpubench" ] || { echo "there is no $GPU/gpubench" >&2; exit 2; }
: > "$LOG" || exit 2
trap '' HUP PIPE
trap cleanup EXIT
trap interrupted INT TERM
[ -n "$(temp)" ] || { say "no temperature, nothing started"; exit 2; }
if [ "$(val dev.v3d.0.state)" != ready ]; then
	# Without the display device, the console stays as it is
	loaded=1
	rpi5_gpu_display=NO "$RC" onestart || { say "the GPU does not start"; exit 2; }
fi
if [ "$(val hw.v3d.boost)" = 0 ]; then
	oldboost=0
	sysctl hw.v3d.boost=1 > /dev/null
fi

raw0=$(val dev.rpi_throttle.0.raw)
failed0=$(val dev.v3d.0.failed_jobs) resets0=$(val dev.v3d.0.resets)
say "$(date), kernel $(uname -i), throttle state $raw0"
case $raw0 in
0|-) ;;
*) say "Something occurred before the test.  If it occurs again only between two" \
    "lines, it is not noticed.  Boot again for a complete result." ;;
esac
say "$(printf '%-7s %5s %5s %4s %5s %5s %5s %6s %6s  %s' phase sec degC fan \
    rpm GPU ARM mW jobs/s throttle)"
work
stop_load

say ""
say "phase    start   max   end  rise  lowest GPU clock"
# start: the first line, end: the mean of the last minute, rise: the mean of
# the last minute less that of the minute before
awk -v per=$((MIN / STEP)) '
function mean(p, from, to,   i, s) {
	if (from < 1) from = 1
	for (i = from; i <= to; i++) s += t[p, i]
	return to < from ? 0 : s / (to - from + 1)
}
$1 ~ /^(idle|shader|copy|all|cool)$/ && $2 ~ /^[0-9]+$/ && $3 ~ /^[0-9.]+$/ {
	if (!($1 in n)) order[++np] = $1
	t[$1, ++n[$1]] = $3
	if ($3 > max[$1]) max[$1] = $3
	if ($6 != "-" && (!($1 in low) || $6 + 0 < low[$1])) low[$1] = $6 + 0
}
END {
	for (i = 1; i <= np; i++) {
		p = order[i]; k = n[p]
		e = mean(p, k - per + 1, k)
		rise = k >= 2 * per ? \
		    sprintf("%+.1f", e - mean(p, k - 2 * per + 1, k - per)) : "-"
		printf "%-7s %6.1f %5.1f %5.1f %5s  %s MHz\n", p, t[p, 1], \
		    max[p], e, rise, (p in low) ? low[p] : "-"
	}
}' "$LOG" > "$out"
while read -r l; do say "$l"; done < "$out"
rm -f "$out"

# While the GPU works, its clock should be 960 MHz
slow=$(awk '$1 ~ /^(shader|copy|all)$/ && $2 ~ /^[0-9]+$/ && $6 ~ /^[0-9]+$/ &&
    $6 < 900 { n++ } END { print n + 0 }' "$LOG")
[ "$slow" -le 1 ] || bad "the GPU was slower than 900 MHz in $slow lines"
raw1=$(val dev.rpi_throttle.0.raw)
case $raw0$raw1 in
*-*) bad "no throttle state" ;;
*)	new=$(((raw1 & ~raw0) | seen))
	[ $new = 0 ] || bad "$(printf 'throttle state %#x' $new):" \
	    "under-voltage or too hot, see sysctl dev.rpi_throttle.0" ;;
esac
[ "$(val dev.v3d.0.failed_jobs)" = "$failed0" ] || bad "jobs of the GPU failed"
[ "$(val dev.v3d.0.resets)" = "$resets0" ] || bad "the GPU was reset"
say "failures: $fails   (log: $LOG)"
[ $fails = 0 ]
