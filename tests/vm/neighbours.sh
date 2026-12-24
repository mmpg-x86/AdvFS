#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Two extents of a file on different volumes, where the second one has the block
# numbers that follow those of the first one. They must not become one I/O. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/neighbours.sh
A=/dev/vda B=/dev/vdb M=/mnt/test
fail() { echo "FAIL: $*"; exit 1; }
cat > /tmp/add.py <<'P'
import fcntl, os, struct, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
buf = bytearray(struct.pack("256sII", sys.argv[2].encode(), 0, 0))
fcntl.ioctl(fd, 1 << 30 | len(buf) << 16 | ord('A') << 8 | 1, buf)
P
# Free sectors of the first volume
free_a() { xfs_io -c fsmap $M | awk -v d="$(mountpoint -x $A)" '$2 == d && /free space/ { n += $NF } END { print n + 0 }'; }
start() { xfs_io -r -c "fiemap" "$1" | sed -n 's/.*0: \[0\.\..*\]: \([0-9]*\)\.\..*/\1/p'; }

truncate -s 64m /tmp/a /tmp/b
A=$(losetup -f --show /tmp/a) B=$(losetup -f --show /tmp/b)
mkfs.advfs $A > /dev/null 2>&1 && mount -t advfs $A $M || fail mount
dd if=/dev/urandom of=$M/ga bs=1M count=16 status=none; sync
python3 /tmp/add.py $M $B || fail "add volume"
# To the volume with the most space, which is the new one. More than on the
# first one, which so gets the next file.
dd if=/dev/urandom of=$M/gb bs=1M count=32 status=none; sync
a=$(start $M/ga) b=$(start $M/gb)
[ -n "$a" ] && [ -n "$b" ] || fail "no blocks: '$a' '$b'"
x=$(((a > b ? a : b) / 16 + 100))
found=
for try in 1 2 3 4; do
	x=$((x + 10))
	# The first page gets a block in the middle of the first volume
	fallocate -p -o $(((x - a / 16) * 8192)) -l 8192 $M/ga || fail punch
	sync
	xfs_io -f -c "pwrite -q 0 8k" $M/f
	# Until the first volume is full
	old=-1 now=$(free_a)
	for ((i = 0; i < 400 && now != old; i++)); do
		head -c 264000 /dev/zero >> $M/fill; sync -f $M
		old=$now now=$(free_a)
	done
	# Then the next block of the second volume is the best one
	fallocate -p -o $(((x + 1 - b / 16) * 8192)) -l 8192 $M/gb || fail punch
	sync
	xfs_io -c "pwrite -q 8k 8k" $M/f; sync
	xfs_io -r -c fiemap $M/f
	# Two extents, but no gap
	if [ "$(xfs_io -r -c fiemap $M/f | sed 1d | tr '.:[]' '    ' |
	    awk 'NR == 1 { e = $5 } NR == 2 && $4 == e + 1 { print "yes" }')" = yes ]; then
		found=1; break
	fi
	rm $M/f $M/fill; sync
done
[ "$found" ] || fail "no such extents"
sums=$(md5sum $M/ga $M/gb)
dd if=/dev/urandom of=/tmp/f bs=16k count=1 status=none
# Both pages in one writeback, then in one read, and each one without the page
# cache
dd if=/tmp/f of=$M/f bs=16k conv=notrunc,fsync status=none
echo 3 > /proc/sys/vm/drop_caches
[ "$(md5sum $M/ga $M/gb)" = "$sums" ] || fail "written over another file"
for n in 0 1; do
	cmp <(dd if=$M/f iflag=direct bs=8k skip=$n count=1 status=none) \
	    <(dd if=/tmp/f bs=8k skip=$n count=1 status=none) || fail "page $n is not on disk"
done
cmp $M/f /tmp/f || fail "read from the wrong volume"
umount $M; fsck_advfs -n $A $B > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail fsck; }
echo PASS
