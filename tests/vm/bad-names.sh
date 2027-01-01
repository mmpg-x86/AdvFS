#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Damaged names in a folder: an empty one, or one with a 0 or a "/" in it, must
# not get to programs, which could go into the same folder for ever. The other
# names must still be there, to copy the files. For scripts/qemu-xfstests.sh,
# which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/bad-names.sh
set -u
DEV=/dev/vda M=/mnt/test
umount $M 2>/dev/null
mkfs.advfs ${MKFS_OPTIONS:-} $DEV > /dev/null || exit 1

exec python3 - $DEV $M <<'PY'
import os, struct, subprocess, sys

DEV, M = sys.argv[1:]
D = M + "/folder"
NAMES = ["name-%03d" % i for i in range(300)]   # more than one page
fails = 0

def check(what, good):
    global fails
    print(("ok: " if good else "FAIL: ") + what, flush=True)
    fails += not good

def mount(opts="defaults"):
    subprocess.run(["mount", "-t", "advfs", "-o", opts, DEV, M], check=True)

def umount():
    subprocess.run(["umount", M], check=True)

def entry(data, name, tag=None):
    """The place of a name: number of the file, size, length, name"""
    at = -1
    found = []
    while (at := data.find(struct.pack("<H", len(name)) + name, at + 1)) >= 0:
        num, size = struct.unpack_from("<IH", data, at - 6)
        if (at - 6) % 4 == 0 and num and 12 <= size <= 512 and tag in (None, num):
            found.append(at - 6)
    return found

mount()
os.mkdir(D)
for n in NAMES:
    with open(D + "/" + n, "w") as f:
        f.write(n)
ino = os.stat(D).st_ino
umount()

with open(DEV, "rb") as d:
    good = d.read(64 << 20)

def damaged(what, name, new, tag=None, count=None):
    places = entry(good, name, tag)
    if len(places) != 1:
        sys.exit("FAIL: %s: %d places" % (what, len(places)))
    at = places[0]
    data = bytearray(good[at:at + 8 + len(name)])
    data[8:] = new
    if count is not None:
        struct.pack_into("<H", data, 6, count)
    with open(DEV, "r+b") as d:
        d.write(good)
        d.seek(at)
        d.write(data)
        os.fsync(d.fileno())
    for opts in "ro", "defaults":
        mount(opts)
        have = os.listdir(D)
        want = [n for n in NAMES if n.encode() != name]
        check("%s, %s: %d names" % (what, opts, len(have)), sorted(have) == want)
        depth = 0
        for top, dirs, files in os.walk(M):
            depth += 1
            if depth > 10:
                break
        check("%s, %s: a walk ends" % (what, opts), depth <= 10)
        ok = True
        for n in want:
            with open(D + "/" + n) as f:
                ok &= f.read() == n
        check("%s, %s: the files are right" % (what, opts), ok)
        umount()

damaged('"." begins with a 0', b".", b"\0", tag=ino)
damaged("a 0 in a name", b"name-007", b"name\0007")
damaged("a / in a name", b"name-299", b"name/299")
damaged("only zeros", b"name-123", bytes(8))
damaged("the length is 0", b"name-200", b"name-200", count=0)
damaged("the length is too large", b"name-201", b"name-201", count=300)
print("%d failures" % fails)
sys.exit(fails != 0)
PY
