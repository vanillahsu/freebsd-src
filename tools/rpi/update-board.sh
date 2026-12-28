#!/bin/sh
# Updates a board with two read-only systems (build-image.sh -A) over ssh, from
# the computer that made the update: sends it, installs it, starts it once, and
# waits until the board has kept it or has gone back to the old system.
#
# usage: update-board.sh [-k key] [-p port] user@board update.tar
#   -k  sign the update with this key first, see sign-update.sh
#   -p  port of ssh
# The user must be root or in the group wheel; su(1) on the board then asks for
# the password of root.  When the transfer breaks, run it again: it goes on where
# it was.  Exit status: 0 the board runs the update, 1 it does not, 3 unknown.
#
# RPI_SSH_OPTS: more options for ssh(1), such as "-i file"
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
say() { echo "== $*"; }
die() { echo "update-board.sh: $*" >&2; exit 1; }
unknown() { echo "update-board.sh: $*" >&2; exit 3; }
usage() { sed -n '/^# usage/,/^#   -p/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
key= port=
while getopts k:p: opt; do
	case $opt in k) key=$OPTARG ;; p) port=$OPTARG ;; *) usage ;; esac
done
shift $((OPTIND - 1))
[ $# = 2 ] || usage
host=$1 file=$2
case $host in -*|"") usage ;; esac
case $port in *[!0-9]*) usage ;; esac
[ -f "$file" ] || die "there is no $file"
[ -z "$key" ] || sh "$HERE/sign-update.sh" "$key" "$file" || exit 1

id=$(tar -xOf "$file" rpi5-ab-update/VERSION 2> /dev/null | sed -n 's/^id=//p')
case $id in ""|*[!0-9A-Za-z.-]*) die "$file is not an update for rpi5-ab" ;; esac
size=$(wc -c < "$file" | tr -d ' ')
sum=$(shasum -a 256 "$file" | cut -d' ' -f1)

# One connection for everything, so that a passphrase is asked for once.  The
# path of a socket must be short.
tmp=$(mktemp -d /tmp/rpi5-ab.XXXXXX) || exit 1
O="${RPI_SSH_OPTS-} ${port:+-p $port} -o ControlPath=$tmp/c -o ConnectTimeout=10
    -o ServerAliveInterval=5 -o ServerAliveCountMax=4"
hang_up() { ssh $O -O exit "$host" > /dev/null 2>&1; rm -f "$tmp/c"; }
trap 'hang_up; rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
connect() { ssh $O -o ControlMaster=yes "$@" -fN "$host"; }
# Without a master connection these fail, they never ask for anything.
board() { ssh $O -o ControlMaster=no -o BatchMode=yes "$host" "$@"; }

# Whatever the login shell of the user is: sh reads this from stdin.  See DB in
# rpi5-ab for the files: "pending" is there until an update is confirmed.
state() {
	board sh > "$tmp/state" 2> /dev/null <<EOF && grep -q '^end=' "$tmp/state"
echo "id=\$(sed -n 's/^id=//p' /usr/local/share/rpi5-ab/VERSION)"
echo "pending=\$(cat /data/rpi5-ab/pending 2> /dev/null)"
echo "result=\$(cat /data/rpi5-ab/result 2> /dev/null)"
echo "when=\$(stat -f %Fm /data/rpi5-ab/result 2> /dev/null)"
echo "busy=\$(pgrep -f 'sbin/rpi5-ab (install|try)' | head -1)"
echo "data=\$(ls -d /data/rpi5-ab 2> /dev/null)"
echo "home=\$HOME"
echo "uid=\$(id -u)"
echo "free=\$(df -k "\$HOME" | awk 'NR == 2 { print \$4 }')"
echo "have=\$(stat -f %z "\$HOME/$part" 2> /dev/null || echo 0)"
echo "end="
EOF
}
get() { sed -n "s/^$1=//p" "$tmp/state"; }

# Waits for the end of the trial and ends the script.
follow() {
	say "waiting for $host, it checks the new system"
	refused=0 told= key_told= started=$(date +%s)
	while [ $(($(date +%s) - started)) -lt ${LIMIT:-1500} ]; do
		sleep 5
		if ! ssh $O -O check "$host" > /dev/null 2>&1; then
			rm -f "$tmp/c"
			connect -o BatchMode=yes 2> "$tmp/error" || log_in || continue
		fi
		state && [ -n "$(get data)" ] || continue
		now=$(get id) pending=$(get pending) result=$(get result)
		[ -n "$now" ] || continue
		if [ "$now" = "$id" ]; then
			case $pending in
			"$id "*)
				[ "$told" = yes ] || say "$host tries $id"
				told=yes ;;
			*)
				say "$host runs $id, it works and is the default"
				exit 0 ;;
			esac
			continue
		fi
		# The old system.  An install may go on after a lost connection.
		[ -z "$(get busy)" ] || continue
		case $pending in
		"$id "*" tried") continue ;;	# restarts, or is not up completely
		"$id "*)
			# Not the result of an earlier trial
			[ "$(get when)" = "$when" ] || case $result in
			"$id FAILED"*) die "$host went back to $now: ${result#* FAILED: }" ;;
			esac ;;
		esac
		die "$host did not start the update, see there: rpi5-ab status"
	done
	[ "$key_told" != yes ] || unknown "$host has another host key now"
	unknown "no answer yet, look on the board: rpi5-ab status"
}
# Each restart needs a new connection, which may need the password again.
log_in() {
	case $(cat "$tmp/error") in
	*"Host key verification failed"*)
		# A trial without the saved settings makes a new one, and goes back.
		[ "$key_told" = yes ] || cat "$tmp/error" >&2
		key_told=yes ;;
	*"Permission denied"*)
		# The time until somebody answers does not count.
		asked=$(date +%s)
		connect && r=0 || r=1
		started=$((started + $(date +%s) - asked))
		[ $r = 1 ] || return 0
		refused=$((refused + 1))
		[ $refused -lt 3 ] || unknown "cannot log in to $host" ;;
	esac
	return 1
}

part=rpi5-ab-update.part when=
say "connecting to $host"
connect || die "cannot connect to $host"
state || die "cannot ask $host"
old=$(get id)
[ -n "$old" ] || die "$host has no system for rpi5-ab"
if [ "$old" = "$id" ]; then
	case $(get pending) in "$id "*) follow ;; esac
	say "$host runs $id already"
	exit 0
fi
say "$host runs $old"
when=$(get when)
# An earlier run of this script may have lost the connection.
case $(get pending) in "$id "*" tried") follow ;; esac
if [ -n "$(get busy)" ]; then
	say "an install runs there already"
	follow
fi
home=$(get home) uid=$(get uid)
case $home in /*) ;; *) die "a strange home directory: $home" ;; esac
case $home in *[!0-9A-Za-z/._-]*) die "a strange home directory: $home" ;; esac
[ "$uid" = 0 ] || board 'id -Gn' | tr ' ' '\n' | grep -qx wheel ||
    die "this user cannot become root there: it is not in the group wheel"

# The rest of a transfer that broke may belong to another update.
have=$(get have)
if [ "$have" -gt 0 ]; then
	if [ "$have" -le "$size" ] && [ "$(board "sha256 -q $home/$part")" = \
	    "$(head -c "$have" "$file" | shasum -a 256 | cut -d' ' -f1)" ]; then
		say "$((have / 1048576)) MB are there already"
	else
		board "rm -f $home/$part" || die "cannot remove $home/$part"
		have=0
		state || die "cannot ask $host"	# there is more space now
	fi
fi
# The update, what it unpacks, and something for the board
[ $(($(get free) / 1024)) -gt $(((2 * size - have) / 1048576 + 50)) ] ||
    die "$host has not enough space: $(($(get free) / 1024)) MB free in $home"
if [ "$have" -lt "$size" ]; then
	say "sending $(((size - have) / 1048576)) MB"
	[ -t 2 ] && progress=progress || progress=none
	tail -c +$((have + 1)) "$file" | dd bs=64k status=$progress |
	    board "umask 077; cat >> $home/$part" ||
	    die "the transfer broke, run this again to go on"
	[ -t 2 ] && echo >&2
fi
[ "$(board "sha256 -q $home/$part")" = "$sum" ] || {
	board "rm -f $home/$part"
	die "the update did not arrive as it was sent, run this again"
}

say "installing $id, this takes some minutes"
run="/usr/local/sbin/rpi5-ab install $home/$part && rm -f $home/$part && /usr/local/sbin/rpi5-ab try"
if [ "$uid" = 0 ]; then
	board "sh -c '$run'"
else
	echo "su asks for the password of root on $host"
	ssh $O -o ControlMaster=no -t "$host" "su root -c 'sh -c \"$run\"'"
fi
r=$?
# 255: the connection ended, which the restart may have done
case $r in
0|255) ;;
*) die "not installed, or not started; $host still runs $old" ;;
esac

# It stops its services first; a password asked for now would be for nothing.
hang_up
sleep 20
follow
