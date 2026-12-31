#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Files get many new extents before each fsync(), and the filesystem is shut down
# in the middle of that. If they are more than ADVFS_SET_RUNS, the bitmap has
# transactions of its own before the one with the extent map. After a crash
# between them the blocks are in use and in no file: fsck_advfs --strict finds
# them. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-blocks.sh
# kernel modules: dm-mod
# tru64-crash-blocks.sh is this file too, and uses a volume in the layout of Tru64. It
# needs check.py in the directory of ADVFS_TEST_IMAGES, see tru64-space.sh.
set -u
D=/dev/vda M=/mnt/test ROUNDS=${ROUNDS:-40}
umount $M 2>/dev/null
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
T= O=defaults
case $(cat /out/test) in *tru64*) [ -f /images/check.py ] || exit 77; T=-T O=tru64_write;; esac
/opt/advfs/mkfs_advfs ${F:-} $T -s 900m -f default $D > /dev/null || exit 1
cat > /tmp/blocks.py <<'P'
import fcntl, os, random, struct, subprocess, sys, time
top, seed = sys.argv[1], int(sys.argv[2])
WRITERS, PAGE, STEP, MOST = 24, 8192, 24, 384
rnd = random.Random(seed)

def writer(i):
    fd = os.open("%s/f%d" % (top, i), os.O_CREAT | os.O_RDWR)
    # A hole after every page, so each one is an extent of its own, and each
    # fsync() has more of them than one transaction takes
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
if len(sys.argv) > 3:       # Tru64 volumes have no such ioctl(): the disk goes away
    for a in (("suspend", "--noflush", "--nolockfs"), ("load", "--table", "0 %s error" % sys.argv[3]), ("resume",)):
        subprocess.run(("dmsetup", a[0], "vol") + a[1:], check=True)
else:
    fd = os.open(top, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 2))    # without the log
    os.close(fd)
for pid in kids:
    os.waitpid(pid, 0)
P
# On Tru64 volumes a file can have more pages than its size needs, until it is closed. They
# are in a file, and --strict only says so
check() {
	/opt/advfs/fsck_advfs -n --strict $D > /tmp/all.txt 2>&1
	local r=$?
	[ "$T" ] || { cat /tmp/all.txt; return $r; }
	grep -E '^\[(ERR|LEAK)|^NOT CLEAN: .*errors|cannot' /tmp/all.txt | grep -vE '^\[LEAK\] .* pages, but its size is only' && return 1
	python3 /images/check.py -c $D
}
bad=0
for n in $(seq "$ROUNDS"); do
	if [ "$T" ]; then
		size=$(blockdev --getsz $D)
		dmsetup create vol --table "0 $size linear $D 0" || exit 1
		mount -t advfs -o $O /dev/mapper/vol $M || exit 1
		python3 /tmp/blocks.py $M "$n" "$size" || exit 1
		umount $M && dmsetup remove vol || exit 1
	else
		mount -t advfs $D $M || exit 1
		python3 /tmp/blocks.py $M "$n" || exit 1
		umount $M || exit 1
	fi
	# Replay
	mount -t advfs -o $O $D $M && umount $M || exit 1
	check > /tmp/fsck.txt 2>&1 || {
		bad=$((bad + 1))
		echo "round $n:"; grep -v "^ *$" /tmp/fsck.txt | head -5
		if [ "$T" ]; then /opt/advfs/mkfs_advfs $F $T -s 900m -f default $D > /dev/null
		else /opt/advfs/fsck_advfs -p $D > /dev/null 2>&1; fi; }
done
echo "$ROUNDS rounds, $bad with something wrong"
dmesg | grep -E "BUG|WARNING|KASAN|corrupt" && exit 1
[ $bad = 0 ]
