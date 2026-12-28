#!/bin/sh
# Runs in a virtual machine in place of /etc/rc, see packages.sh: installs the
# packages into the system there and writes what is new to the third disk.
PATH=/sbin:/bin:/usr/sbin:/usr/bin
umask 022
end() {
	echo "packages-vm: $*"
	sync
	mount -ur / || mount -fur /
	halt -lnpq
	sleep 60
}
mount -uw / && mount -t tmpfs tmpfs /tmp && mount -t ufs -o ro /dev/vtbd1 /mnt ||
    end "FAILED: mount"
hostname packages

# One line for each path, in the order of comm(1)
state() {
	(cd / && for d in etc usr/local var; do
		mtree -c -x -n -k type,mode,uid,gid,link,size,sha256digest -p $d |
		    mtree -C -k type,mode,uid,gid,link,size,sha256digest |
		    sed "s,^\./*,$d/,"
	done) | LC_ALL=C sort
}
state > /tmp/before
cp /etc/master.passwd /etc/group /tmp/
[ $(wc -l < /tmp/before) -gt 500 ] || end "FAILED: the list of the files"

tar -xOf /mnt/pkg-[0-9]*.pkg /usr/local/sbin/pkg-static > /tmp/pkg-static &&
    chmod 755 /tmp/pkg-static || end "FAILED: pkg"
export ASSUME_ALWAYS_YES=yes
# The others are found in the same directory, and marked as dependencies.
(cd /mnt && /tmp/pkg-static add $(cat ROOTS)) > /tmp/log 2>&1 || {
	tail -30 /tmp/log
	end "FAILED: pkg add"
}
have=$(/tmp/pkg-static info -q | wc -l)
[ $have = $(ls /mnt/*.pkg | wc -l) ] || end "FAILED: only $have packages"
# pkg goes on after these
grep -E 'script (failed|terminated)|Failed to execute lua|Cannot run script' \
    /tmp/log && end "FAILED: a script of a package"
grep -iE 'error|fail|not found|cannot|warning' /tmp/log
# -s: the checksums of all files, -d: dependencies
/tmp/pkg-static check -sdaq || end "FAILED: pkg check"

# Without what belongs to a run of the system
rm -rf /var/db/pkg/*.lock /var/lib/dbus/machine-id
state > /tmp/after
mkdir /out /out/ACCOUNTS || end "FAILED: /out"
LC_ALL=C comm -13 /tmp/before /tmp/after | cut -d' ' -f1 |
    grep -vE '^etc/(master\.passwd|passwd|group|pwd\.db|spwd\.db)$' > /out/NEW
LC_ALL=C comm -23 /tmp/before /tmp/after | cut -d' ' -f1 | sort > /tmp/gone
# New accounts, and new members of the groups that are there: "group user"
awk -F: 'FNR == NR { old[$1] = $0; next } old[$1] != $0' \
    /tmp/master.passwd /etc/master.passwd > /out/ACCOUNTS/master.passwd
: > /out/ACCOUNTS/members
awk -F: 'FNR == NR { if (/^[^#]/) old[$1] = $0; next }
    /^#/ { next }
    !($1 in old) { print; next }
    old[$1] == $0 { next }
    index($0, old[$1]) == 1 {
	n = split(substr($0, length(old[$1]) + 1), m, ",")
	for (i = 1; i <= n; i++)
		if (m[i] != "") print $1, m[i] > "/out/ACCOUNTS/members"
	next
    }
    { print $1 ": changed" > "/dev/stderr"; exit 1 }' \
    /tmp/group /etc/group > /out/ACCOUNTS/group || end "FAILED: a changed group"
for f in master.passwd group; do
	cut -d: -f1-3 /tmp/$f | grep -v '^#' | while read -r l; do
		cut -d: -f1-3 /etc/$f | grep -qxF -- "$l" || echo "$l"
	done | grep . && end "FAILED: a changed account"
	cut -d: -f1 /out/ACCOUNTS/$f | while read -r l; do
		! grep "^$l:" /tmp/$f || echo
	done | grep . && end "FAILED: a changed account"
done
tar --format pax -cf - -C /out NEW ACCOUNTS -C / usr/local var |
    zstd -q -3 -T0 > /out/tar || end "FAILED: tar"
size=$(stat -f %z /out/tar)
dd if=/out/tar of=/dev/vtbd2 bs=1m seek=1 conv=sync status=none || end "FAILED: dd"
echo "size=$size sha256=$(sha256 -q /out/tar) osversion=$(uname -U)" |
    dd of=/dev/vtbd2 bs=512 conv=sync status=none || end "FAILED: dd"
end "OK: $have packages, $(wc -l < /out/NEW) paths"
