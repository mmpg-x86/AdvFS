#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Ask for the maps of the filesystem and compare them with what is there:
# FS_IOC_GETFSMAP with two volumes, and FS_IOC_FIEMAP for extended attributes.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/maps.sh
set -u
A=/dev/vda B=/dev/vdb M=/mnt/test
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }

cat > /tmp/maps.py <<'P'
import errno, fcntl, os, struct, sys
mnt, devs = sys.argv[1], sys.argv[2:]
GETFSMAP = 3 << 30 | 192 << 16 | ord('X') << 8 | 59
FIEMAP = 3 << 30 | 32 << 16 | ord('f') << 8 | 11
FREE, LAST, REC = 1, 0x20, struct.Struct("IIQQQQ24x")
ALL = REC.pack(0xffffffff, 0, 2**64 - 1, 0, 2**64 - 1, 0)
bad = 0
def fail(*a):
    global bad
    bad = 1
    print("FAIL:", *a)

fd = os.open(mnt, os.O_RDONLY)
def call(low, high, count):
    buf = bytearray(struct.pack("IIII48x", 0, 0, count, 0) + low + high + bytes(64 * count))
    fcntl.ioctl(fd, GETFSMAP, buf)
    n = struct.unpack_from("I", buf, 12)[0]
    return n, [REC.unpack_from(buf, 192 + 64 * i) for i in range(n if count else 0)]
def everything(count):
    recs, low = [], bytes(64)
    while True:
        n, r = call(low, ALL, count)
        recs += r
        if not n or r[-1][1] & LAST:
            return recs
        low = REC.pack(*r[-1])

os.sync()
recs = everything(5000)
n = call(bytes(64), ALL, 0)[0]
if n != len(recs): fail("count is", n, "but there are", len(recs))
for count in 1, 7:
    if everything(count) != recs: fail("other records in steps of", count)
vfs = os.statvfs(mnt)
free = sum(r[5] for r in recs if r[3] == FREE)
if free != vfs.f_bfree * vfs.f_frsize: fail("free:", free, "statfs:", vfs.f_bfree * vfs.f_frsize)
want = sorted(os.stat(d).st_rdev for d in devs)
if sorted({r[0] for r in recs}) != [os.minor(d) & 0xff | os.major(d) << 8 | (os.minor(d) & ~0xff) << 12 for d in want]:
    fail("devices", {r[0] for r in recs})
dev = pos = 0
for r in recs:
    if r[0] != dev:
        if r[0] < dev: fail("order of devices")
        dev, pos = r[0], 0
    if r[2] != pos or not r[5]: fail("gap at", pos, r)
    pos += r[5]
# A key in the middle of a record
r = next(r for r in recs if r[3] == FREE and r[5] >= 3 * 8192)
at = r[2] + 8192
n, one = call(REC.pack(r[0], 0, at, 0, 0, 0), REC.pack(r[0], 0, at + 1, 0, 0, 0), 9)
if n != 1 or one[0][2] != at or one[0][3] != FREE: fail("middle of a free run", one)
for low, high in (REC.pack(0, 0, 0, 0, 0, 0), REC.pack(1, 0, 0, 0, 0, 0)), (ALL, bytes(64)), (REC.pack(0, 0, 0, 0, 8192, 0), ALL):
    try:
        call(low, high, 1)
        fail("bad key taken")
    except OSError as e:
        if e.errno != errno.EINVAL: fail("bad key:", e)

def attrs(path, count=200):
    f = os.open(path, os.O_RDONLY)
    buf = bytearray(struct.pack("QQIIII", 0, 2**64 - 1, 2, 0, count, 0) + bytes(56 * count))
    fcntl.ioctl(f, FIEMAP, buf)
    os.close(f)
    n = struct.unpack_from("I", buf, 20)[0]
    return n, [struct.unpack_from("QQQ16xI", buf, 32 + 56 * i) for i in range(n if count else 0)]
path = "%s/attrs%d" % (mnt, len(devs))
open(path, "w").close()
if attrs(path)[0]: fail("attributes without attributes")
values = [os.urandom(100) for i in range(50)]
for i, v in enumerate(values): os.setxattr(path, "user.%d" % i, v)
n, exts = attrs(path)
if not n or n != attrs(path, 0)[0] or attrs(path, 3)[1] != exts[:3]: fail("number of attribute extents", n)
if [e[3] & 1 for e in exts] != [0] * (n - 1) + [1]: fail("last attribute extent")
os.sync()
os.close(fd)
os.system("umount " + mnt)
disk = os.open(devs[0], os.O_RDONLY)
found = b"".join(os.pread(disk, e[2], e[1]) for e in exts)
missing = [i for i, v in enumerate(values) if v[:32] not in found]
if missing: fail("attributes not where the map says:", missing)
print(len(recs), "records,", n, "attribute extents")
sys.exit(bad)
P

files() { # name
	local n
	for n in $(seq 40); do head -c $((n * 30000)) /dev/urandom > $M/$1$n; done
	rm $M/$1*[13579]
	sync
}

cat > /tmp/add.py <<'P'
import fcntl, os, struct, sys
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 1 << 30 | 264 << 16 | ord('A') << 8 | 1,
    bytearray(struct.pack("256sII", sys.argv[2].encode(), 0, 0)))
P

mount -t advfs $A $M || exit 1
files one
python3 /tmp/maps.py $M $A || fail "one volume"
mount -t advfs $A $M || exit 1
python3 /tmp/add.py $M $B || fail "add a volume"
files two
python3 /tmp/maps.py $M $A $B || fail "two volumes"
/opt/advfs/fsck_advfs -n $A $B > /tmp/fsck.log 2>&1 || { fail fsck; grep -v OK /tmp/fsck.log | head -n 20; }
echo "$bad failures"
[ $bad = 0 ]
