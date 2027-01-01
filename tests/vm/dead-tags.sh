#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The number of a file is used again after its deletion, with another sequence
# number. There are 32,767 of these, and then the number is not used any more:
# else the handle of an old file, as NFS has it, could open a new one. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/dead-tags.sh
set -u
DEV=/dev/vda M=/mnt/test
umount $M 2>/dev/null
FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s 64m -d tags -f default $DEV >/dev/null || exit 1

exec python3 - $DEV $M <<'PY'
import ctypes, errno, os, re, struct, subprocess, sys

DEV, M = sys.argv[1:]
F = M + "/f"
TAGS = 1022                     # of a page
libc = ctypes.CDLL(None, use_errno=True)
fails = 0

def check(what, good):
    global fails
    print(("ok: " if good else "FAIL: ") + what, flush=True)
    fails += not good

def mount():
    subprocess.run(["mount", "-t", "advfs", DEV, M], check=True)

def umount(what):
    subprocess.run(["umount", M], check=True)
    r = subprocess.run(["fsck_advfs", "-n", DEV], capture_output=True, text=True)
    check("fsck " + what, r.returncode == 0)
    if r.returncode:
        print(r.stdout[-1500:])

def handle():
    h, mnt = ctypes.create_string_buffer(struct.pack("I", 128), 136), ctypes.c_int()
    if libc.name_to_handle_at(-100, F.encode(), h, ctypes.byref(mnt), 0):
        sys.exit("FAIL: no handle: " + os.strerror(ctypes.get_errno()))
    return h.raw

def stale(h):
    fd = libc.open_by_handle_at(root, ctypes.create_string_buffer(h, 136), os.O_RDONLY)
    if fd >= 0:
        os.close(fd)
    return fd < 0 and ctypes.get_errno() == errno.ESTALE

def turn():
    """The number and the handle of a new file, which goes again"""
    os.close(os.open(F, os.O_CREAT | os.O_WRONLY | os.O_EXCL))
    it = os.stat(F).st_ino, handle()
    return it

mount()
root = os.open(M, os.O_RDONLY)
first, old = turn()
os.unlink(F)
seen, n, crashed = {old}, 1, False
while n < 40000:
    ino, h = turn()
    n += 1
    if ino != first:
        break
    if h in seen:
        check("a handle again after %d files" % n, False)
        break
    seen.add(h)
    os.unlink(F)
    if n == 32760:
        # The rest is in the log, and the recovery does it again
        os.close(root)
        umount("before the last ones")
        mount()
        root = os.open(M, os.O_RDONLY)
check("another number after %d files" % n, 32700 < n <= 32768 and ino != first)
check("no handle opens another file", stale(old) and all(stale(x) for x in list(seen)[::97]))
os.close(root)
subprocess.run(["/xfstests/src/godown", "-f", M], check=True)
subprocess.run(["umount", M], check=True)
mount()
umount("after a crash")

# Older modules have left such a number in the list of the free ones
mount()
os.unlink(F)
umount("with a free number")
msg = subprocess.run(["dmesg"], capture_output=True, text=True).stdout
at = int(re.findall(r"tag directory: 1 pages from block (\d+)", msg)[-1]) * 8192 + 16 + ino * 8
with open(DEV, "r+b") as f:
    f.seek(at)
    seq, = struct.unpack("<H", f.read(2))
    check("number %d is free, %d" % (ino, seq), 0 < seq < 0x7fff and ino < TAGS)
    f.seek(at)
    f.write(struct.pack("<H", 0x7fff))
    f.flush()
    os.fsync(f.fileno())
mount()
for i in range(20):
    fd = os.open(F + str(i), os.O_CREAT | os.O_WRONLY)
    if os.fstat(fd).st_ino in (ino, first):
        check("file %d has another number" % i, False)
    os.close(fd)
umount("without the dead number")
msg = subprocess.run(["dmesg"], capture_output=True, text=True).stdout
check("no messages of the kernel", not re.search(r"WARNING|BUG|KASAN|corrupt", msg))
print(fails, "failures")
sys.exit(fails != 0)
PY
