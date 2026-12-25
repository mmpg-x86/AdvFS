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
refused "a volume of Tru64" "unknown version"
mount -t advfs -o format=linux $D $M 2>/dev/null &&
	{ echo "FAIL: Tru64 was mounted as ours"; umount $M; bad=$((bad + 1)); }
# With both signatures it can be a volume of Tru64 on a disk that was ours before,
# so nothing may be written to it until the user says that it is ours.
/opt/advfs/mkfs_advfs -F -f default $D > /dev/null || exit 1
mounts() { # what, options
	if mount -t advfs ${2:+-o "$2"} $D $M; then umount $M; else
		echo "FAIL: $1, options '$2'"; bad=$((bad + 1)); fi
}
not() { # what, options
	mount -t advfs -o "$2" $D $M 2>/dev/null || return 0
	echo "FAIL: $1 was mounted with $2"; umount $M; bad=$((bad + 1))
}
sum() { dd if=$D bs=1M count=64 iflag=direct status=none | md5sum; }
mount -t advfs $D $M && echo content > $M/file && umount $M || exit 1
magic $((16 * 512 + 1372))
before=$(sum)
refused "a volume with both signatures" "signature of Tru64 and also"
not "ours" fileset=default
not "ours" format=tru64
[ "$before" = "$(sum)" ] || { echo "FAIL: a refused mount has written"; bad=$((bad + 1)); }
if mount -t advfs -o format=linux $D $M; then
	[ "$(cat $M/file)" = content ] && echo more >> $M/file ||
		{ echo "FAIL: the content of ours"; bad=$((bad + 1)); }
	umount $M
else
	echo "FAIL: ours with format=linux"; bad=$((bad + 1))
fi
# Only ours
dd if=/dev/zero of=$D bs=1 seek=$((16 * 512 + 1372)) count=4 conv=notrunc,fsync status=none
not "ours" fileset=default
not "ours" format=tru64
mounts "ours" ""
mounts "ours" format=linux
dd if=/dev/zero of=$D bs=1 seek=$((16 * 8192)) count=64 conv=notrunc,fsync status=none
refused "a damaged volume" "domain root validation failed"
fresh
echo "$bad failures"
[ $bad = 0 ]
