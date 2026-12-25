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

# Version 5 discards what it will use, and only that. A device in memory reads as
# zeros after it.
modprobe scsi_debug dev_size_mb=300 lbpu=1 lbprz=1 2>/dev/null; sleep 2
S=$(ls -d /sys/bus/pseudo/drivers/scsi_debug/adapter*/host*/target*/*/block/* 2>/dev/null | head -n 1)
S=/dev/${S##*/}
far=$((200 * 1048576)) near=$((100 * 1048576))
sdata() {
	for at in $near $far; do
		printf data | dd of=$S bs=64k oflag=seek_bytes seek=$at conv=fsync 2>/dev/null
	done
}
s_at() { [ "$(dd if=$S bs=4 iflag=skip_bytes,count_bytes skip=$1 count=4 2>/dev/null | tr -d '\0')" = "$2" ]; }
if [ -b "$S" ]; then
	sdata
	check "version 5 on a device without a filesystem" 0 $MKFS -x v5 -s 160m $S
	check "it discards the range of the volume" 0 s_at $near ""
	check "and nothing behind it" 0 s_at $far data
	sdata
	check "version 5 over version 5 needs -F" 1 $MKFS -x v5 -s 160m $S
	check "a refusal discards nothing" 0 s_at $near data
	check "-K" 0 $MKFS -x v5 -F -K -s 160m $S
	check "-K discards nothing" 0 s_at $near data
	check "the volume is good" 0 /opt/advfs/fsck_advfs -n $S
	rmmod scsi_debug
else
	echo "FAIL: no scsi_debug"
	fails=$((fails + 1))
fi
# No discard here, so version 5 has to work without it
modprobe scsi_debug dev_size_mb=300 lbpu=0 lbpws=0 lbpws10=0 2>/dev/null; sleep 2
S=$(ls -d /sys/bus/pseudo/drivers/scsi_debug/adapter*/host*/target*/*/block/* 2>/dev/null | head -n 1)
S=/dev/${S##*/}
if [ -b "$S" ]; then
	check "a device without discard" 0 $MKFS -x v5 $S
	mv /tmp/out /tmp/out2
	check "no message about it" 1 grep discard /tmp/out2
	rmmod scsi_debug
fi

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
