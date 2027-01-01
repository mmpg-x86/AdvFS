#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A direct read sets the access time of a file as any other read does, and
# statx() says for each file if it can have direct I/O. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/dio-stat.sh
# With ADVFS_TEST_IMAGES, see tru64-images.sh, also on a Tru64 volume.
set -u
D=/dev/vda M=/mnt/test bad=0
umount $M 2>/dev/null
cat > /tmp/diostat.py <<'P'
import ctypes, mmap, os, struct, sys, time
top = sys.argv[1]
bad = 0
DIOALIGN = 0x2000
libc = ctypes.CDLL(None, use_errno=True)

def fail(msg):
    global bad
    bad += 1
    print("FAIL:", msg)

def dioalign(path):
    """What statx() says: is the answer there, for the memory, for the offset"""
    buf = ctypes.create_string_buffer(256)
    if libc.statx(-100, path.encode(), 0, DIOALIGN, buf):
        sys.exit("statx: " + os.strerror(ctypes.get_errno()))
    mask, = struct.unpack_from("I", buf, 0)
    return (bool(mask & DIOALIGN), *struct.unpack_from("II", buf, 152))

def moves(path, flags, n, want):
    """Does a read of n bytes set the access time?"""
    os.utime(path, (1000, 2000))
    fd = os.open(path, os.O_RDONLY | flags)
    got = os.preadv(fd, [memoryview(mmap.mmap(-1, 8192))[:n]], 0)
    os.close(fd)
    at = os.stat(path).st_atime
    if got != n or (at != 1000) != want or (want and abs(at - time.time()) > 60):
        fail("read of %d with %#o: got %d, access time %s" % (n, flags, got, at))

f = top + "/dio-stat"
with open(f, "wb") as out:
    out.write(b"x" * 65536)
    os.fsync(out.fileno())
for flags in 0, os.O_DIRECT:
    moves(f, flags, 8192, True)
    moves(f, flags, 0, False)
    moves(f, flags | os.O_NOATIME, 8192, False)
there, mem, off = dioalign(f)
if not there or not mem or not off or mem & (mem - 1) or off & (off - 1):
    fail("a file with direct I/O: %s %d %d" % (there, mem, off))
if dioalign(top) != (False, 0, 0):
    fail("a folder: %s %d %d" % dioalign(top))
if len(sys.argv) > 2:
    # The blocks of a quota file are also changed by the log
    q = top + "/" + sys.argv[2]
    try:
        os.close(os.open(q, os.O_RDONLY | os.O_DIRECT))
        fail(q + " can be opened with O_DIRECT")
    except OSError:
        pass
    if dioalign(q) != (True, 0, 0):
        fail("a file without direct I/O: %s %d %d" % dioalign(q))
os.unlink(f)
sys.exit(bad != 0)
P
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
/opt/advfs/mkfs_advfs ${F:-} -s 64m -d stat -f default $D > /dev/null || exit 1
mount -t advfs -o strictatime $D $M || exit 1
python3 /tmp/diostat.py $M || bad=1
umount $M || bad=1
if [ -f /images/v4-basic.img ]; then
	dd if=/images/v4-basic.img of=$D bs=1M conv=fsync status=none
	mount -t advfs -o strictatime,tru64_write,fileset=basic $D $M || exit 1
	python3 /tmp/diostat.py $M quota.user || bad=1
	umount $M || bad=1
	echo "Tru64 volume: done"
fi
dmesg | grep -E "WARNING|BUG|KASAN" && bad=1
[ $bad = 0 ]
