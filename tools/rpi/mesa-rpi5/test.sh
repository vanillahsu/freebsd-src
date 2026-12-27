#!/bin/sh
# Test of Mesa's OpenGL ES on the V3D, off-screen.  Installs nothing.
# usage: sh test.sh [step ...]
# steps: soft load draw speed four unload (default: all), and
#   cycle: loads and unloads the driver ${CYCLES:-10} times, without drawing
# Every step is written to the disk before it starts, so that the log tells
# where the system stopped if it hangs: gles-log/log next to this script.
# It is also written to the console, so watch the screen: kernel messages are
# there even if the disk does not answer any more.
cd "$(dirname "$0")" || exit 1
K=$(uname -i); D=$PWD/gles-log
[ "$(id -u)" = 0 ] || { echo "run this as root"; exit 1; }
[ -f "$K/v3d.ko" ] || { echo "no module for the kernel $K"; exit 1; }
export LD_LIBRARY_PATH="$PWD/lib" MESA_SHADER_CACHE_DISABLE=true
fail=0

say() { echo "$*"; echo "$(date +%T) $*" >> "$D/log"; fsync "$D/log"
	echo "gles: $*" > /dev/console; }
bad() { say "FAIL $*"; fail=$((fail + 1)); }
gpu() {	# directory options...
	d=$1; shift
	timeout ${LIMIT:-120} ./glestest -r V3D -o "$d" "$@" > "$d/out" 2> "$d/err"
}
state() { sysctl -n dev.v3d.0.state 2> /dev/null; }

do_soft() {
	LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=softpipe ./glestest -r softpipe -o "$D/soft" > "$D/soft/out" 2>&1 || bad "software"
	grep -v ^PASS "$D/soft/out"
}
do_load() {
	if kldstat -q -n v3d.ko; then
		say "   unloading the old module"
		kldunload v3d || { bad "old module is busy"; return; }
	fi
	say "   sync"
	sync; sync
	say "   settings"
	kenv hw.v3d.enable=1 > /dev/null
	kenv hw.v3d.render_node=1 > /dev/null
	kenv hw.v3d.render_mem=1024 > /dev/null
	say "   kldload"
	kldload "$PWD/$K/v3d.ko"
	say "   loaded, state: $(state)"
	[ "$(state)" = ready ] || bad "state: $(state)"
}
do_cycle() {
	c=0
	while [ $c -lt ${CYCLES:-10} ]; do
		c=$((c + 1))
		say "   cycle $c"
		do_load
		say "   unload"
		kldunload v3d || { bad "unload"; return; }
	done
}
do_draw() {
	for s in $(./glestest -l); do
		say "   $s"
		gpu "$D/v3d" -t "$s" || bad "$s"
		grep -v "^PASS\|^EGL\|^failures" "$D/v3d/out"
		sort "$D/v3d/err" | uniq -c | head -5
	done
	./glestest -c "$D/soft" "$D/v3d" || bad "comparison"
}
do_speed() {
	gpu "$D/v3d" -t clear -s ${FRAMES:-200} || bad "speed"
	grep "per frame" "$D/v3d/out"
}
do_four() {
	for r in 1 2 3 4 5; do
		say "   round $r"
		for i in 1 2 3 4; do
			{ gpu "$D/m$i"; echo $? > "$D/m$i/rc"; } &
		done
		wait
		for i in 1 2 3 4; do
			[ "$(cat "$D/m$i/rc")" = 0 ] || bad "round $r, program $i: $(grep -v ^PASS "$D/m$i/out" | head -3)"
			for f in "$D"/v3d/*.ppm; do
				cmp -s "$f" "$D/m$i/${f##*/}" || bad "round $r, program $i: ${f##*/} is different"
			done
			rm -f "$D/m$i"/*
		done
	done
}
do_unload() {
	dmesg | grep v3d | tail -${TAIL:-15}
	sysctl dev.v3d.0 | grep -E 'state|faults|resets|jobs|overflows'
	n=$(sysctl -n dev.v3d.0.failed_jobs); [ "$n" = 0 ] || bad "$n jobs failed"
	kldunload v3d || bad "unload"
	for v in enable render_node render_mem; do kenv -u hw.v3d.$v > /dev/null 2>&1; done
}

mkdir -p "$D/soft" "$D/v3d" "$D/m1" "$D/m2" "$D/m3" "$D/m4"
[ $# != 0 ] || set -- soft load draw speed four unload
echo "=== $(date), kernel $K" >> "$D/log"
for step; do
	say "== $step"
	do_$step
done
say "failures in total: $fail"
[ $fail = 0 ]
