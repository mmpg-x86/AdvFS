#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Errors in the background that nobody waits for: a page of the metadata that
# could not be written must not be read again from the disk, which has an old
# one, and an inode that could not be written must be an error for the next
# fsync. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/lost-write.sh
set -u
M=/mnt/test DEV=/dev/mapper/lost-write
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
umount $M 2>/dev/null
size=$(blockdev --getsz /dev/vda)
# The BMT is in front of the log, in pages 48 to 67
start=$((48 * 16)) end=$((68 * 16))
table() {
	local mid="linear /dev/vda $start"
	[ "$1" = good ] || mid=error
	echo "0 $start linear /dev/vda 0"
	echo "$start $((end - start)) $mid"
	echo "$end $((size - end)) linear /dev/vda $end"
}
switch() {
	dmsetup suspend --nolockfs lost-write
	table "$1" | dmsetup load lost-write && dmsetup resume lost-write || { fail "setup"; exit 1; }
}
fresh() {
	sync $DEV 2>/dev/null
	mkfs.advfs $DEV && mount -t advfs $DEV $M || { fail "setup"; exit 1; }
	dmesg | tail -20 | grep -q "BMT: 20 pages from block 48" || fail "the BMT is somewhere else"
}
flusher() { # writeback now, in the background
	echo 1 > /proc/sys/vm/dirty_writeback_centisecs
	echo 1 > /proc/sys/vm/dirty_expire_centisecs
	sleep 3
	echo 500 > /proc/sys/vm/dirty_writeback_centisecs
	echo 3000 > /proc/sys/vm/dirty_expire_centisecs
}
table good | dmsetup create lost-write || { fail "setup"; exit 1; }

echo "== page of the metadata"
fresh
for i in $(seq 9); do echo $i > $M/f$i; done; sync -f $M
for i in $(seq 9); do chmod 600 $M/f$i; done
switch bad
# The changes get into the log, and their pages are written in the background
for i in $(seq 9); do
	xfs_io -c fsync $M/f$i || fail "fsync of f$i, only the BMT has errors"
done
flusher
switch good
# Now the disk has the old pages, and nothing keeps the inodes in memory
echo 3 > /proc/sys/vm/drop_caches
for i in $(seq 9); do
	mode=$(stat -c %a $M/f$i 2>/dev/null) && [ "$mode" != 600 ] && fail "f$i has its old mode $mode"
done
dmesg | grep -q "metadata was not written" || fail "no message"
umount $M
mount -t advfs $DEV $M || fail "mount after the errors"
for i in $(seq 9); do [ "$(stat -c %a $M/f$i)" = 600 ] || fail "f$i: the mode is lost"; done
umount $M

echo "== inode"
fresh
echo 1 > $M/file; sync -f $M
python3 - $M/file <<'P' &
import os, sys, time
fd = os.open(sys.argv[1], os.O_RDWR)
def wait(name):
    while not os.path.exists(name):
        time.sleep(.1)
wait('/tmp/bad')
os.utime(fd, (1, 1))    # fchmod() reads the ACL
open('/tmp/changed', 'w').close()
wait('/tmp/good')
try:
    os.fsync(fd)
except OSError as e:
    print('fsync:', e)
    sys.exit(0)
sys.exit(1)
P
pid=$!
# Out of the page cache of the device, so that it has to be read
blockdev --flushbufs $DEV; echo 1 > /proc/sys/vm/drop_caches
switch bad
touch /tmp/bad; while [ ! -e /tmp/changed ]; do sleep .1; done
flusher
dmesg | grep -q "inode not written" || fail "the inode was written"
switch good
touch /tmp/good
wait $pid || fail "no error from fsync"
umount $M
dmsetup remove lost-write
echo "$bad failures"
[ $bad = 0 ]
