#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Extended attributes and ACLs. For scripts/qemu-xfstests.sh, which runs it in a
# VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/xattr.sh
set -u
DEV=/dev/vda M=/mnt/test
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
remount() { umount $M && mount -t advfs $DEV $M || { fail remount; exit 1; }; }
value() { head -c "$1" /dev/zero | tr '\0' "$2"; }
check() { # file, name, size, character
	[ "$(getfattr --absolute-names --only-values -n "$2" "$1" 2>/dev/null)" = "$(value "$3" "$4")" ] ||
	    fail "$2 of $1 is not $3 times $4"
}

mount -t advfs $DEV $M || exit 1
: > $M/f

# Every length around the borders between small and long entries and between
# mcells. The name takes 16 bytes.
echo "== lengths"
for n in 0 1 7 8 9 111 112 113 114 115 120 121 219 220 221 228 471 472 473 480 \
    723 724 725 1200 1285 1292 1500 1528; do
	setfattr -n user.len$n -v "$(value $n x)" $M/f || fail "set of $n bytes"
	check $M/f user.len$n $n x
done
setfattr -n user.big -v "$(value 1529 x)" $M/f 2>/dev/null && fail "1529 bytes fit"
remount
for n in 0 1 7 8 9 111 112 113 114 115 120 121 219 220 221 228 471 472 473 480 \
    723 724 725 1200 1285 1292 1500 1528; do
	check $M/f user.len$n $n x
done
[ "$(getfattr --absolute-names $M/f | grep -c '^user')" = 28 ] || fail "not 28 names"

echo "== replace and remove"
for n in 1500 1 700 100 1528 0; do
	setfattr -n user.len9 -v "$(value $n y)" $M/f || fail "replace with $n bytes"
	check $M/f user.len9 $n y
	check $M/f user.len8 8 x
	check $M/f user.len111 111 x
done
setfattr -n user.len9 -v "$(value 9 x)" $M/f
for n in 1528 0 219 1; do
	setfattr -x user.len$n $M/f || fail "remove of $n"
	getfattr -n user.len$n $M/f >/dev/null 2>&1 && fail "len$n is still there"
done
[ "$(getfattr --absolute-names $M/f | grep -c '^user')" = 24 ] || fail "not 24 names"
remount
check $M/f user.len1500 1500 x

echo "== many, and delete the file"
: > $M/g
sync -f $M
for ((n = 0; n < 500; n++)); do setfattr -n user.a$n -v "value $n" $M/g || { fail "attribute $n"; break; }; done
[ "$(getfattr --absolute-names $M/g | grep -c '^user')" = 500 ] || fail "not 500 names"
[ "$(getfattr --absolute-names --only-values -n user.a250 $M/g)" = "value 250" ] || fail "a250"
rm $M/g
sync -f $M

echo "== ACLs"
mkdir $M/d
setfacl -m d:u:2000:rwx,d:g:2001:r-x $M/d || fail "default ACL"
mkdir $M/d/sub
(umask 077; : > $M/d/file; mknod $M/d/null c 1 3; mkfifo $M/d/pipe)
remount
getfacl -n $M/d/sub 2>/dev/null | grep -q '^default:user:2000:rwx' || fail "sub has no default ACL"
for f in file null pipe; do
	getfacl -n $M/d/$f 2>/dev/null | grep -q '^user:2000:rwx' || fail "$f has no ACL"
	[ "$(stat -c %A $M/d/$f | cut -c2-10)" = "rw-rw-r--" ] || fail "mode of $f: $(stat -c %A $M/d/$f)"
done
chmod 640 $M/d/file
getfacl -n $M/d/file 2>/dev/null | grep -q '^mask::r--' || fail "chmod does not change the mask"
setfacl -b $M/d/file || fail "remove ACL"
getfacl -n $M/d/file 2>/dev/null | grep -q 'user:2000' && fail "ACL is still there"
[ "$(cat $M/d/null | wc -c)" = 0 ] || fail "device"

echo "== security"
cp /bin/true $M/true
setfattr -n security.capability -v 0x0100000200200000000000000000000000000000 $M/true || fail "capability"
echo >> $M/true
getfattr -n security.capability $M/true >/dev/null 2>&1 && fail "write keeps the capability"

umount $M
/opt/advfs/fsck_advfs $DEV > /tmp/fsck.log 2>&1 || { fail fsck; grep -v "^ *OK" /tmp/fsck.log | head -n 20; }
echo "$bad failures"
[ $bad = 0 ]
