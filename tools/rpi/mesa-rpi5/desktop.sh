#!/bin/sh
# Starts a Wayland compositor from the official packages with the V3D.  The
# compositor and its programs find our Mesa and libdrm by their environment.
# Nothing is installed or replaced, and no service is enabled.
# Log in with ssh and run this there as root.  Needs a monitor and a keyboard.
# usage: sh desktop.sh check [user] | list | cage [user] | labwc [user] | stop
#   check: what is missing; changes nothing
#   list: the packages that would be installed, and their size
#   cage: one terminal on the whole screen, for ${TIME:-120} seconds at most
#   labwc: a desktop with a terminal, for ${TIME:-600} seconds at most
#   stop: ends a compositor that this script has started
# With a user, the compositor and its programs run as that user; only seatd
# stays root.  The GPU and the display belong to the user until it ends.
# TIME=0 is no limit.
# All programs that were started from the desktop end with it, also services.
# Programs that use OpenGL with EGL draw with the V3D, such as "wlgl" in the
# terminal.  "cpu-run program" starts one with the official Mesa instead: for
# those that need OpenGL 3.2 or later, OpenGL ES 1, or EGL with X11.
# Programs of X11 that use GLX get the official Mesa in any case.
#
# It runs on ttyv8, where no getty reads what the keyboard sends to the console.
cd "$(dirname "$0")" || exit 1
D=$PWD; LOG=$D/desktop-log
# A read-only system, see rpi5-ab
[ -w "$D" ] || LOG=/var/log/rpi5-desktop
PID=/var/run/rpi5-desktop.pid
STATE=/var/run/rpi5-desktop.state; EXIT=/var/run/rpi5-desktop.exit
SOCK=/var/run/seatd.sock; VT=9; TTY=/dev/ttyv8
PKGS="cage labwc foot seatd dejavu"
[ "$(id -u)" = 0 ] || { echo "run this as root"; exit 1; }
fail=0
DEVS="/dev/dri/card1 /dev/dri/renderD128"
ok() { echo "ok      $*"; }
note() { echo "note    $*"; }
bad() { echo "MISSING $*"; fail=$((fail + 1)); }

running() {
	[ -s $PID ] &&
	    [ "$(ps -o comm= -p "$(cat $PID)" 2> /dev/null)" = timeout ]
}

active() {
	vidcontrol -i active < /dev/ttyv0
}

# The environment of the compositor and its programs, as in bin/gpu-run: the
# libraries of the package libglvnd stay in use and load our libEGL_mesa.
ours() {
	env LD_LIBRARY_PATH="$D/lib/glvnd" GBM_BACKENDS_PATH="$D/lib/gbm" \
	    __EGL_VENDOR_LIBRARY_FILENAMES="$D/lib/glvnd/50_mesa.json" "$@"
}

system() {
	# rpi_kms needs this function of the kernel.
	k=$(sysctl -n kern.bootfile)
	if grep -q bcm_dma40_alloc_copy "$k"; then
		ok "kernel $k"
	else
		bad "a kernel that copies with DMA, $k is too old"
	fi
	if [ "$(uname -i)" != RPI5 ]; then :
	elif [ -w /boot ]; then
		note "RPI5 is slow, for speed: nextboot -k kernel.RPI5-NODEBUG"
	else
		note "RPI5 is slow, for speed use RPI5-NODEBUG, see RPI5.md"
	fi
	if [ "$(date +%Y)" -ge 2026 ]; then
		ok "clock: $(date)"
	else
		bad "the right time, which https needs: $(date)"
	fi
	if [ ! -x /usr/local/bin/labwc ] && [ ! -w /usr/local ]; then
		bad "the packages, this system is read-only: build-image.sh -A -P"
	elif [ ! -x /usr/local/bin/labwc ]; then
		free=$(df -m /usr/local | awk 'NR == 2 { print $4 }')
		if [ "$free" -ge 3000 ]; then
			ok "$free MB free"
		else
			bad "space: $free MB free, 3000 should be enough"
		fi
	fi
	keyboard=0; mouse=0
	for i in $(sysctl -aN | sed -n 's/^kern\.evdev\.input\.\([0-9]*\)\.name$/\1/p' | sort -n); do
		desc=$(sysctl -n kern.evdev.input.$i.name)
		phys=$(sysctl -n kern.evdev.input.$i.phys)
		echo "        /dev/input/event$i: $desc ($phys)"
		case $phys in
		ukbd*|hkbd*) keyboard=1 ;;
		ums*|hms*|hmt*|hpen*) mouse=1 ;;
		esac
	done
	[ $keyboard = 1 ] && ok "keyboard" ||
	    note "no USB keyboard was recognised; see the list above"
	[ $mouse = 1 ] && ok "mouse" ||
	    note "no USB mouse was recognised; see the list above"
	if [ -s /var/run/rpi5-login.pid ]; then
		bad "a free display: the login screen runs (rpi5-desktop stop)"
	elif pgrep -xq seatd; then
		bad "a free seat: seatd already runs (service seatd stop)"
	fi
}

# Sets the user of the compositor: u, and the home directory uh and shell us
user() {
	u=${1:-root}
	if ! id -u "$u" > /dev/null 2>&1; then
		echo "no such user: $u"; exit 1
	fi
	u=$(id -un "$u")
	uh=$(pw usershow "$u" | cut -d : -f 9); us=$(pw usershow "$u" | cut -d : -f 10)
	[ "$(id -u "$u")" = 0 ] && return
	if as_user sh -c 'test -r "$1/glvnd/libEGL_mesa.so.0" && test -r "$1/gbm" &&
	    test -r "$1/glvnd/50_mesa.json"' sh "$D/lib"; then
		ok "$u can read our libraries"
	else
		bad "read permission for $u in $D"
	fi
	if as_user sh -c 'cd "$1" && test -w .' sh "$uh" 2> /dev/null; then
		ok "home directory of $u: $uh"
	else
		bad "a home directory that $u can write: $uh"
	fi
	# root runs what is here
	if [ -n "$(as_user find "$D" ! -type l -writable -print -quit 2> /dev/null)" ]; then
		bad "safe permissions: $u can write in $D"
	fi
}

as_user() {
	"$D/asuser" "$u" "$@"
}

# Gives the devices to a user, or back to root
devices() {
	for i in $DEVS; do
		[ ! -c $i ] || chown "$1" $i || return 1
	done
}

programs() {
	for p in seatd-launch cage labwc foot; do
		if [ -x /usr/local/bin/$p ]; then ok "$p"; else bad "$p"; fi
	done
	[ -x "$D/asuser" ] || bad "$D/asuser"
	for p in cage labwc; do
		[ -x /usr/local/bin/$p ] || continue
		# Every symbol has to be there, also with our libraries.
		if out=$(ours LD_BIND_NOW=1 /usr/local/bin/$p -v 2>&1); then
			ok "$p with our libraries: $(echo "$out" | head -1)"
		else
			bad "$p with our libraries: $(echo "$out" | head -3)"
		fi
		out=$(ours ldd /usr/local/bin/$p 2>&1)
		for l in libgbm.so.1 libdrm.so.2; do
			case $out in
			*"$l => $D/lib/glvnd/"*) ;;
			*) bad "$p does not use our $l" ;;
			esac
		done
	done
	# libEGL loads our library when a program needs it, and ignores errors.
	[ -s "$D/lib/glvnd/50_mesa.json" ] || bad "$D/lib/glvnd/50_mesa.json"
	[ -e /usr/local/lib/libGLdispatch.so.0 ] || bad "the package libglvnd"
	out=$(ours ldd "$D/lib/glvnd/libEGL_mesa.so.0" 2>&1)
	r=$?
	own=$(echo "$out" | sed -n 's/^.*libgallium[^ ]* => \(.*\) (0x.*/\1/p')
	case $out in *"not found"*) r=1 ;; esac
	if [ $r != 0 ] || [ ! "$own" -ef "$D/lib/${own##*/}" ]; then
		bad "our libEGL_mesa: $out"
	else
		ok "our libEGL_mesa"
		# A program that loads both would get only the first one.
		[ ! -e "/usr/local/lib/${own##*/}" ] || note "the official Mesa has" \
		    "the version of ours: programs with GLX may need cpu-run"
	fi
}

# Undoes what the state file tells, also after a script that was killed.
restore() {
	[ -s $STATE ] || return
	read -r old run < $STATE
	devices root
	vidcontrol -s "$old" < /dev/ttyv0
	pgrep -xq seatd || rm -f $SOCK
	case $run in /tmp/desktop-run.*) rm -rf "$run" ;; esac
	rm -f $PID $STATE
	left=$(fstat $DEVS 2> /dev/null | tail -n +2)
	[ -z "$left" ] || printf '%s\n%s\n' \
	    "warning: these programs still have the GPU or the display open:" "$left"
}

cleanup() {
	trap '' INT TERM HUP QUIT PIPE
	set +m	# sh ends if it cannot give a closed terminal to a job
	if [ -n "$job" ]; then
		kill "$job" 2> /dev/null
		wait
	fi
	exec 3>&-
	restore
}

stop() {
	running && kill "$(cat $PID)"
	# The script that started it restores the rest, if it still exists.
	i=0
	while [ -e $STATE ] && [ $i -lt 8 ]; do sleep 1; i=$((i + 1)); done
	restore
}

compositor() {	# name default-time user command...
	name=$1; time=${TIME:-$2}; who=$3; shift 3
	running && { echo "it already runs: sh desktop.sh stop"; exit 1; }
	system; programs; user "$who"
	[ $fail = 0 ] || { echo "not started: $fail missing"; exit 1; }
	mkdir -p "$LOG"
	restore	# after a script that was killed
	sh "$D/test.sh" load || { echo "not started: the drivers"; exit 1; }
	[ -c /dev/dri/card1 ] || { echo "no display device"; exit 1; }
	rm -f $SOCK	# of a seatd that was killed
	run=$(mktemp -d /tmp/desktop-run.XXXXXX) || exit 1
	chown "$u" "$run"
	old=$(active); job=
	echo "$old $run" > $STATE || exit 1
	trap 'cleanup; exit 1' INT TERM HUP QUIT PIPE
	devices "$u" || { cleanup; exit 1; }
	# The console only changes to a terminal that is open.
	exec 3<> $TTY
	vidcontrol -s $VT < /dev/ttyv0
	[ "$(active)" = $VT ] || { echo "no change to $TTY"; cleanup; exit 1; }
	echo "$name starts as $u, log: $LOG/$name.log"
	[ "$time" = 0 ] || echo "it ends after $time seconds"
	# In its own process group: when the ssh session is closed, seatd must
	# get SIGTERM from here and not SIGHUP, which it does not handle.
	[ -t 0 ] && set -m
	# The inner sh makes timeout end what is left when the compositor is gone.
	rm -f $EXIT
	env -i PATH="/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin:$D/bin" \
	    XDG_RUNTIME_DIR="$run" LANG=C.UTF-8 WLR_RENDERER=gles2 \
	    WLR_BACKENDS=libinput,drm WLR_DRM_DEVICES=/dev/dri/card1 \
	    LIBSEAT_BACKEND=seatd XWAYLAND_NO_GLAMOR=1 \
	    HOME="$uh" USER="$u" LOGNAME="$u" SHELL="${us:-/bin/sh}" \
	    ENV="$uh/.shrc" \
	    LD_LIBRARY_PATH="$D/lib/glvnd" GBM_BACKENDS_PATH="$D/lib/gbm" \
	    __EGL_VENDOR_LIBRARY_FILENAMES="$D/lib/glvnd/50_mesa.json" \
	    timeout -k 5 "$time" sh -c '
		exit=$1; shift
		seatd-launch -- "$@"
		r=$?
		trap "" TERM
		echo $r > "$exit"
		kill -TERM $PPID
		exit $r' sh $EXIT sh -c '
		chown "$1" "${SEATD_SOCK:-/var/run/seatd.sock}" || exit 1
		asuser=$2 u=$1; shift 2
		exec "$asuser" "$u" "$@"' sh "$u" "$D/asuser" "$@" \
	    < /dev/null > "$LOG/$name.log" 2>&1 3>&- &
	job=$!
	echo $job > $PID
	wait $job
	r=$?
	job=
	cleanup
	[ ! -s $EXIT ] || r=$(cat $EXIT)
	rm -f $EXIT
	if [ $r = 124 ]; then
		echo "ended after $time seconds"; r=0
	elif [ $r = 143 ]; then
		echo "stopped"; r=0
	else
		echo "exit code $r"
		[ $r = 0 ] || tail -15 "$LOG/$name.log"
	fi
	grep -E 'Using OpenGL|GL (vendor|renderer)|EGL vendor|\[ERROR\]' \
	    "$LOG/$name.log" | sed 's/^[0-9:.]* //' | sort | uniq -c | head -30
	sysctl dev.v3d.0.failed_jobs dev.v3d.0.resets
	return $r
}

TERMINAL="foot -t xterm-256color -f monospace:size=14"

case $1 in
check)
	system; programs; user "$2"
	echo "$fail missing"; [ $fail = 0 ] ;;
list)
	if [ ! -w /usr/local ]; then
		echo "read-only system, its packages come with it: build-image.sh -A -P"
		[ ! -x /usr/local/sbin/pkg ] || pkg info
		exit 0
	fi
	pkg -N > /dev/null 2>&1 || { echo "first: pkg bootstrap"; exit 1; }
	pkg install -n -r FreeBSD-ports $PKGS ;;
cage)
	compositor cage 120 "$2" cage -D -d -s -- $TERMINAL ;;
labwc)
	compositor labwc 600 "$2" labwc -d -s "$TERMINAL" ;;
stop)
	if running || [ -e $STATE ]; then stop; else echo "it does not run"; fi ;;
*)
	sed -n '2,19s/^# \{0,1\}//p' "$D/${0##*/}"; exit 1 ;;
esac
