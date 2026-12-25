#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Volumes that cannot be mounted say why: one that Tru64 has written, one of ours
# with a damaged superblock, and a disk with nothing on it. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/tru64-volume.sh
set -u
D=/dev/vda M=/mnt/test
bad=0
umount $M 2>/dev/null

refused() { # what, text in the log of the kernel
	dmesg -C
	if mount -t advfs $D $M 2>/dev/null; then
		echo "FAIL: $1 was mounted"; umount $M; bad=$((bad + 1))
	elif ! dmesg | grep -q "$2"; then
		echo "FAIL: $1: no message with '$2'"; dmesg | tail -n 5
		bad=$((bad + 1))
	fi
}
magic() { # byte offset
	printf '\x53\x19\x08\x11' | dd of=$D bs=1 seek=$1 conv=notrunc,fsync status=none
}
fresh() { dd if=/dev/zero of=$D bs=1M count=1 conv=fsync status=none; }

fresh
refused "an empty disk" "no AdvFS volume"
magic $((16 * 512 + 1372))
refused "a volume of Tru64" "written by Tru64"
# What is left of a Tru64 volume does not matter to one of ours
/opt/advfs/mkfs_advfs -F -f default $D > /dev/null || exit 1
magic $((16 * 512 + 1372))
if mount -t advfs $D $M; then umount $M; else echo "FAIL: ours"; bad=$((bad + 1)); fi
dd if=/dev/zero of=$D bs=1 seek=$((16 * 8192)) count=64 conv=notrunc,fsync status=none
refused "a damaged volume" "domain root validation failed"
fresh
echo "$bad failures"
[ $bad = 0 ]
