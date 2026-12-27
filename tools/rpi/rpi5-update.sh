#!/bin/sh
# Updates the kernel, the modules and the Raspberry Pi files of a running
# system, without a new SD card.  build-update.sh makes the package.
#
#	rm -rf /var/tmp/rpi5-update; tar xf rpi5-update.txz -C /var/tmp
#	sh /var/tmp/rpi5-update/rpi5-update.sh install
#	shutdown -r now
#	rpi5-update confirm		(after the new kernel has started)
#
# The first "install" only prepares a test of the boot loader, because the return
# to the old kernel depends on it: restart, and run "install" again.
#
# "install" puts the new kernel next to the others and selects it for one boot.
# Without "confirm", also after a crash or when the power was cut, the next boot
# uses the old kernel again.  "confirm" makes it the default and replaces the
# other files; the old ones are kept.  "rollback" undoes that, and so does the
# service rpi5_update if the first boot after "confirm" does not finish.
#
# usage: rpi5-update install | try | confirm | cancel | rollback | status |
#                    clean [yes]
#   install   check and install the package that this script is in
#   try       select the new kernel for the next boot once more
#   confirm   keep the update
#   cancel    remove an update that is not confirmed
#   rollback  go back to the state before the last confirmed update
#   status    what is installed; changes nothing
#   clean     list old updates that are not needed, with "yes" remove them
#
# Settings are never changed: /etc, loader.conf and config.txt stay as they are.
# If the board does not start any more: put the SD card into another computer and
# add the line nextboot_enable=NO to efi/freebsd/loader.env on its first partition.
# This is not tested, and only helps before "confirm".  Remove the line afterwards,
# or no new kernel can be tried any more.
#
# The default kernel is selected by /boot/loader.conf.d/rpi5-update.conf only.
# FreeBSD's own programs are not updated.
set -u
umask 022
PATH=/sbin:/bin:/usr/sbin:/usr/bin
DB=/var/db/rpi5-update
CONF=/boot/loader.conf.d/rpi5-update.conf
TOOL=/usr/local/sbin/rpi5-update
RC=/usr/local/etc/rc.d/rpi5_update
PROBE=/boot/loader.conf.d/rpi5-update-probe.conf
PROBED=/boot/rpi5-update-probe.conf
KEEP_KB=102400		# must stay free

die() { echo "ERROR: $*" >&2; exit 1; }
say() { echo "$*"; }
usage() { sed -n '/^# usage/,/^#   clean/s/^# \{0,1\}//p' "$0" >&2; exit 2; }

[ $# -ge 1 ] || usage
[ "$(id -u)" = 0 ] || die "run this as root"
case $0 in /*) self=$0 ;; *) self=$PWD/$0 ;; esac
if [ "${RPI5_UPDATE_LOCKED:-}" != yes ]; then
	RPI5_UPDATE_LOCKED=yes; export RPI5_UPDATE_LOCKED
	case $1 in boot|booted) wait=60 ;; *) wait=0 ;; esac
	exec lockf -k -t $wait /var/run/rpi5-update.lock sh "$self" "$@"
fi

# Names that are used in paths come from files, so check them.
valid() {
	[ "$(echo "$1" | wc -l)" -eq 1 ] &&
	    echo "$1" | grep -qE '^[0-9]{8}-[0-9]{6}-[0-9a-f]{7,40}$'
}
# state NAME: the id in the file, or nothing.  Prints "bad" if it is damaged.
state() {
	[ -e $DB/"$1" ] || return 0
	i=$(cat $DB/"$1")
	if valid "$i"; then echo "$i"; else echo bad; fi
}
# value FILE NAME
value() { sed -n "s/^$2=//p" "$1" | head -1; }
# After fsync(1) of a file, its name is on the disk, but not always the
# directories above it when these are new.
# mkd DIRECTORY: like mkdir -p, but lasting
mkd() {
	[ ! -d "$1" ] || return 0
	mkd "$(dirname "$1")" && mkdir "$1" && fsync "$1" "$(dirname "$1")"
}
# flush TREE ...: everything in new directories
flush() { find "$@" -depth \( -type f -o -type d \) -exec fsync {} +; }
# Replaces a file at once and only when its contents are on the disk:
# write PATH < contents
write() {
	cat > "$1.rpi5new" && fsync "$1.rpi5new" && mv -f "$1.rpi5new" "$1" &&
	    fsync "$(dirname "$1")"
}
# finish PATH: puts PATH.rpi5new in its place.  The new name has to be on the
# disk, too: sync(8) only starts to write.
finish() {
	{ [ -L "$1.rpi5new" ] || fsync "$1.rpi5new"; } &&
	    mv -fh "$1.rpi5new" "$1" && fsync "$(dirname "$1")"
}
# place SOURCE PATH MODE
place() {
	mkd "$(dirname "$2")" &&
	    install -o root -g wheel -m "$3" "$1" "$2.rpi5new" && finish "$2"
}
# gone PATH: removes one file
gone() {
	[ -e "$1" ] || [ -L "$1" ] || return 0
	rm -f "${1:?}" && fsync "$(dirname "$1")"
}
running() { dirname "$(realpath "$(sysctl -n kern.bootfile)")"; }
# unproven STATE: the first boot after confirm is to come (new) or was started
# and has not finished (booting).  It says so for one update only.
unproven() {
	[ -n "$current" ] && [ "$(cat $DB/unproven 2> /dev/null)" = "$current $1" ]
}
kdir() { echo "/boot/kernel.$1"; }
# is_running ID.  /boot can be a symbolic link (rpi5-nvme-root.sh).
is_running() {
	k=$(realpath "$(kdir "$1")" 2> /dev/null) || return 1
	[ "$(running)" = "$k" ]
}
# drop ID: removes the kernel and the files of one update, nothing else
drop() {
	valid "$1" || die "refusing to remove \"$1\""
	rm -rf "/boot/kernel.${1:?}" "/boot/kernel.${1:?}.part" \
	    "/var/db/rpi5-update/${1:?}"
}

select_kernel() {
	if [ -n "$1" ]; then
		[ -s "$(kdir "$1")/kernel" ] || die "$(kdir "$1") is not there"
		mkd /boot/loader.conf.d &&
		    printf '# Written by rpi5-update.  Without this file, loader.conf decides.\nkernel="kernel.%s"\n' \
		    "$1" | write $CONF
	elif [ -f $CONF ]; then
		rm -f /boot/loader.conf.d/rpi5-update.conf && fsync /boot/loader.conf.d
	fi || die "cannot write $CONF"
}

one_boot() {
	[ -f "$(kdir "$1")/kernel" ] || die "$(kdir "$1") is not there"
	nextboot -k "kernel.$1" && fsync /boot/nextboot.conf &&
	    grep -q "^kernel=\"kernel.$1\"" /boot/nextboot.conf ||
	    die "nextboot failed"
}

# Forgets the choice for the next boot, if it is this update.
no_boot() {
	if grep -q "^kernel=\"kernel.$1\"" /boot/nextboot.conf 2> /dev/null; then
		gone /boot/nextboot.conf || die "cannot remove /boot/nextboot.conf"
	fi
}

# The loader has to mark nextboot.conf as used.  If it cannot write to the disk, it
# starts a kernel that hangs again and again.  Let it try with another file: this
# returns only if that has worked.
check_loader() {
	[ ! -f $DB/loader-ok ] || return 0
	token=$(sed -n 's/^rpi5_update_probe="\(.*\)"$/\1/p' $PROBED 2> /dev/null)
	if [ -n "$token" ] && [ -f $PROBE ]; then
		# Only the loader changes YES to NO.
		first=$(head -1 $PROBED)
		case $first in
		'nextboot_enable="NO"'*) ;;
		*) [ "$(kenv -q rpi5_update_probe)" = "$token" ] ||
		    die "restart first (shutdown -r now), then run install again.  If you did, the boot loader does not read $PROBE"
		esac
		gone $PROBE && gone $PROBED || die "cannot remove $PROBE"
		case $first in
		'nextboot_enable="NO"'*) ;;
		*) die "the boot loader cannot write to this disk, so one bad kernel would be started for ever.  Nothing was installed" ;;
		esac
		date | write $DB/loader-ok || die "cannot write $DB/loader-ok"
		say "the boot loader can go back to the old kernel"
		return 0
	fi
	mkd $DB && mkd /boot/loader.conf.d &&
	    printf 'nextboot_enable="YES"\nrpi5_update_probe="%s"\n' \
	    "$(date +%s)" | write $PROBED &&
	    printf '# Test of rpi5-update, which removes this\nnextboot_conf="%s"\n' \
	    $PROBED | write $PROBE || die "cannot prepare the test of the boot loader"
	say "Nothing is installed yet.  The boot loader is tested first, once."
	say "Now: shutdown -r now"
	say "Then run this again: sh $self install"
	exit 0
}

# A setting that is read after our file would win.
check_loader_conf() {
	for f in /boot/loader.conf.local /boot/loader.conf.d/*.conf; do
		[ -f "$f" ] && [ "$f" != $CONF ] && [ "$f" != $PROBE ] || continue
		if grep -qE '^[[:space:]]*kernel[[:space:]]*=' "$f"; then
			die "$f sets kernel=, which gets in the way; remove that line"
		fi
	done
	if grep -qE '^[[:space:]]*(loader_conf_dirs|local_loader_conf_files|nextboot_conf|product_vars)[[:space:]]*=' \
	    /boot/loader.conf 2> /dev/null; then
		die "loader.conf changes where the loader reads its settings"
	fi
}

do_install() {
	cd "$(dirname "$self")" || exit 1
	[ -f SUMS ] && [ -f VERSION ] && [ -d kernel ] ||
	    die "run this in the unpacked package"
	say "checking the package"
	sha256sum --status -c SUMS || die "the package is damaged, copy it again"
	# Files of another package in the same directory
	[ "$(find . \( -type f -o -type l \) ! -name SUMS | sort)" = \
	    "$({ sed 's/^[0-9a-f]*  //' SUMS; cut -d ' ' -f 1 LINKS; } | sort)" ] ||
	    die "there are other files in $PWD.  Remove it and unpack the package again"
	while read -r path to; do
		[ "$(readlink "$path")" = "$to" ] || die "$path is damaged"
	done < LINKS
	new=$(value VERSION id); valid "$new" || die "bad id in VERSION"
	case $(uname -i) in RPI5*) ;; *) die "this is not a Raspberry Pi 5 kernel: $(uname -i)" ;; esac
	osrel=$(value VERSION osreldate)
	case $osrel in ""|*[!0-9]*) die "bad osreldate in VERSION" ;; esac
	[ "$osrel" -ge "$(uname -U)" ] ||
	    die "the kernel ($osrel) is older than the programs ($(uname -U))"
	[ -z "$pending" ] || die "$pending waits for \"confirm\" or \"cancel\""
	[ "$new" != "$current" ] || die "$new is installed already"
	gone $DB/undone
	! grep -qx "$new" $DB/*/prev 2> /dev/null ||
	    die "$new was used before; see rollback, or clean if that was done"
	if [ -f $DB/unproven ]; then
		! unproven new && ! unproven booting ||
		    die "restart first, and wait two minutes: the last update was not used yet"
		gone $DB/unproven	# of an interrupted command
	fi
	! is_running "$new" || die "this kernel is running"
	k=$(kdir "$new")
	check_loader_conf
	# The files are stored, and the old ones as well.
	need=$(du -skc kernel files files | tail -1 | cut -f 1)
	for f in /boot /var/db; do
		free=$(df -k $f | awk 'NR == 2 { print $4 }')
		[ "$free" -ge $((need + KEEP_KB)) ] ||
		    die "not enough space in $f: $((need / 1024)) MB needed, $((free / 1024)) MB free (see clean)"
	done
	check_loader

	say "installing the kernel in $k"
	drop "$new"
	mkd $DB && mkdir "$DB/$new" &&
	    cp -R files MODES OBSOLETE VERSION "$DB/$new/" &&
	    cp -R kernel "$k.part" && chown -R root:wheel "$k.part" "$DB/$new" &&
	    find "$k.part" -type d -exec chmod 755 {} + &&
	    find "$k.part" -type f -exec chmod 555 {} + ||
	    { drop "$new"; die "copying failed"; }
	# Read back what was copied.
	sed -n 's, \./kernel/, ./,p' SUMS > "$DB/$new/SUMS.kernel"
	grep ' \./files/' SUMS > "$DB/$new/SUMS.files"
	(cd "$k.part" && sha256sum --status -c "$DB/$new/SUMS.kernel") &&
	    (cd "$DB/$new" && sha256sum --status -c SUMS.files) &&
	    kldxref "$k.part" ||
	    { drop "$new"; die "the copy differs from the package"; }
	flush "$k.part" "$DB/$new" && mv "$k.part" "$k" &&
	    fsync "$k" /boot $DB || { drop "$new"; die "cannot finish $k"; }
	place rpi5-update.sh $TOOL 555 && place rpi5_update $RC 555 ||
	    die "cannot install $TOOL"
	echo "$new" | write $DB/pending || die "cannot write $DB/pending"
	one_boot "$new"
	sync
	say "installed $new, for the next boot only."
	say "Now: shutdown -r now"
	say "Then, if everything works: rpi5-update confirm"
}

# Saves what the update will replace.  Nothing was changed before "saved" exists.
save_files() {
	d=$DB/$1
	[ ! -f "$d/saved" ] || return 0
	valid "$1" && rm -rf "/var/db/rpi5-update/${1:?}/old" && mkdir "$d/old" &&
	    : > "$d/changed" && : > "$d/added" && : > "$d/removed" || return 1
	while read -r mode path; do
		t=/$path
		if [ -d "$t" ] && [ ! -L "$t" ]; then
			echo "$t is a directory" >&2; return 1
		elif [ -e "$t" ] || [ -L "$t" ]; then
			if [ ! -L "$t" ] && cmp -s "$d/files/$path" "$t" &&
			    [ "$(stat -f %Lp "$t")" = "$mode" ]; then
				continue
			fi
			mkdir -p "$(dirname "$d/old/$path")" &&
			    cp -Rp "$t" "$d/old/$path" &&
			    echo "$mode $path" >> "$d/changed" || return 1
		else
			echo "$mode $path" >> "$d/added" || return 1
		fi
	done < "$d/MODES"
	while read -r path; do
		[ -f "/$path" ] || continue
		mkdir -p "$(dirname "$d/old/$path")" &&
		    cp -Rp "/$path" "$d/old/$path" &&
		    echo "$path" >> "$d/removed" || return 1
	done < "$d/OBSOLETE"
	flush "$d" && fsync $DB && date | write "$d/saved"
}

apply_files() {
	d=$DB/$1
	cat "$d/changed" "$d/added" > "$d/todo" || return 1
	while read -r mode path; do
		place "$d/files/$path" "/$path" "$mode" || return 1
	done < "$d/todo"
	while read -r path; do
		gone "/${path:?}" || return 1
	done < "$d/removed"
}

# Puts the old files back.  Can be repeated.
restore_files() {
	d=$DB/$1
	[ -f "$d/saved" ] || return 0
	cat "$d/changed" "$d/added" > "$d/todo" || return 1
	while read -r mode path; do
		# of an interrupted command; in rc.d it would be started, too
		gone "/$path.rpi5new" || return 1
		# Keep what somebody has changed since then.
		if [ -f "/$path" ] && ! cmp -s "/$path" "$d/files/$path" &&
		    ! cmp -s "/$path" "$d/old/$path"; then
			mkd "$(dirname "$DB/edited/$1/$path")" &&
			    cp -p "/$path" "$DB/edited/$1/$path" &&
			    fsync "$DB/edited/$1/$path" || return 1
			say "/$path was changed, a copy is in $DB/edited/$1"
		fi
	done < "$d/todo"
	{ cut -d ' ' -f 2- "$d/changed"; cat "$d/removed"; } > "$d/todo" || return 1
	while read -r path; do
		mkd "$(dirname "/$path")" &&
		    cp -Rp "$d/old/$path" "/$path.rpi5new" &&
		    finish "/$path" || return 1
	done < "$d/todo"
	while read -r mode path; do
		gone "/${path:?}" || return 1
	done < "$d/added"
}

do_confirm() {
	[ -n "$pending" ] || die "there is no update to confirm"
	if [ "$current" != "$pending" ]; then
		is_running "$pending" ||
		    die "the new kernel is not running, but $(running).  To try it again: rpi5-update try"
		check_loader_conf
		say "replacing the files"
		save_files "$pending" ||
		    die "cannot save the old files, nothing was changed"
		apply_files "$pending" ||
		    die "cannot replace all files; run confirm again, or cancel"
		echo "${current:--}" | write "$DB/$pending/prev" ||
		    die "cannot write $DB/$pending/prev"
		echo "$pending new" | write $DB/unproven || die "cannot write $DB/unproven"
		select_kernel "$pending"
		echo "$pending" | write $DB/current || die "cannot write $DB/current"
	fi
	no_boot "$pending"
	gone $DB/pending || die "cannot remove $DB/pending"
	d=$DB/$pending
	say "$pending is the default now."
	say "files: $(wc -l < "$d/changed" | tr -d ' ') replaced, $(wc -l < "$d/added" | tr -d ' ') added, $(wc -l < "$d/removed" | tr -d ' ') removed.  Services use them after the next boot."
	say "Please restart soon.  If that boot does not finish, the update is undone."
	say "To go back: rpi5-update rollback"
}

do_try() {
	[ -n "$pending" ] || die "there is no update to try"
	one_boot "$pending"
	say "$pending is selected for the next boot only: shutdown -r now"
}

do_cancel() {
	[ -n "$pending" ] || die "there is no update to cancel"
	[ "$current" != "$pending" ] || die "it is confirmed already, use rollback"
	# An interrupted confirm may have changed these already.
	restore_files "$pending" || die "cannot put the old files back, try again"
	select_kernel "$current"
	no_boot "$pending"
	gone $DB/unproven || die "cannot remove $DB/unproven"
	! is_running "$pending" ||
	    die "its kernel is running.  Restart (shutdown -r now), then cancel again"
	gone $DB/pending || die "cannot remove $DB/pending"
	drop "$pending"
	sync
	say "$pending is removed."
}

do_rollback() {
	# confirm was interrupted at its very end
	if [ -n "$pending" ] && [ "$pending" = "$current" ]; then
		gone $DB/pending || die "cannot remove $DB/pending"
		pending=
	fi
	[ -z "$pending" ] || die "there is an update that is not confirmed, use cancel"
	[ -n "$current" ] || die "there is no confirmed update.  If a rollback was interrupted, it is complete: restart"
	prev=$(cat "$DB/$current/prev") || die "$DB/$current is damaged"
	if [ "$prev" = - ]; then
		prev=
	else
		valid "$prev" || die "$DB/$current/prev is damaged"
		[ -f "$(kdir "$prev")/kernel" ] || die "$(kdir "$prev") is not there any more"
	fi
	# The kernel comes first, in case that the files make trouble.
	select_kernel "$prev"
	restore_files "$current" || die "cannot put the old files back, try again"
	no_boot "$current"
	if [ -n "$prev" ]; then
		echo "$prev" | write $DB/current || die "cannot write $DB/current"
	else
		gone $DB/current || die "cannot remove $DB/current"
	fi
	gone $DB/unproven || die "cannot remove $DB/unproven"
	say "The default is ${prev:-the kernel of loader.conf} again.  Now: shutdown -r now"
}

# For the service rpi5_update.  Early in a boot: has the last one finished?
do_boot() {
	# The boot of another kernel says nothing.
	[ -n "$current" ] && is_running "$current" || return 0
	if unproven new; then
		echo "$current booting" | write $DB/unproven
	elif unproven booting; then
		say "rpi5-update: the last boot did not finish, going back"
		date | write $DB/undone
		[ "$pending" = "$current" ] || pending=
		do_rollback
	fi
}

# After a boot.  "new" stays: that is the restart after confirm itself.
do_booted() {
	! unproven booting || gone $DB/unproven
}

do_status() {
	[ "$current" != bad ] || { say "$DB/current is damaged"; current=; }
	[ "$pending" != bad ] || { say "$DB/pending is damaged"; pending=; }
	say "running:   $(running) ($(uname -v | cut -d : -f 1))"
	if [ -n "$current" ]; then
		prev=$(cat "$DB/$current/prev" 2> /dev/null)
		[ "$prev" != - ] || prev="the kernel of loader.conf"
		say "default:   $current ($(value "$DB/$current/VERSION" conf)), before that: $prev"
	else
		say "default:   the kernel of loader.conf"
	fi
	if [ -n "$pending" ]; then
		if is_running "$pending"; then
			say "pending:   $pending, running now.  To keep it: rpi5-update confirm"
		elif grep -q '^nextboot_enable="YES"' /boot/nextboot.conf 2> /dev/null &&
		    grep -q "^kernel=\"kernel.$pending\"" /boot/nextboot.conf; then
			say "pending:   $pending, starts at the next boot"
		else
			say "pending:   $pending, not running.  Use try or cancel"
		fi
	fi
	[ -z "$current" ] || [ -n "$pending" ] || grep -qs "^kernel=\"kernel.$current\"" $CONF ||
	    say "note:      a rollback was interrupted, run rpi5-update rollback again"
	! unproven new && ! unproven booting ||
	    say "note:      the first boot after confirm has not finished yet"
	[ ! -f $DB/undone ] ||
	    say "note:      an update was undone because a boot did not finish: $(cat $DB/undone)"
	say "programs:  $(freebsd-version -u), not updated by this script"
	say "free:      $(df -h /boot | awk 'NR == 2 { print $4 }')"
}

do_clean() {
	prev=
	[ -z "$current" ] || prev=$(cat "$DB/$current/prev") ||
	    die "$DB/$current is damaged"
	found=0
	for i in $(ls $DB; ls /boot | sed -n 's/^kernel\.\(2[-0-9a-f]*\)$/\1/p; s/^kernel\.\(2[-0-9a-f]*\)\.part$/\1/p'); do
		valid "$i" || continue
		[ -e "$(kdir "$i")" ] || [ -e "$(kdir "$i").part" ] || [ -e "$DB/$i" ] || continue
		case $i in "$current"|"$pending"|"$prev") continue ;; esac
		! is_running "$i" || continue
		found=1
		if [ "${1:-}" = yes ]; then
			drop "$i" && say "removed $i"
		else
			say "not needed: $(kdir "$i"), $DB/$i"
		fi
	done
	if [ $found = 0 ]; then
		say "nothing to remove"
	elif [ "${1:-}" != yes ]; then
		say "To remove them: rpi5-update clean yes"
	fi
}

cmd=$1; shift
case $cmd:$# in
clean:1) [ "$1" = yes ] || usage ;;
*:0) ;;
*) usage ;;
esac
current=$(state current); pending=$(state pending)
if [ $cmd != status ]; then
	[ "$current" != bad ] || die "$DB/current is damaged"
	[ "$pending" != bad ] || die "$DB/pending is damaged"
fi
case $cmd in
install|try|confirm|cancel|rollback|status|boot|booted) do_$cmd ;;
clean) do_clean "$@" ;;
*) usage ;;
esac
