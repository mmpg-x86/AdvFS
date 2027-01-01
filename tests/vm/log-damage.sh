#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A page of the log that is damaged after it was written. If only the last write
# is hit, that looks like a crash in the middle of it, and what it had is lost.
# With pages in front of it recovery has to notice, however close to the end
# they are, and a record that cannot be replayed as well.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/log-damage.sh
set -u
D=/dev/vda M=/mnt/test N=60
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
umount $M 2>/dev/null
mkfs.advfs $D > /dev/null || exit 1
dmesg -C
mount -t advfs $D $M || exit 1
umount $M
mount -t advfs $D $M || exit 1
blk=$(dmesg | sed -n 's/.*log: [0-9]* pages at block \([0-9]*\).*/\1/p' | tail -n 1)
tags=$(dmesg | sed -n 's/.*tag directory: .* from block \([0-9]*\),.*/\1/p' | tail -n 1)

# last: the number of the newest page of the log
# redo <number>: the first page behind this one that has a change to be replayed
# commit <number>: the first commit record behind this one that is not the last
# word <number> <word> <value>: change a word of this page
# change <number>: change the page with this number, or change it back
cat > /tmp/log.py <<'PYTHON'
import struct, sys
dev, blk = sys.argv[1], int(sys.argv[2])
with open(dev, 'r+b') as f:
    lsn = {}
    for p in range(512):
        f.seek((blk + p) * 8192)
        d = f.read(8192)
        if d[16:18] == b'\1\0':
            lsn[struct.unpack_from('<I', d)[0]] = p
    if sys.argv[3] == 'last':
        print(max(lsn))
    elif sys.argv[3] == 'redo':
        for n in sorted(lsn):
            f.seek((blk + lsn[n]) * 8192 + 80)
            agent, redo = struct.unpack('<II', f.read(8))
            if n > int(sys.argv[4]) and agent and redo == 1:
                print(n)
                break
    elif sys.argv[3] == 'commit':
        for n in sorted(lsn):
            f.seek((blk + lsn[n]) * 8192 + 80)
            d = struct.unpack('<4I', f.read(16))
            if int(sys.argv[4]) < n < max(lsn) and d[0] == 0 and d[3] == 0xffffffff:
                print(n)
                break
    elif sys.argv[3] == 'word':
        f.seek((blk + lsn[int(sys.argv[4])]) * 8192 + int(sys.argv[5]) * 4)
        f.write(struct.pack('<I', int(sys.argv[6], 0)))
    else:
        # The number is there again, in the second sector
        at = (blk + lsn[int(sys.argv[4])]) * 8192 + 0x200
        f.seek(at)
        b = f.read(1)
        f.seek(at)
        f.write(bytes([b[0] ^ 1]))
PYTHON
log() { python3 /tmp/log.py $D $blk "$@"; }

for i in $(seq $N); do
	[ $i != $N ] || before=$(log last)
	echo $i > $M/f$i; xfs_io -c fsync $M/f$i || fail fsync
done
last=$(log last)
xfs_io -x -c shutdown $M; umount $M
echo "the last write has the pages behind $before up to $last"
[ $last -gt $before ] && [ $before -gt 40 ] || { fail setup; exit 1; }

# On disk before the last write began
for n in $before $((before - 1)) $((before - 5)) $((before - 40)); do
	log change $n
	dmesg -C
	mount -t advfs $D $M || fail "mount, page $n"
	dmesg | grep -q "the log has lost record $n," ||
		{ fail "message, page $n"; dmesg | tail -n 5; }
	touch $M/x 2>/dev/null && fail "writable, page $n"
	umount $M
	log change $n
done
# A crash can have torn the last write: only the last file is lost
size=$(blockdev --getsize64 $D)
dd if=$D of=/tmp/image bs=1M count=$((size >> 20)) conv=sparse status=none
for n in $last $((before + 1)); do
	log change $n
	mount -t advfs $D $M || fail "mount, page $n of the last write"
	touch $M/x || fail "not writable, page $n of the last write"
	for i in $(seq $((N - 1))); do
		[ "$(cat $M/f$i)" = $i ] || fail "f$i is lost, page $n of the last write"
	done
	umount $M
	dd if=/tmp/image of=$D bs=1M conv=fsync status=none
done

# A record of the last write that cannot be replayed: nothing is, and nothing is
# written. 20 is the number of the agent, 21 tells redo from undo, 16 and 17 are
# lengths, and 23 is the mark of a commit record.
n=$(log redo $before)
[ -n "$n" ] || fail "no change in the last write"
commit=$(log commit $before)
[ -n "$commit" ] || fail "no commit record inside the last write"
for change in "20 0xf80006 unknown" "20 45 unknown" "20 0 damaged" \
    "21 2 damaged" "16 3 damaged" "17 1 damaged" "17 2011 damaged" \
    "23 5 damaged $commit"; do
	set -- $change
	log word ${4:-$n} $1 $2
	sum=$(md5sum < $D)
	dmesg -C
	mount -t advfs $D $M || fail "mount, $change"
	touch $M/x 2>/dev/null && fail "writable, $change"
	umount $M
	dmesg | grep -q "recovery: .*$3" && dmesg | grep -q "recovery failed" ||
		{ fail "message, $change"; dmesg | tail -n 5; }
	dmesg | grep "WARNING" && fail "warning, $change"
	[ "$sum" = "$(md5sum < $D)" ] || fail "written to, $change"
	dd if=/tmp/image of=$D bs=1M conv=fsync status=none
done

# The header of a page of the tag directory has only counts. They are made anew
# after a replay, so it does not matter what they were.
python3 - $D $tags <<'PYTHON'
import struct, sys
with open(sys.argv[1], 'r+b') as f:
    f.seek(int(sys.argv[2]) * 8192 + 8)
    f.write(struct.pack('<HHH', 0x67e, 0x1234, 0x4321))
PYTHON
mount -t advfs $D $M || fail "mount, header of the tag directory"
touch $M/x || fail "not writable, header of the tag directory"
umount $M
mount -t advfs $D $M || fail "second mount, header of the tag directory"
for i in $(seq $N); do [ "$(cat $M/f$i)" = $i ] || fail "f$i is lost, header"; done
umount $M
dd if=/tmp/image of=$D bs=1M conv=fsync status=none

mount -t advfs $D $M || fail "mount without damage"
for i in $(seq $N); do [ "$(cat $M/f$i)" = $i ] || fail "f$i is lost"; done
touch $M/x || fail "not writable"
umount $M
echo "$bad failures"
[ $bad = 0 ]
