#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A page of the log that is damaged after it was written. If only the last write
# is hit, that looks like a crash in the middle of it, and what it had is lost.
# With pages in front of it recovery has to notice, however close to the end
# they are. For scripts/qemu-xfstests.sh, which runs it in a VM:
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

# last: the number of the newest page of the log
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
mount -t advfs $D $M || fail "mount without damage"
for i in $(seq $N); do [ "$(cat $M/f$i)" = $i ] || fail "f$i is lost"; done
touch $M/x || fail "not writable"
umount $M
echo "$bad failures"
[ $bad = 0 ]
