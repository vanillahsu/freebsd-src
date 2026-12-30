# Functions for build-image.sh -A, which reads this file.  They change the tree
# of the image to a read-only system and write the partitions for two of them,
# see docs/specs/ab-update.md.

# copy_tree FROM TO: the files, and their lines in the list
copy_tree() {
	mkdir -p "$dest/${2%/*}"
	cp -Rp "$dest/$1" "$dest/$2"
	grep -E "^\./$1[ /]" "$meta" | sed "s,^\./$1,./$2," >> "$meta.add"
}
drop_tree() {
	rm -rf "${dest:?}/${1:?}"
	grep -vE "^\./$1[ /]" "$meta" > "$meta.new"
	mv "$meta.new" "$meta"
}

ab_root() {
	a=$HERE/rpi5-ab
	# The partitions are made by "early", without a change to the system.
	drop_tree firstboot
	sed -i.bak '/^growfs_enable/d' "$dest/etc/rc.conf"
	rm "$dest/etc/rc.conf.bak"

	cp "$a/vendor.conf" "$dest/etc/defaults/vendor.conf"
	put etc/defaults/vendor.conf 0444
	for f in rpi5_etc rpi5_sys rpi5_ab; do
		cp "$a/$f" "$dest/etc/rc.d/$f"
		put etc/rc.d/$f 0555
	done
	for f in sbin/rpi5-etc sbin/rpi5-ab libexec/rpi5-ab.subr; do
		cp "$a/${f#*/}" "$dest/usr/local/$f"
		put usr/local/$f 0555
	done
	tool tools/rpi/rpi5-tryboot tryboot usr/local/libexec/rpi5-tryboot
	id=$(date -u +%Y%m%d-%H%M%S)-$(git -C "$SRC" rev-parse --short=11 HEAD)
	[ -z "$(git -C "$SRC" status --porcelain)" ] || id=$id-dirty
	dir usr/local/share 0755
	dir usr/local/share/rpi5-ab 0755
	# Everything else there belongs to the user, updates keep it.
	(cd "$dest/boot/firmware" && find . ! -type d | LC_ALL=C sort) \
	    > "$dest/usr/local/share/rpi5-ab/firmware.list" ||
	    die "cannot list /boot/firmware"
	put usr/local/share/rpi5-ab/firmware.list 0444
	awk '/^# Nothing here was tested|^# Change one of these/ { next }
	    /^# On, because/ { print "# Own lines belong into loader.conf.local, updates keep that file.\n" }
	    /^#[a-z]/ { print >> own; next } { print }' own="$work/own" \
	    "$dest/boot/loader.conf" > "$work/t"
	cat "$work/t" > "$dest/boot/loader.conf"
	cp "$dest/boot/loader.conf" "$dest/usr/local/share/rpi5-ab/loader.conf"
	put usr/local/share/rpi5-ab/loader.conf 0444
	{
		echo "# Your lines for loader.conf.  Copy this file to /boot/loader.conf.local"
		echo "# (first: mount -uw /, then: mount -ur /) and change one at a time."
		cat "$work/own"
	} > "$dest/usr/local/share/rpi5-ab/loader.conf.sample"
	put usr/local/share/rpi5-ab/loader.conf.sample 0444
	echo "id=$id" > "$dest/usr/local/share/rpi5-ab/VERSION"
	: > "$work/signers"
	if [ -n "$sign" ]; then
		grep -vE '^[[:space:]]*(#|$)' "$sign" | while read -r t k _; do
			echo "rpi5-ab namespaces=\"rpi5-ab-update\" $t $k"
		done > "$dest/usr/local/share/rpi5-ab/allowed_signers"
		put usr/local/share/rpi5-ab/allowed_signers 0444
		ssh-keygen -lf "$sign" | awk '{ print "signer=" $2 }' > "$work/signers"
		[ "$(grep -c '^signer=SHA256:' "$work/signers")" = \
		    "$(grep -c . "$dest/usr/local/share/rpi5-ab/allowed_signers")" ] ||
		    die "cannot read the keys in $sign"
		cat "$work/signers" >> "$dest/usr/local/share/rpi5-ab/VERSION"
	fi
	put usr/local/share/rpi5-ab/VERSION 0444
	echo '*/5 * * * * root /usr/local/sbin/rpi5-etc cron' \
	    > "$dest/etc/cron.d/rpi5-etc"
	put etc/cron.d/rpi5-etc 0644
	echo "# Written at each boot by /conf/default/etc/extract" > "$dest/etc/fstab"

	# The settings of packages are in the memory file system, too.
	: > "$meta.add"
	copy_tree usr/local/etc etc/local
	cat "$meta.add" >> "$meta"
	drop_tree usr/local/etc
	ln -s ../../etc/local "$dest/usr/local/etc"
	echo "./usr/local/etc type=link uname=root gname=wheel mode=0755" \
	    "link=../../etc/local" >> "$meta"

	# rc.initdiskless(8) fills /etc from here ...
	for d in conf conf/base conf/default conf/default/etc conf/data data; do
		dir $d 0755
	done
	: > "$meta.add"
	copy_tree etc conf/base/etc
	[ -d "$dest/home" ] || dir home 0755
	# ... and these are the first contents of the data partition.
	for d in var home root; do
		[ ! -d "$dest/$d" ] || copy_tree $d conf/data/$d
	done
	cat "$meta.add" >> "$meta"
	rm "$meta.add"
	echo 65536 > "$dest/conf/base/etc/md_size"
	put conf/base/etc/md_size 0444
	cp "$a/early" "$dest/conf/default/etc/extract"
	put conf/default/etc/extract 0555
	# Not in conf/base: after single-user mode, /etc must stay as it is.
	: > "$dest/etc/diskless"
	put etc/diskless 0444
}

# ab_slot LETTER PARTITION: the boot files of one system in $work/fat-LETTER
ab_slot() {
	f=$work/fat-$1
	cp -R "$fat" "$f"
	# The user can change this one, updates keep it.
	{
		echo "# Own lines for config.txt, updates keep this file"
		sed -n '/^# Uncomment what you use/,$p' "$fat/config.txt"
	} > "$f/config.user.txt"
	rm -f "$f/u-boot.bin"
	for s in a:2 b:3; do
		[ -s "$fat/u-boot.bin" ] || continue
		python3 -I "$HERE/rpi5-u-boot-fix/patch-u-boot.py" \
		    "$fat/u-boot.bin" "$f/u-boot-${s%:*}.bin" ${s#*:} ||
		    die "cannot patch u-boot.bin"
	done
	sed "s/^kernel=.*/kernel=u-boot-$1.bin/" "$fat/config.txt" |
	    sed '/^# Uncomment what you use/,$d' > "$f/config.txt"
	printf '# Own lines belong into config.user.txt\n[all]\ninclude config.user.txt\n' \
	    >> "$f/config.txt"
	cp "$f/config.txt" "$f/config.orig"
	grep -q "^kernel=u-boot-$1.bin" "$f/config.txt" || die "no kernel= in config.txt"
	mkdir -p "$f/EFI/FREEBSD"
	l=a
	[ $1 = a ] || l=d
	# Only name=value.  Each failure of a start ends in a restart, because the
	# firmware goes back to the other system then.
	cat > "$f/EFI/FREEBSD/LOADER.ENV" <<EOF
rootdev=disk0s4$l:
vfs.root.mountfrom=ufs:/dev/mmcsd0s4$l
vfs.root.mountfrom.options=ro
vfs.mountroot.noask=1
debug.debugger_on_panic=0
kern.panic_reboot_wait_time=0
boot_fail_reset=10
rpi_slot=$1
EOF
}

fat32() {
	"$makefs" -t msdos -s $1 \
	    -o fat_type=32,sectors_per_cluster=1,volume_label=$2 \
	    "$work/$3.img" "$work/$3" >> "$log" 2>&1 ||
	    die "makefs (FAT) failed, see $log"
}

# The same system as a package for "rpi5-ab install"
ab_update() {
	p=$work/pkg/rpi5-ab-update
	mkdir "$work/pkg"
	mkdir "$p"
	ab_slot b
	cp -R "$work/fat-a" "$p/boot"
	rm "$p/boot/config.txt" "$p/boot/config.orig" "$p/boot/config.user.txt" \
	    "$p/boot/EFI/FREEBSD/LOADER.ENV"
	rmdir "$p/boot/EFI/FREEBSD"
	for s in a b; do
		cp "$work/fat-$s/config.txt" "$p/config-$s.txt"
		cp "$work/fat-$s/EFI/FREEBSD/LOADER.ENV" "$p/loader-$s.env"
	done
	cat > "$p/VERSION" <<EOF
layout=1
id=$id
size=$(wc -c < "$work/ufs.img" | tr -d ' ')
sha256=$(shasum -a 256 "$work/ufs.img" | cut -d' ' -f1)
EOF
	cat "$work/signers" >> "$p/VERSION"
	if command -v zstd > /dev/null 2>&1; then
		zstd -q -T0 -3 -c "$work/ufs.img" > "$p/system.ufs.zst" ||
		    die "zstd failed"
	else
		gzip -6 -n -c "$work/ufs.img" > "$p/system.ufs.gz" ||
		    die "gzip failed"
	fi
	(cd "$p" && find . -type f ! -name SUMS | LC_ALL=C sort |
	    while read -r f; do shasum -a 256 "$f"; done) > "$work/SUMS"
	mv "$work/SUMS" "$p/SUMS"
	u=${out%.img}-update.tar
	COPYFILE_DISABLE=1 tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 \
	    --uname root --gname wheel -cf "$u.new" -C "$work/pkg" rpi5-ab-update ||
	    die "cannot write $u"
	mv "$u.new" "$u"
	ls -l "$u"
}

ab_image() {
	mkdir "$work/select" "$work/fat-empty"
	cat > "$work/select/autoboot.txt" <<'EOF'
[all]
tryboot_a_b=1
boot_partition=2
[tryboot]
boot_partition=3
EOF
	ab_slot a
	# The first update fills the other one.
	fat32 64m SELECT select
	fat32 128m BOOTA fat-a
	fat32 128m BOOTB fat-empty
	"$tools/mkimg" -s bsd -P 4096 -p freebsd-ufs:="$work/ufs.img":64k \
	    -o "$work/bsd.img" >> "$log" 2>&1 || die "mkimg failed, see $log"
	"$tools/mkimg" -s mbr -a 1 -P 4096 -p fat32lba:="$work/select.img":1m \
	    -p fat32lba:="$work/fat-a.img" -p fat32lba:="$work/fat-empty.img" \
	    -p freebsd:="$work/bsd.img" -o "$out" >> "$log" 2>&1 ||
	    die "mkimg failed, see $log"
	ls -l "$out"
	ab_update
	[ $boots = yes ] || echo "WARNING: $bootdir is not complete" >&2
}
