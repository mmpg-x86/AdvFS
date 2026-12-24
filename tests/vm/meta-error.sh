#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Pages of the metadata cannot be written for a while. The page cache does not
# try again, so the file system must not go on as if they were on disk: it has
# to stop, and the next mount gets them from the log. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/meta-error.sh
M=/mnt/test DEV=/dev/mapper/meta-error
fail() { echo "FAIL: $*"; dmesg | grep advfs | tail -20; exit 1; }
size=$(blockdev --getsz /dev/vda)
# The BMT is in front of the log, in pages 48 to 67
start=$((48 * 16)) end=$((68 * 16))
table() { # target of the BMT
	local mid="linear /dev/vda $start"
	[ "$1" = good ] || mid=error
	echo "0 $start linear /dev/vda 0"
	echo "$start $((end - start)) $mid"
	echo "$end $((size - end)) linear /dev/vda $end"
}
switch() {
	dmsetup suspend --nolockfs meta-error
	table "$1" | dmsetup load meta-error || fail "table $1"
	dmsetup resume meta-error
}

table good | dmsetup create meta-error || fail dmsetup
for how in sync flusher other; do
	echo "== $how"
	# mkfs does not get the errors of the last round
	sync $DEV 2>/dev/null
	mkfs.advfs $DEV > /dev/null 2>&1 || fail mkfs
	mount -t advfs $DEV $M || fail mount
	dmesg | tail -20 | grep -q "BMT: 20 pages from block 48" || fail "the BMT is somewhere else"
	echo old > $M/old; sync
	# Reads have errors, too, but not from the page cache. The target
	# does not get flushes, which writing the log needs.
	dd if=$DEV of=/dev/null bs=8k skip=48 count=20 status=none
	# Few files: the log must not get full, that is another path
	for i in {1..9}; do echo $i > $M/f$i; done
	switch bad
	# Into the log, which can be written
	xfs_io -c fsync $M/f9 || fail "fsync, only the BMT has errors"
	case $how in
	sync) sync -f $M && fail "no error from sync" ;;
	# Written in the background, and another program gets the error
	flusher) echo 1 > /proc/sys/vm/dirty_writeback_centisecs
		echo 1 > /proc/sys/vm/dirty_expire_centisecs
		sleep 3
		echo 500 > /proc/sys/vm/dirty_writeback_centisecs
		echo 3000 > /proc/sys/vm/dirty_expire_centisecs
		blockdev --flushbufs $DEV; sync $DEV ;;
	other) blockdev --flushbufs $DEV; sync $DEV ;;
	esac
	switch good
	# Here at the latest
	sync -f $M && fail "no error"
	touch $M/new 2>/dev/null && xfs_io -c fsync $M/new 2>/dev/null &&
		fail "changes after an error"
	umount $M || fail umount
	mount -t advfs $DEV $M || fail "mount after the errors"
	[ "$(cat $M/old)" = old ] || fail "old is gone"
	# Nobody has waited for the contents of the others
	[ "$(cat $M/f9)" = 9 ] || fail "f9 is gone"
	for i in {1..9}; do [ -e $M/f$i ] || fail "the name f$i is gone"; done
	echo new > $M/new && sync -f $M || fail "not writable after a mount"
	umount $M
	fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail fsck; }
done
dmsetup remove meta-error
echo PASS
