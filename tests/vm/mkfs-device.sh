#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# mkfs_advfs on a block device: what it refuses, and what it leaves behind.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/mkfs-device.sh
set -u
DEV=/dev/vda M=/mnt/test MKFS=/opt/advfs/mkfs_advfs
SIZE=$(blockdev --getsize64 $DEV)
fails=0

check() { # what, wanted exit status, command...
	local what=$1 want=$2 rc=0
	shift 2
	"$@" </dev/null >/tmp/out 2>&1 || rc=$?
	if [ $rc = "$want" ]; then
		echo "ok: $what"
	else
		echo "FAIL: $what: exit status $rc"
		cat /tmp/out
		fails=$((fails + 1))
	fi
}
put() { # string, offset
	printf "$1" | dd of=$DEV bs=64k oflag=seek_bytes seek="$2" conv=fsync 2>/dev/null
}
clear_all() { # where the tests write
	dd if=/dev/zero of=$DEV bs=1M count=8 conv=fsync 2>/dev/null
	dd if=/dev/zero of=$DEV bs=1M oflag=seek_bytes seek=$((SIZE - 1048576)) \
		count=1 conv=fsync 2>/dev/null
}
is_at() { # string, offset
	[ "$(dd if=$DEV bs=64k iflag=skip_bytes,count_bytes skip="$2" \
		count=${#1} 2>/dev/null)" = "$1" ]
}

# Zeros in all places that it looks at
at=1048576
while [ $at -lt "$SIZE" ]; do
	dd if=/dev/zero of=$DEV bs=256k count=1 oflag=seek_bytes seek=$at 2>/dev/null
	at=$((at * 2))
done
clear_all
check "an empty device" 0 $MKFS $DEV
check "an AdvFS volume needs -F" 1 $MKFS $DEV
check "-F replaces it" 0 $MKFS -F $DEV
check "the volume can be mounted" 0 mount -t advfs $DEV $M
check "a mounted device" 1 $MKFS -F $DEV
umount $M

clear_all
put data 1048576
check "a partition behind an erased table" 1 $MKFS $DEV
check "it is still there" 0 is_at data 1048576

clear_all
put "EFI PART" $((SIZE - 4096))
check "a partition table for sectors of 4 KiB" 1 $MKFS $DEV
check "-F with a volume smaller than the device" 0 $MKFS -F -s 128m $DEV
check "nothing is left at the end" 0 cmp -n 1048576 /dev/zero $DEV 0 $((SIZE - 1048576))
check "the smaller volume can be mounted" 0 mount -t advfs $DEV $M
umount $M

modprobe loop 2>/dev/null
if L=$(losetup -f --show $DEV 2>/dev/null); then
	check "a device that a loop device uses" 1 $MKFS -F $DEV
	check "fsck_advfs -p on it" 8 /opt/advfs/fsck_advfs -p $DEV
	losetup -d "$L"
	check "without the loop device" 0 $MKFS -F $DEV
else
	echo "skipped: no loop devices"
fi

echo "$fails failures"
[ $fails = 0 ]
