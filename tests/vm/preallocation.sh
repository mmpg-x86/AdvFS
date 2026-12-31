#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The contents, sizes and blocks of files after fallocate(). generic/009, 092,
# 094, 677, 679, 796 and 797 check them too, but do not run on a version of the
# format that cannot mark space as unwritten. Here it does not matter how
# FIEMAP calls the space. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/preallocation.sh
# kernel modules: dm-flakey
set -u
DEV=/dev/vdb M=/mnt/scratch
fail() { echo "FAIL: $*"; exit 1; }
umount $M 2>/dev/null
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
/opt/advfs/mkfs_advfs ${F:-} -s 900m -d prealloc -f default $DEV > /dev/null || fail mkfs
modprobe dm-flakey
cat > /tmp/prealloc.py <<'P'
import ctypes, fcntl, os, random, struct, subprocess, sys
dev, top = sys.argv[1:]
KEEP, PUNCH, ZERO = 1, 2, 16
MB = 1 << 20
MAPPER = "/dev/mapper/cut"
libc = ctypes.CDLL(None, use_errno=True)
libc.fallocate.argtypes = (ctypes.c_int, ctypes.c_int, ctypes.c_int64, ctypes.c_int64)

def fallocate(fd, mode, off, n):
    if libc.fallocate(fd, mode, off, n):
        err = ctypes.get_errno()
        raise OSError(err, "fallocate %d %d %d: %s" % (mode, off, n, os.strerror(err)))

def run(*cmd):
    subprocess.run(cmd, check=True)

def table(drop):
    # Drop all writes, but let reads through
    n = int(subprocess.check_output(["blockdev", "--getsz", dev]))
    return "0 %d flakey %s 0 %s" % (n, dev, "0 180 1 drop_writes" if drop else "180 0")

def load(drop):
    run("dmsetup", "suspend", "--nolockfs", "cut")
    run("dmsetup", "load", "cut", "--table", table(drop))
    run("dmsetup", "resume", "cut")

def mount():
    run("mount", "-t", "advfs", MAPPER, top)

def remount():
    run("umount", top)
    mount()

def cut():
    load(True)
    # To see that this really loses what is written now
    write(top + "/lost", 0, b"l")
    os.sync()
    run("umount", top)
    load(False)
    mount()
    assert not os.path.exists(top + "/lost"), "there was no power cut"

def mapped(path):
    """The bytes with a block, as a list of (start, end)"""
    fd = os.open(path, os.O_RDONLY)
    res, start = [], 0
    while True:
        buf = bytearray(struct.pack("=QQLLLL", start, (1 << 63) - 1 - start, 1, 0, 128, 0) +
                        bytes(56 * 128))
        fcntl.ioctl(fd, 0xC020660B, buf)
        n = struct.unpack_from("=L", buf, 20)[0]
        for i in range(n):
            off, _, length, _, _, flags = struct.unpack_from("=QQQQQL", buf, 32 + 56 * i)
            if res and res[-1][1] == off:
                res[-1][1] = off + length
            else:
                res.append([off, off + length])
            start = off + length
        if not n or flags & 1:
            break
    os.close(fd)
    return res

def need(path, start, end):
    m = mapped(path)
    assert any(a <= start and end <= b for a, b in m), \
        "%s: no blocks for %d to %d, only %s" % (path, start, end, m)

def same(path, want):
    with open(path, "rb") as f:
        got = f.read()
    assert len(got) == len(want), "%s: size %d, not %d" % (path, len(got), len(want))
    if got != want:
        i = next(i for i in range(len(got)) if got[i] != want[i])
        raise AssertionError("%s: byte %d is %#x, not %#x" % (path, i, got[i], want[i]))

def write(path, off, data):
    fd = os.open(path, os.O_CREAT | os.O_RDWR)
    assert os.pwrite(fd, data, off) == len(data)
    os.close(fd)

def prealloc(path, mode, off, n, sync=False):
    fd = os.open(path, os.O_CREAT | os.O_RDWR)
    fallocate(fd, mode, off, n)
    if sync:
        os.fsync(fd)
    os.close(fd)

def behind_the_end():
    """generic/092: a truncate to the size gives back what is behind it, one to
    more does not"""
    p = top + "/behind"
    prealloc(p, KEEP, 0, 10 * MB)
    write(p, 0, b"w" * (5 * MB))
    need(p, 0, 10 * MB)
    os.truncate(p, 5 * MB)
    os.sync()
    assert mapped(p) == [[0, 5 * MB]], mapped(p)
    prealloc(p, KEEP, 5 * MB, 5 * MB)
    os.truncate(p, 7 * MB)
    need(p, 0, 10 * MB)
    same(p, b"w" * (5 * MB) + bytes(2 * MB))

def power_cut():
    """generic/677"""
    p = top + "/cut"
    write(p, 0, b"w" * (16 * MB))
    prealloc(p, KEEP, 16 * MB, MB)
    prealloc(p, KEEP, 20 * MB, MB)
    os.sync()
    fd = os.open(p, os.O_RDWR)
    os.pwrite(fd, b"x" * 4096, 0)
    os.fsync(fd)
    os.close(fd)
    # This one is durable by its own fsync
    q = top + "/cut2"
    prealloc(q, 0, 3 * MB, 2 * MB, True)
    cut()
    need(p, 0, 17 * MB)
    need(p, 20 * MB, 21 * MB)
    same(p, b"x" * 4096 + b"w" * (16 * MB - 4096))
    need(q, 3 * MB, 5 * MB)
    same(q, bytes(5 * MB))
    # What the blocks had before must not be seen when the file grows
    os.truncate(p, 21 * MB)
    same(p, b"x" * 4096 + b"w" * (16 * MB - 4096) + bytes(5 * MB))

def holes_in_a_large_file():
    """generic/679: only the holes need space"""
    p = top + "/large"
    parts = ((0, b"\xab", 200), (201, b"\xcd", 200), (402, b"\xef", 198))
    fd = os.open(p, os.O_CREAT | os.O_RDWR)
    for start, c, n in parts:
        for i in range(n):
            os.pwrite(fd, c * MB, (start + i) * MB)
    os.close(fd)
    prealloc(p, 0, 0, 600 * MB)
    remount()
    need(p, 0, 600 * MB)
    with open(p, "rb") as f:
        for i in range(600):
            c = next((c for start, c, n in parts if start <= i < start + n), b"\0")
            assert f.read(MB) == c * MB, "megabyte %d is wrong" % i
        assert not f.read(1)
    os.unlink(p)

def over_the_end():
    """generic/796 and 797"""
    p, q = top + "/over", top + "/into"
    prealloc(p, KEEP, 4 * MB, 4 * MB)
    prealloc(q, KEEP, 0, 2 * MB)
    remount()
    assert os.stat(p).st_size == os.stat(q).st_size == 0
    need(p, 4 * MB, 8 * MB)
    prealloc(p, 0, 7 * MB, 2 * MB)
    write(q, 0, b"\xab" * MB)
    remount()
    need(p, 4 * MB, 9 * MB)
    same(p, bytes(9 * MB))
    need(q, 0, 2 * MB)
    same(q, b"\xab" * MB)

def random_calls(seed):
    """generic/009 and 094, with a copy of the file in memory"""
    rnd = random.Random(seed)
    p = top + "/random"
    want, log = bytearray(), []
    most = 60 * 8192
    fd = os.open(p, os.O_CREAT | os.O_TRUNC | os.O_RDWR)
    try:
        for i in range(60):
            what = rnd.choice(("write", "alloc", "keep", "zero", "zero keep", "punch", "cut",
                               "sync", "again"))
            off, n = rnd.randrange(most), 1 + rnd.randrange(rnd.choice((100, 8192, most // 3)))
            if rnd.random() < 0.4:
                off, n = off // 8192 * 8192, (n + 8191) // 8192 * 8192
            end = off + n
            log.append((what, off, n))
            if what in ("write", "alloc", "zero") and end > len(want):
                want += bytes(end - len(want))
            inside = min(end, len(want))
            if what == "write":
                data = bytes([1 + rnd.randrange(255)]) * n
                assert os.pwrite(fd, data, off) == n
                want[off:end] = data
            elif what in ("alloc", "keep"):
                fallocate(fd, KEEP if what == "keep" else 0, off, n)
            elif what in ("zero", "zero keep", "punch"):
                fallocate(fd, {"zero": ZERO, "zero keep": ZERO | KEEP,
                               "punch": PUNCH | KEEP}[what], off, n)
                if off < inside:
                    want[off:inside] = bytes(inside - off)
            elif what == "cut":
                os.ftruncate(fd, off)
                want = want[:off] + bytes(max(0, off - len(want)))
            elif what == "sync":
                os.fsync(fd)
            elif rnd.random() < 0.3:
                os.close(fd)
                remount()
                fd = os.open(p, os.O_RDWR)
            if what in ("alloc", "keep", "zero", "zero keep"):
                need(p, off, end)
            same(p, want)
        os.close(fd)
        remount()
        same(p, want)
    except Exception:
        print("seed", seed, "calls", log)
        raise

run("dmsetup", "create", "cut", "--table", table(False))
mount()
# Blocks that are not clear show old data
fd = os.open(top + "/old", os.O_CREAT | os.O_WRONLY)
try:
    while os.write(fd, b"\xa5" * MB):
        pass
except OSError:
    pass
os.close(fd)
os.sync()
os.unlink(top + "/old")
os.sync()
tests = [behind_the_end, power_cut, holes_in_a_large_file, over_the_end]
bad = 0
for t in tests + [lambda s=s: random_calls(s) for s in range(1, 41)]:
    try:
        t()
        if t in tests:
            print("ok", t.__name__)
    except Exception as e:
        print("FAIL:", getattr(t, "__name__"), e)
        bad += 1
run("umount", top)
run("dmsetup", "remove", "cut")
print("random calls and all others:", bad, "failures")
sys.exit(bad != 0)
P
python3 /tmp/prealloc.py $DEV $M || exit 1
fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail fsck; }
echo PASS
