#!/bin/sh
# Load all CPUs and show frequency, temperature, fan and power state.
# usage: rpi5-stress.sh [seconds]     run as root, default 90 seconds
secs=${1:-90}
val() { sysctl -n "$1" 2>/dev/null || echo -; }
old=$(val dev.cpu.0.freq)
pids=
stop() {
    [ -z "$pids" ] || kill $pids 2>/dev/null
    pids=
    pgrep -x powerd > /dev/null || sysctl dev.cpu.0.freq="$old" > /dev/null
}
trap stop EXIT
trap 'exit 1' INT TERM HUP
line() {
    printf '%5s %5s %11s %7s %5s %6s  %s\n' "$1" "$(val dev.cpu.0.freq)" \
        "$(val dev.rpi_throttle.0.clock.arm)" \
        "$(val dev.cpu.0.temperature)" "$(val dev.rpi_fan.0.level)" \
        "$(val dev.rpi_fan.0.rpm)" "$(val dev.rpi_throttle.0.raw)"
}
echo "levels: $(val dev.cpu.0.freq_levels)"
pgrep -x powerd > /dev/null && echo "powerd is running"
printf '%5s %5s %11s %7s %5s %6s  %s\n' sec MHz measured temp fan rpm throttle
line idle
if ! pgrep -x powerd > /dev/null; then
    max=$(val dev.cpu.0.freq_levels | tr ' ' '\n' | sed 's,/.*,,' | sort -n | tail -1)
    [ "$max" = - ] || sysctl dev.cpu.0.freq="$max" > /dev/null
fi
n=$(val hw.ncpu)
while [ "$n" -gt 0 ]; do
    sh -c 'while :; do :; done' &
    pids="$pids $!"
    n=$((n - 1))
done
t=0
while [ $t -lt "$secs" ]; do
    sleep 10; t=$((t + 10))
    line $t
done
stop
echo "load stopped"
for t in +15 +30; do sleep 15; line $t; done
