#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Many files get new extents at the same time, each with its own fsync(), and
# the filesystem is shut down in the middle of that. An extent map that needs
# another mcell must get it and the mcell must get into the map, or neither:
# fsck_advfs --strict finds a mcell that no file has. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-mcells.sh
set -u
D=/dev/vda M=/mnt/test ROUNDS=${ROUNDS:-40}
umount $M 2>/dev/null
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
/opt/advfs/mkfs_advfs ${F:-} -s 900m -d mcells -f default $D > /dev/null || exit 1
cat > /tmp/mcells.py <<'P'
import fcntl, os, random, struct, sys, time
top, seed = sys.argv[1], int(sys.argv[2])
WRITERS, PAGE, STEP, MOST = 24, 8192, 8, 400
rnd = random.Random(seed)

def writer(i):
    fd = os.open("%s/f%d" % (top, i), os.O_CREAT | os.O_RDWR)
    # A hole after every page, so each one is an extent of its own. Every other
    # fsync() needs a new mcell.
    n = (os.fstat(fd).st_size // PAGE // 2 + STEP) // STEP * STEP
    try:
        while True:
            if n > MOST:
                n = 0
                os.ftruncate(fd, 0)
            for k in range(STEP):
                os.pwrite(fd, b"x" * PAGE, (n + k) * 2 * PAGE)
            os.fsync(fd)
            n += STEP
    except OSError:
        os._exit(0)

kids = []
for i in range(WRITERS):
    pid = os.fork()
    if not pid:
        writer(i)
    kids.append(pid)
time.sleep(1 + 2 * rnd.random())
fd = os.open(top, os.O_RDONLY)
fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 2))    # without the log
os.close(fd)
for pid in kids:
    os.waitpid(pid, 0)
P
bad=0
for n in $(seq "$ROUNDS"); do
	mount -t advfs $D $M || exit 1
	python3 /tmp/mcells.py $M "$n" || exit 1
	umount $M || exit 1
	# Replay
	mount -t advfs $D $M && umount $M || exit 1
	/opt/advfs/fsck_advfs -n --strict $D > /tmp/fsck.txt 2>&1 || {
		bad=$((bad + 1))
		echo "round $n:"; grep -v "^ *$" /tmp/fsck.txt | head -5
		/opt/advfs/fsck_advfs -p $D > /dev/null 2>&1; }
done
echo "$ROUNDS rounds, $bad with something wrong"
dmesg | grep -E "BUG|WARNING|KASAN|corrupt" && exit 1
[ $bad = 0 ]
