#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The kernel reads new volumes of mkfs_advfs -T.  For scripts/qemu-xfstests.sh.
set -u
D=/dev/vda M=/mnt/test
umount $M 2>/dev/null
n=0
fail() { echo "FAIL: $*"; exit 1; }
for args in "" "-s 8m" "-l 16m -f a-longer-name"; do
	# shellcheck disable=SC2086
	/opt/advfs/mkfs_advfs -F -T $args $D || fail "mkfs_advfs -T $args"
	mount -t advfs -o ro $D $M || fail "mount after mkfs_advfs -T $args"
	got=$(cd $M && stat -c '%n %a %u %g %h %s' . .tags quota.user quota.group)
	want='. 755 0 0 3 8192
.tags 700 0 0 2 8192
quota.user 640 0 20 1 8192
quota.group 640 0 20 1 8192'
	[ "$got" = "$want" ] || fail "mkfs_advfs -T $args has: $got"
	cat $M/quota.user $M/quota.group >/dev/null || fail "read"
	echo $M/* | grep -q "quota.group $M/quota.user" || fail "ls"
	df $M
	umount $M || fail "umount"
	n=$((n + 1))
done
echo "PASS: $n volumes"
