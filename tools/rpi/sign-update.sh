#!/bin/sh
# Signs an update for rpi5-ab with an SSH key, in place.  The board takes it when
# its running system was made with the public key: build-image.sh -A -S key.pub.
# Make a key for this purpose only, with a passphrase:
#	ssh-keygen -t ed25519 -f ~/.ssh/rpi5-update
#
# usage: sign-update.sh [-f] key update.tar
#   key  the private key, or the .pub when ssh-agent(1) has the private one
#   -f   also when the new system would not take the next update from this key
set -eu
umask 077
die() { echo "sign-update.sh: $*" >&2; exit 1; }
usage() { sed -n '/^# usage/,/^#   -f/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
force=no
while getopts f opt; do
	case $opt in f) force=yes ;; *) usage ;; esac
done
shift $((OPTIND - 1))
[ $# = 2 ] || usage
key=$1 file=$2
[ -r "$key" ] || die "cannot read $key"
[ -f "$file" ] || die "there is no $file"
file=$(realpath "$file")	# not a link to it
export COPYFILE_DISABLE=1

work=$(mktemp -d "$file.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
mkdir "$work/x"
tar -xf "$file" -C "$work/x" || die "cannot read $file"
u=$work/x/rpi5-ab-update
[ -f "$u/SUMS" ] && [ -f "$u/VERSION" ] || die "$file is not an update for rpi5-ab"
(cd "$u" && find . -type f ! -path ./SUMS | LC_ALL=C sort) > "$work/have"
sed 's/^[0-9a-f]*  //' "$u/SUMS" | LC_ALL=C sort | cmp -s - "$work/have" &&
    (cd "$u" && shasum -a 256 -c SUMS > /dev/null 2>&1) || die "$file is damaged"

print=$(ssh-keygen -lf "$key" | awk '{ print $2 }')
[ -n "$print" ] || die "cannot read $key"
if ! grep -qxF "signer=$print" "$u/VERSION" && [ $force = no ]; then
	die "the system in this update was not made with -S and this key
($print), so it would not ask for its signature.
Make it with build-image.sh -A -S, or use -f."
fi
# Signed by this key already: the file stays as it is, so that update-board.sh
# can go on with a transfer.
if [ -f "$work/x/rpi5-ab-update.sig" ] && ssh-keygen -Y check-novalidate \
    -n rpi5-ab-update -s "$work/x/rpi5-ab-update.sig" < "$u/SUMS" 2> /dev/null |
    grep -qF " key $print"; then
	echo "$(sed -n 's/^id=//p' "$u/VERSION") is signed with $print already"
	exit 0
fi
ssh-keygen -q -Y sign -f "$key" -n rpi5-ab-update "$u/SUMS" || die "not signed"
mv "$u/SUMS.sig" "$work/rpi5-ab-update.sig"
chmod 644 "$work/rpi5-ab-update.sig"
# Outside of the directory: systems from before the signatures ignore it there.
tar -cf "$work/new" --exclude rpi5-ab-update.sig "@$file"
tar --no-mac-metadata --no-xattrs --uid 0 --gid 0 --uname root --gname wheel \
    -rf "$work/new" -C "$work" rpi5-ab-update.sig
chmod 644 "$work/new"
mv "$work/new" "$file"
echo "signed $(sed -n 's/^id=//p' "$u/VERSION") with $print"
