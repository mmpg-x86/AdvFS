#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A direct read across the end of a file must not put into the buffer what
# another file has left in the last block. For scripts/qemu-xfstests.sh, which
# runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/dio-read-eof.sh
set -u
D=/dev/vda M=/mnt/test
umount $M 2>/dev/null

# What is freed in the file system is discarded, so this comes before it
tr '\0' '\245' < /dev/zero | dd of=$D bs=1M count=64 iflag=fullblock status=none
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
/opt/advfs/mkfs_advfs ${F:-} -s 64m -d eof -f default $D > /dev/null || exit 1
left=$(tr -dc '\245' < $D | wc -c)
[ "$left" -gt 50000000 ] || { echo "mkfs has cleared the device: $left"; exit 1; }
mount -t advfs $D $M || exit 1
cat > /tmp/eof.py <<'P'
import mmap, os, sys
top = sys.argv[1]
bad = 0

for start in 0, 8192, 65536:
    for size in 1, 511, 4095, 4096, 4097, 8191, 8192:
        path = "%s/f%d-%d" % (top, start, size)
        fd = os.open(path, os.O_CREAT | os.O_RDWR)
        os.pwrite(fd, b"n" * size, start)
        os.fsync(fd)
        os.close(fd)
        fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
        for at in 0, 4096:
            for room in 4096, 8192, 65536:
                buf = mmap.mmap(-1, 65536)
                buf.write(b"\x11" * 65536)
                want = max(0, min(room, size - at))
                got = os.preadv(fd, [memoryview(buf)[:room]], start + at)
                if got != want or buf[:got] != b"n" * got:
                    print("FAIL: size %d+%d, read %d at %d: got %d" % (start, size, room, at, got))
                    bad += 1
                if b"\xa5" in buf[:]:
                    print("FAIL: size %d+%d, read %d at %d: old data in the buffer at %d" %
                          (start, size, room, at, buf[:].index(b"\xa5")))
                    bad += 1
        os.close(fd)
print(bad, "failures")
sys.exit(bad != 0)
P
python3 /tmp/eof.py $M; rc=$?
echo after: $(tr -dc '\245' < $D | wc -c)
umount $M
exit $rc
