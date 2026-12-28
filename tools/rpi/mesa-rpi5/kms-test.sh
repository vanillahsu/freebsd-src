#!/bin/sh
# Test of the display device (rpi_kms) with v3d and Mesa.  Installs nothing.
# Needs a monitor.  While a program uses the display, the console does not
# draw: log in with ssh, and run this there.
# usage: sh test.sh [step ...]
# steps: probe load kms soft gpu unload (default: all), and
#   show: only a cube, for ${TIME:-20} seconds
#   cycle: loads, draws for 2 seconds and unloads ${CYCLES:-10} times
#   idle: the same without drawing
#   wl: draws with the requests of a Wayland compositor (wlroots), 10 seconds
#   dma: work of the CPUs without and with hw.rpi_kms.dma, twice each, 1 minute
#   boost: speed without and with hw.v3d.boost, twice each, about 3 minutes
# DELAY is the pause in ms before each step of v3d (default 1000: the kernel
# log only wakes its readers every 200 ms).
# Every step is written to the disk before it starts: kms-log/log next to this
# script, or /var/log/rpi5-kms/log on a read-only system.  The driver only copies images to the framebuffer of the firmware, and
# does not access the registers of the display.
cd "$(dirname "$0")" || exit 1
K=$(uname -i); D=$PWD/kms-log
# A read-only system, see rpi5-ab
[ -w "$PWD" ] || D=/var/log/rpi5-kms
[ "$(id -u)" = 0 ] || { echo "run this as root"; exit 1; }
# The modules next to this script, or else those of the running kernel
mod() { if [ -f "$PWD/$K/$1.ko" ]; then echo "$PWD/$K/$1.ko"; else echo "$1"; fi; }
[ -f "$K/rpi_kms.ko" ] || [ -f "$(dirname "$(sysctl -n kern.bootfile)")/rpi_kms.ko" ] ||
    { echo "no module for the kernel $K"; exit 1; }
export LD_LIBRARY_PATH="$PWD/lib" GBM_BACKENDS_PATH="$PWD/lib/gbm" MESA_SHADER_CACHE_DISABLE=true
fail=0

say() { echo "$*"; echo "$(date +%T) $*" >> "$D/log"; fsync "$D/log"
	echo "kms: $*" > /dev/console; }
bad() { say "FAIL $*"; fail=$((fail + 1)); }
run() {	# name command...
	n=$1; shift
	timeout ${LIMIT:-120} "$@" > "$D/$n" 2>&1 || bad "$n: $?"
	fsync "$D/$n"
}

do_probe() {
	dmesg | grep '^VT' | tail -2
	kenv 2> /dev/null | grep -i 'efi_\|framebuffer\|vbe'
	[ -c /dev/vcio ] || kldload vcio 2> /dev/null
	run probe ./fbprobe; cat "$D/probe"
}
do_load() {
	for m in rpi_kms v3d; do
		if kldstat -q -n $m.ko; then
			say "   unloading the old $m"
			kldunload $m || { bad "old module is busy"; return; }
		fi
	done
	sync; sync
	kenv hw.v3d.enable=1 > /dev/null
	kenv hw.v3d.render_node=1 > /dev/null
	kenv hw.v3d.render_mem=1024 > /dev/null
	kenv hw.rpi_kms.enable=1 > /dev/null
	kenv hw.v3d.step_delay=${DELAY:-1000} > /dev/null
	say "   kldload v3d"
	kldload "$(mod v3d)"
	say "   state: $(sysctl -n dev.v3d.0.state)"
	[ "$(sysctl -n dev.v3d.0.state)" = ready ] || bad "v3d"
	say "   kldload rpi_kms"
	kldload "$(mod rpi_kms)"
	[ -c /dev/dri/card1 ] || bad "no display device"
	dmesg | grep rpi_kms | tail -1
}
do_kms() {
	run kmstest ./kmstest
	grep -v '^PASS' "$D/kmstest"; grep 'per second\|wrong pixels' "$D/kmstest"
	echo "one copy of the image: $(sysctl -n hw.rpi_kms.copy_us) us"
	run shared ./drmjob -d 4000
	grep 'FAIL\|failures' "$D/shared"
}
do_soft() {
	run soft env GBM_ALWAYS_SOFTWARE=1 ./kmsgles -r softpipe -s 3
	cat "$D/soft"
}
do_gpu() {
	run gpu ./kmsgles -r V3D -s ${TIME:-20}
	cat "$D/gpu"
	sysctl dev.v3d.0 | grep -E 'jobs|resets|faults'
	sysctl hw.rpi_kms
}
do_wl() {
	[ -c /dev/dri/card1 ] || do_load
	jobs=$(sysctl -n dev.v3d.0.failed_jobs dev.v3d.0.resets | tr '\n' ' ')
	run wl ./kmsgles -w -r "${WORD:-V3D}" -s ${TIME:-10}
	cat "$D/wl"
	after=$(sysctl -n dev.v3d.0.failed_jobs dev.v3d.0.resets | tr '\n' ' ')
	echo "failed jobs and resets of the GPU: before $jobs, after $after"
	[ "$jobs" = "$after" ] || bad "the GPU"
}
do_show() { do_gpu; }
do_cycle() {
	c=0; f=$fail; TIME=2
	while [ $c -lt ${CYCLES:-10} ] && [ $fail = $f ]; do
		c=$((c + 1))
		say "   cycle $c"
		do_load
		[ $c != 1 ] || { sysctl dev.v3d.0.clock > "$D/clock"; cat "$D/clock"; }
		[ -n "$NODRAW" ] || { say "   draw"; run gpu ./kmsgles -r V3D -s 2; }
		say "   unload"
		kldunload rpi_kms && kldunload v3d || bad "unload"
	done
	dmesg | grep 'v3d0: .*clock' | grep -v power-up | sort | uniq -c
}
clocks() {
	echo "$1: ARM $(sysctl -n dev.rpi_throttle.0.clock.arm)," \
	    "V3D $(sysctl -n dev.v3d.0.clock.measured)," \
	    "$(sysctl -n dev.rpi_fan.0.temperature) mC"
}
# The busy time and all time of all CPUs
cpu_times() { sysctl -n kern.cp_time | awk '{ print $1 + $2 + $3 + $4, $1 + $2 + $3 + $4 + $5 }'; }
do_dma() {
	[ -c /dev/dri/card1 ] || do_load
	old=$(sysctl -n hw.rpi_kms.dma) || { bad "this rpi_kms has no DMA"; return; }
	trap 'sysctl hw.rpi_kms.dma=$old > /dev/null' EXIT; trap 'exit 1' INT TERM HUP
	for d in 0 1 0 1; do
		say "   dma $d"
		sysctl hw.rpi_kms.dma=$d > /dev/null || bad "dma $d"
		run kmstest ./kmstest
		grep -v '^PASS' "$D/kmstest"
		copies=$(sysctl -n hw.rpi_kms.dma_copies)
		before=$(cpu_times)
		run gpu ./kmsgles -r "${WORD:-V3D}" -s ${TIME:-10}
		after=$(cpu_times)
		grep 'FAIL\|wrong pixels\|per second' "$D/gpu"
		echo "$before $after $(sysctl -n hw.ncpu)" | awk \
		    '{ printf "CPUs: %.0f%% of one busy, ", ($3 - $1) * 100 * $5 / ($4 - $2) }'
		echo "copy $(sysctl -n hw.rpi_kms.copy_us) us," \
		    "ARM $(sysctl -n dev.rpi_throttle.0.clock.arm)"
		copies=$(($(sysctl -n hw.rpi_kms.dma_copies) - copies))
		[ $((copies > 0)) = $d ] || bad "$copies copies by DMA"
	done
	[ "$(sysctl -n hw.rpi_kms.dma_errors)" = 0 ] || bad "DMA errors"
	sysctl hw.rpi_kms
	sysctl hw.rpi_kms.dma=$old > /dev/null; trap - EXIT INT TERM HUP
}
do_boost() {
	[ -c /dev/dri/card1 ] || do_load
	old=$(sysctl -n hw.v3d.boost) || { bad "this v3d has no boost"; return; }
	trap 'sysctl hw.v3d.boost=$old > /dev/null' EXIT; trap 'exit 1' INT TERM HUP
	for b in 0 1 0 1; do
		say "   boost $b"
		sysctl hw.v3d.boost=$b > /dev/null || bad "boost $b"
		asked=$(sysctl -n dev.v3d.0.clock.boosts)
		run bench ./gpubench -r "${WORD:-V3D}" -s ${TIME:-8} -w ${SETTLE:-12} -l ${LOOPS:-60}
		cat "$D/bench"
		clocks "at the end"
		asked=$(($(sysctl -n dev.v3d.0.clock.boosts) - asked))
		[ $((asked > 0)) = $b ] || bad "$asked requests of the maximum"
		sleep 2
		clocks "2 s later "
	done
	sysctl hw.v3d.boost=$old > /dev/null; trap - EXIT INT TERM HUP
}
do_idle() { NODRAW=1; do_cycle; NODRAW=; }
do_unload() {
	kldunload rpi_kms || bad "unload rpi_kms"
	kldunload v3d || bad "unload v3d"
	dmesg | grep 'v3d\|rpi_kms' | tail -5
	for v in rpi_kms.enable v3d.enable v3d.render_node v3d.render_mem v3d.step_delay; do kenv -u hw.$v > /dev/null 2>&1; done
}

mkdir -p "$D"
[ $# != 0 ] || set -- probe load kms soft gpu unload
echo "=== $(date), kernel $K" >> "$D/log"
for step; do
	say "== $step"
	do_$step
done
say "failures in total: $fail"
[ $fail = 0 ]
