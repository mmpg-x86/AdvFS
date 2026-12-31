#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A page of the log that cannot be read at a mount, while the device has errors
# for a time. That is not a page that a crash has kept from the disk: its write
# has ended, and the pages that its transactions changed can be in their place.
# If recovery ends the log in front of it, a part of these changes is taken back
# and the rest stays, for example a name without its file. The mount must not
# change anything then, and the next one without errors has to find everything.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/log-read-error.sh
# kernel modules: dm-flakey
set -u
M=/mnt/test DEV=/dev/mapper/log-read N=40
bad=0
fail() { echo "FAIL: $*"; dmesg | grep advfs | tail -n 8; bad=$((bad + 1)); }
size=$(blockdev --getsz /dev/vda)
table() { # all of the disk, or with errors for who reads one page of the log
	local at=$((($1 + ${2:-0}) * 16))
	if [ $# = 1 ]; then
		echo "0 $size linear /dev/vda 0"
		return
	fi
	echo "0 $at linear /dev/vda 0"
	echo "$at 16 flakey /dev/vda $at 0 1 1 error_reads"
	echo "$((at + 16)) $((size - at - 16)) linear /dev/vda $((at + 16))"
}
switch() {
	dmsetup suspend --nolockfs log-read
	table "$@" | dmsetup load log-read || fail "table $*"
	dmsetup resume log-read
	# Nothing of the old table from the page cache of the device
	blockdev --flushbufs $DEV
}
# Not writable, and it says why
refused() {
	touch $M/x 2>/dev/null && fail "writable, $1"
	dmesg | grep -q "page $2 of the log cannot be read" || fail "message, $1"
	umount $M
}
# Nothing of the log may change in such a mount
sum() { blockdev --flushbufs /dev/vda; dd if=/dev/vda bs=8k skip=$blk count=$pages status=none | md5sum; }

umount $M 2>/dev/null
table 0 | dmsetup create log-read || exit 1
mkfs.advfs $DEV > /dev/null || exit 1
dmesg -C
mount -t advfs $DEV $M || exit 1
blk=$(dmesg | sed -n 's/.*log: [0-9]* pages at block \([0-9]*\).*/\1/p' | tail -n 1)
pages=$(dmesg | sed -n 's/.*log: \([0-9]*\) pages at block.*/\1/p' | tail -n 1)

# last: the number of the newest page of the log
# page <number>: where the page with this number is
cat > /tmp/log.py <<'PYTHON'
import struct, sys
dev, blk, pages = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
with open(dev, 'rb') as f:
    lsn = {}
    for p in range(pages):
        f.seek((blk + p) * 8192)
        d = f.read(8192)
        if d[16:18] == b'\1\0':
            lsn[struct.unpack_from('<I', d)[0]] = p
    print(max(lsn) if sys.argv[4] == 'last' else lsn[int(sys.argv[5])])
PYTHON
log() { blockdev --flushbufs /dev/vda; python3 /tmp/log.py /dev/vda $blk $pages "$@"; }

for i in $(seq $N); do
	echo $i > $M/f$i; xfs_io -c fsync $M/f$i || fail fsync
done
before=$(log last)
# One write of the log with many transactions
mkdir $M/d1 $M/d2
for i in 1 2 3; do echo $i > $M/d1/g$i; ln -s g$i $M/d1/l$i; echo $i > $M/d2/h$i; done
mv $M/f1 $M/d2/f1
rm $M/f2
xfs_io -c fsync $M/d2/h3 || fail fsync
last=$(log last)
echo "the last write has the pages behind $before up to $last"
[ $last -gt $((before + 12)) ] || { fail setup; exit 1; }
# What they changed gets to its place, but nothing says so in the log
sync $DEV; blockdev --flushbufs $DEV
xfs_io -x -c shutdown $M; umount $M

# In the last write, in front of it, and the newest page of all
old=$(sum)
for n in $((before + 3)) $((last - 2)) $before $last; do
	p=$(log page $n)
	switch $blk $p
	dmesg -C
	mount -t advfs $DEV $M || fail "mount, record $n"
	refused "record $n" $p
	switch 0
done
# Behind the end, where the search for it does not get to: that can be a page
# that the last write has not got to, or one that it has
p=$((pages - 4))
switch $blk $p
dmesg -C
mount -t advfs $DEV $M || fail "mount, page behind the end"
refused "page behind the end" $p
# A device that cannot be written has no replay, so it must not be mounted as
# if it needed none
switch $blk $(log page $before)
blockdev --setro $DEV
mount -t advfs -o ro $DEV $M 2>/dev/null && { fail "mounted without a replay"; umount $M; }
mount -t advfs -o ro,norecovery $DEV $M || fail "mount with norecovery"
[ "$(cat $M/f5)" = 5 ] || fail "f5 with norecovery"
umount $M
blockdev --setrw $DEV
switch 0
[ "$(sum)" = "$old" ] || fail "the log has changed"

mount -t advfs $DEV $M || fail "mount without errors"
for i in $(seq 3 $N); do [ "$(cat $M/f$i)" = $i ] || fail "f$i is lost"; done
[ "$(cat $M/d2/f1)" = 1 ] || fail "d2/f1 is lost"
[ -e $M/f1 ] || [ -e $M/f2 ] && fail "f1 or f2 is there again"
for i in 1 2 3; do
	[ "$(cat $M/d1/g$i)" = $i ] || fail "d1/g$i is lost"
	[ "$(cat $M/d1/l$i)" = $i ] || fail "d1/l$i is lost"
	[ "$(cat $M/d2/h$i)" = $i ] || fail "d2/h$i is lost"
done
touch $M/x || fail "not writable without errors"
umount $M
fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail fsck; }

# A clean log starts with its mark
switch $blk 0
dmesg -C
mount -t advfs $DEV $M || fail "mount, clean log, page 0"
refused "clean log, page 0" 0
# Behind it there can be pages of a torn first write, which nobody needs
switch $blk 3
mount -t advfs $DEV $M || fail "mount, clean log, page 3"
touch $M/y || fail "not writable, clean log, page 3"
umount $M
switch 0
mount -t advfs $DEV $M || fail "mount of the clean log"
touch $M/z || fail "not writable, clean log"
[ -e $M/x ] && [ -e $M/y ] || fail "x or y is lost"
umount $M
fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail "fsck at the end"; }

# A volume without a log that could be replayed, as old ones are: a device that
# cannot be written must not be refused for that
cat > /tmp/nolog.py <<'PYTHON'
import struct, sys
blk, pages, new = (int(a) for a in sys.argv[2:5])
with open(sys.argv[1], 'r+b') as f:
    f.seek(32 * 8192)
    d = f.read(8192)
    # The extent map of the log in the RBMT: page 0 at blk, the end at pages
    at = d.index(struct.pack('<III', 0, blk, pages)) + 8
    f.seek(32 * 8192 + at)
    f.write(struct.pack('<I', new))
PYTHON
python3 /tmp/nolog.py $DEV $blk $pages 2 || fail "no map of the log"
blockdev --flushbufs $DEV
blockdev --setro $DEV
dmesg -C
mount -t advfs -o ro $DEV $M || fail "mount without a log, device read-only"
dmesg | grep -q "no valid log" || fail "it has a log"
[ "$(cat $M/f5)" = 5 ] || fail "f5 without a log"
umount $M
blockdev --setrw $DEV
python3 /tmp/nolog.py $DEV $blk 2 $pages || fail "map of the log"
blockdev --flushbufs $DEV
mount -t advfs $DEV $M || fail "mount with the log again"
touch $M/w || fail "not writable with the log again"
umount $M
fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail "fsck after all"; }
dmsetup remove log-read
echo "$bad failures"
[ $bad = 0 ]
