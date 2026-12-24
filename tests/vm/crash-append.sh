#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Power failures while files grow all the time and are synced meanwhile. What
# they have after that must have been written to them. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-append.sh
set -u
D=/dev/vda M=/mnt/test
umount $M 2>/dev/null
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
/opt/advfs/mkfs_advfs ${F:-} -s 900m -d append -f default $D > /dev/null || exit 1
cat > /tmp/append.py <<'P'
import os, random, subprocess, sys, threading, time
top, rounds = sys.argv[1], int(sys.argv[2])
FILES = 4
CUT, BLOCK = 5000, 8192
bad = 0
data = memoryview(b"n" * (16 << 20))

def old_data():
    fd = os.open(top + "/old", os.O_CREAT | os.O_WRONLY)
    try:
        while os.write(fd, b"\xa5" * (1 << 20)):
            pass
    except OSError:
        pass
    os.close(fd)
    os.sync()
    os.unlink(top + "/old")
    os.sync()

def append(path, seed, stop):
    rnd = random.Random(seed)
    fd = os.open(path, os.O_CREAT | os.O_WRONLY | os.O_APPEND)
    try:
        while not stop.is_set():
            os.write(fd, data[:rnd.choice((4096, 100000, 1 << 20, 16 << 20))])
            if os.fstat(fd).st_size > 100 << 20:
                os.ftruncate(fd, rnd.choice((0, CUT, 40 << 20)))
    except OSError:
        pass
    os.close(fd)

def sync(path, stop):
    while not stop.is_set():
        try:
            fd = os.open(path, os.O_RDONLY)
        except OSError:
            time.sleep(0.001)
            continue
        try:
            os.fsync(fd)
        except OSError:
            pass
        os.close(fd)

for n in range(rounds):
    subprocess.run(["mount", "-t", "advfs", "/dev/vda", top], check=True)
    sizes = []
    for i in range(FILES):
        path = "%s/f%d" % (top, i)
        if os.path.exists(path):
            sizes.append(os.path.getsize(path) >> 10)
            with open(path, "rb") as f:
                all = bytearray(f.read())
            # A cut of the file clears the rest of its last block. That can be
            # on disk before the new size is.
            if not any(all[CUT:BLOCK]):
                all[CUT:BLOCK] = b"n" * len(all[CUT:BLOCK])
            if all.strip(b"n"):
                rest = all.lstrip(b"n")
                at = len(all) - len(rest)
                n_bad = len(rest) - len(rest.lstrip(rest[:1]))
                print("round %d: f%d has %d times %#x at %d of %d" %
                      (n, i, n_bad, rest[0], at, len(all)))
                bad += 1
            os.unlink(path)
    print("round", n, "KB:", *sizes)
    old_data()
    if n == rounds - 1:
        break
    stop = threading.Event()
    jobs = [threading.Thread(target=append, args=("%s/f%d" % (top, i), n * 10 + i, stop))
            for i in range(FILES)]
    jobs += [threading.Thread(target=sync, args=("%s/f%d" % (top, i), stop)) for i in range(FILES)]
    for j in jobs:
        j.start()
    time.sleep(random.Random(n).uniform(0.05, 0.4))
    # Without a last write of the journal
    subprocess.run(["/xfstests/src/godown", top], check=True, stdout=subprocess.DEVNULL)
    stop.set()
    for j in jobs:
        j.join()
    subprocess.run(["umount", top], check=True)
print(bad, "failures")
subprocess.run(["umount", top])
sys.exit(bad != 0)
P
python3 /tmp/append.py $M "${ROUNDS:-25}"
