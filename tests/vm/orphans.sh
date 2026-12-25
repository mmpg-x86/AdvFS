#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Files without links after a crash: the next mount deletes those that were
# deleted or never had a name, and gives their blocks back. It leaves files
# alone whose link count is only damaged. For scripts/qemu-xfstests.sh, which
# runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/orphans.sh
set -u
DEV=/dev/vda M=/mnt/test

FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s 256m -d orphans -f default $DEV >/dev/null || exit 1

exec python3 - $DEV $M <<'PY'
import ctypes, os, struct, subprocess, sys

DEV, M = sys.argv[1:]
UID, GID = 54321, 54322
fails = 0

def check(what, good):
    global fails
    print(("ok: " if good else "FAIL: ") + what)
    fails += not good

def mount():
    subprocess.run(["mount", "-t", "advfs", DEV, M], check=True)

def umount():
    subprocess.run(["umount", M], check=True)

def crash():
    subprocess.run(["/xfstests/src/godown", "-f", M], check=True)

def free():
    os.sync()
    return os.statvfs(M).f_bfree

def fill(fd, n=4 << 20):
    os.write(fd, b"x" * n)
    os.fsync(fd)

def log():
    return subprocess.run(["dmesg"], capture_output=True, text=True).stdout

# Deleted while open, and temporary files, also with a name for a while
mount()
os.mkdir(M + "/dir")
fd = os.open(M + "/warm", os.O_CREAT | os.O_WRONLY)
fill(fd)
os.close(fd)
os.unlink(M + "/warm")
before = free()
fds = []
for i in range(5):
    fd = os.open(M + "/dir/open%d" % i, os.O_CREAT | os.O_WRONLY)
    fill(fd)
    os.unlink(M + "/dir/open%d" % i)
    fds.append(fd)
for i in range(5):
    fd = os.open(M + "/dir", os.O_TMPFILE | os.O_WRONLY)
    fill(fd)
    fds.append(fd)
fd = os.open(M + "/dir", os.O_TMPFILE | os.O_WRONLY)
fill(fd)
link = ctypes.CDLL(None).linkat(-100, b"/proc/self/fd/%d" % fd, -100,
    (M + "/dir/named").encode(), 0x400)		# AT_SYMLINK_FOLLOW
check("temporary file gets a name", link == 0)
os.fsync(fd)
fds.append(fd)
crash()
for fd in fds:
    os.close(fd)
umount()
mount()
check("10 files deleted", "found 10 files without a name" in log())
check("the file that got a name is there",
    os.path.getsize(M + "/dir/named") == 4 << 20)
check("no others", os.listdir(M + "/dir") == ["named"])
os.unlink(M + "/dir/named")
after = free()
check("blocks free again: %d of %d" % (after, before), abs(before - after) <= 2)

# Damaged link counts: of a file, a directory, and a directory that also does
# not say where it is
os.mkdir(M + "/a")
for n, name in enumerate(("a/file", "a/dir", "a/lost")):
    p = M + "/" + name
    if name == "a/file":
        with open(p, "w") as f:
            f.write("content")
    else:
        os.mkdir(p)
        with open(p + "/in", "w") as f:
            f.write("content")
    os.chown(p, UID + n, GID)
umount()
with open(DEV, "r+b") as d:
    data = d.read(256 << 20)
    for n in range(3):
        key = struct.pack("<II", UID + n, GID)
        at, found = data.find(key), 0
        while at >= 0:
            # Not the copy in the log, which has a type in front of the page
            start = at - 12
            if struct.unpack_from("<I", data, start + 84)[0] in (1, 2):
                check("%d: names its directory" % n,
                    struct.unpack_from("<I", data, start + 72)[0] > 2)
                d.seek(start + 84)
                d.write(struct.pack("<I", 0))
                if n == 2:
                    d.seek(start + 72)
                    d.write(struct.pack("<II", 0, 0))
                found += 1
            at = data.find(key, at + 1)
        check("%d: %d records damaged" % (n, found), found > 0)
    d.flush()
    os.fsync(d.fileno())

mount()
fd = os.open(M + "/gone", os.O_CREAT | os.O_WRONLY)
fill(fd)
os.unlink(M + "/gone")
crash()
os.close(fd)
umount()
subprocess.run(["dmesg", "-C"])
mount()
text = log()
check("only the deleted file is deleted", "found 1 files without a name" in text)
check("the others are reported", text.count("not deleted") == 3)
umount()
with open(DEV, "rb") as d:
    data = d.read(256 << 20)
for n in range(3):
    check("%d: still there" % n,
        data.find(struct.pack("<II", UID + n, GID)) >= 0)
print("%d failures" % fails)
sys.exit(fails != 0)
PY
