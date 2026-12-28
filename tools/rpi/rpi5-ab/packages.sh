# Functions for build-image.sh -A -P, which reads this file: official packages in
# the image.  pkg(8) installs them into the system of the image, in a virtual
# machine that is thrown away, because their scripts are programs for FreeBSD.
# The result is kept next to the packages and used again for the same ones.

packages() {	# DIR
	pa=$HERE/rpi5-ab pk=$work/pk
	mkdir "$pk" "$pk/in" "$pk/out"
	echo "checking the packages"
	set=$(python3 -I "$pa/packages.py" link "$1" "$pk/in") || exit 1
	version=$(awk '$1 == "#define" && $2 == "__FreeBSD_version" { print $3 }' "$SRC/sys/sys/param.h")
	set=$set-$version-$(shasum -a 256 "$pa/packages-vm.sh" | cut -c1-8)
	made=$1/installed-$set.tar.zst
	[ -s "$made" ] || packages_vm "$made"
	python3 -I "$pa/packages.py" unpack "$made" "$pk/out" "$dest" ||
	    die "cannot unpack $made"
	cat "$pk/out/METALOG.tree" >> "$meta"
	for f in master.passwd group; do
		cat "$pk/out/$f" >> "$dest/etc/$f"
	done
	while read -r g u; do
		awk -F: -v OFS=: -v g="$g" -v u="$u" \
		    '$1 == g { $4 = $4 ($4 == "" ? "" : ",") u } { print }' \
		    "$dest/etc/group" > "$work/t" && cat "$work/t" > "$dest/etc/group"
	done < "$pk/out/members"
	"$tools/pwd_mkdb" -i -p -d "$dest/etc" "$dest/etc/master.passwd"
	dir usr/local/share 0755
	dir usr/local/share/rpi5-ab 0755
	cp "$pk/out/var.mtree" "$dest/usr/local/share/rpi5-ab/var.mtree"
	put usr/local/share/rpi5-ab/var.mtree 0444
	cat >> "$dest/etc/defaults/periodic.conf" <<'EOF'

# The data base of the packages is read-only, these would write there.  Instead:
# pkg audit -F -f /var/tmp/vuln.xml
security_status_pkgaudit_enable="NO"
security_status_baseaudit_enable="NO"
EOF
}

packages_vm() {	# RESULT
	qemu=$(command -v qemu-system-aarch64) || die "-P needs qemu-system-aarch64"
	uefi=$(dirname "$(dirname "$(realpath "$qemu")")")/share/qemu
	uefi=$uefi/edk2-aarch64-code.fd
	[ -s "$uefi" ] || die "no $uefi"
	accel="-accel tcg -cpu cortex-a76"
	[ "$(uname -sm)" != "Darwin arm64" ] || accel="-accel hvf -cpu host"

	echo "installing the packages in a virtual machine"
	{
		LC_ALL=C sort -u "$meta" | sed -E 's/ (size|time)=[^ ]*//g'
		echo "./packages-vm.sh type=file uid=0 gid=0 mode=0555" \
		    "contents=$pa/packages-vm.sh"
	} > "$dest/METALOG"
	(cd "$dest" && "$makefs" -t ffs -D -N "$dest/etc" -B little -s 12g \
	    -f 400000 -Z -o version=2,bsize=32768,fsize=4096,label=rootfs \
	    "$pk/root.ufs" METALOG) >> "$log" 2>&1 || die "makefs failed, see $log"
	"$makefs" -t ffs -B little -o version=2 "$pk/in.ufs" "$pk/in" \
	    >> "$log" 2>&1 || die "makefs failed, see $log"
	mkdir -p "$pk/efi/EFI/BOOT" "$pk/efi/EFI/FREEBSD"
	cp "$dest/boot/loader_lua.efi" "$pk/efi/EFI/BOOT/bootaa64.efi"
	cat > "$pk/efi/EFI/FREEBSD/LOADER.ENV" <<'EOF'
init_script=/packages-vm.sh
vfs.root.mountfrom=ufs:/dev/ufs/rootfs
vfs.mountroot.noask=1
autoboot_delay=-1
debug.debugger_on_panic=0
EOF
	"$makefs" -t msdos -s 64m -o fat_type=32,sectors_per_cluster=1 \
	    "$pk/efi.fat" "$pk/efi" >> "$log" 2>&1 || die "makefs failed, see $log"
	"$tools/mkimg" -s gpt -p efi:="$pk/efi.fat" -p freebsd-ufs:="$pk/root.ufs" \
	    -o "$pk/disk" >> "$log" 2>&1 || die "mkimg failed, see $log"
	rm "$pk/root.ufs"
	truncate -s 6g "$pk/result"
	"$qemu" -M virt,gic-version=3,acpi=off $accel -smp 4 -m 4096 \
	    -display none -monitor none -serial "file:$pk/console" -nic none \
	    -drive "if=pflash,format=raw,readonly=on,file=$uefi" \
	    -drive "if=none,id=a,format=raw,cache=unsafe,file=$pk/disk" \
	    -device virtio-blk-pci,drive=a \
	    -drive "if=none,id=b,format=raw,readonly=on,file=$pk/in.ufs" \
	    -device virtio-blk-pci,drive=b \
	    -drive "if=none,id=c,format=raw,cache=unsafe,file=$pk/result" \
	    -device virtio-blk-pci,drive=c < /dev/null >> "$log" 2>&1 &
	vm=$!
	trap 'kill $vm 2> /dev/null; exit 1' HUP INT TERM
	i=0
	while kill -0 $vm 2> /dev/null && [ $i -lt ${VM_LIMIT:-900} ]; do
		sleep 1
		i=$((i + 1))
	done
	kill $vm 2> /dev/null && echo "the virtual machine did not end" >> "$log"
	wait $vm 2> /dev/null || :
	trap 'exit 1' HUP INT TERM
	tr -d '\r' < "$pk/console" >> "$log"
	grep -a '^packages-vm: ' "$pk/console" | tr -d '\r' || :
	grep -aq '^packages-vm: OK' "$pk/console" ||
	    die "installing the packages failed, see $log"
	rm "$pk/disk"
	python3 -I - "$pk/result" "$1" <<'EOF' || die "a bad result, see $log"
import hashlib, os, re, sys
with open(sys.argv[1], 'rb') as f:
    size, sha = re.match(rb'size=(\d+) sha256=(\w+) ', f.read(512)).groups()
    f.seek(1 << 20)
    data = f.read(int(size))
if hashlib.sha256(data).hexdigest() != sha.decode():
    sys.exit('wrong checksum')
with open(sys.argv[2] + '.new', 'wb') as f:
    f.write(data)
os.rename(sys.argv[2] + '.new', sys.argv[2])
EOF
	rm "$pk/result"
}
