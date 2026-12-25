#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Crash at many points while files get blocks and lose them. After the replay
# every block has to be free or to belong to a file: none may be lost, and none
# may be free that a file has. For scripts/qemu-xfstests.sh, which runs it in a
# VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-space.sh
set -u
MB=64
DEV=/dev/vda LOG=/dev/vdb M=/mnt/test
REPLAY=/xfstests/src/log-writes/replay-log
OPS=${OPS:-150}
STEP=${STEP:-3}		# mount after every STEPth write, 1 for all

FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s ${MB}m -d crash -f default $DEV >/dev/null || exit 1

cat > /tmp/space.py <<'PY'
import ctypes, os, random, sys

M = "/mnt/test"
PG = 8192
libc = ctypes.CDLL(None, use_errno=True)

def fallocate(fd, mode, off, length):
    if libc.fallocate(fd, mode, ctypes.c_long(off), ctypes.c_long(length)):
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))

def total():
    """Blocks that are free or in a file"""
    n = sum(os.lstat(os.path.join(top, name)).st_blocks
        for top, dirs, files in os.walk(M) for name in dirs + files)
    return os.statvfs(M).f_bfree + n // 16

if sys.argv[1] == "total":
    print(total())
    sys.exit()

r = random.Random(int(sys.argv[3]))
for i in range(int(sys.argv[2])):
    name = M + "/f%d" % r.randrange(8)
    op = r.choice(("write", "write", "sparse", "sparse", "truncate", "punch",
        "collapse", "insert", "unlink", "falloc"))
    if op == "unlink":
        if os.path.exists(name):
            os.unlink(name)
        continue
    fd = os.open(name, os.O_RDWR | os.O_CREAT)
    pages = os.fstat(fd).st_size // PG
    if op == "write":
        os.pwrite(fd, b"w" * PG * r.randrange(1, 60), r.randrange(100) * PG)
    elif op == "sparse":        # many extents
        for k in range(r.choice((5, 50, 90))):
            os.pwrite(fd, b"s" * 100, r.randrange(100) * 2 * PG)
    elif op == "truncate":
        os.ftruncate(fd, r.randrange(pages * PG + 1))
    elif op == "falloc":
        fallocate(fd, 0, r.randrange(100) * PG, r.randrange(1, 60) * PG)
    elif pages > 3:
        a = r.randrange(pages - 2)
        n = r.randrange(1, pages - a)
        if op == "punch":
            fallocate(fd, 3, a * PG, n * PG)
        elif op == "collapse":
            fallocate(fd, 8, a * PG, n * PG)
        elif pages < 400:
            fallocate(fd, 32, a * PG, r.randrange(1, 9) * PG)
    if r.randrange(3):
        os.fsync(fd)
    os.close(fd)
PY

SEED=${SEED:-$RANDOM}
echo "seed $SEED"
# Let the metadata have the size that it needs
mount -t advfs $DEV $M || exit 1
python3 /tmp/space.py run "$OPS" "$SEED" || exit 1
rm -f $M/*
umount $M
head -c ${MB}M $DEV > /tmp/base.img
dmsetup create lw --table "0 $((MB * 2048)) log-writes $DEV $LOG" || exit 1
mount -t advfs /dev/mapper/lw $M || exit 1
want=$(python3 /tmp/space.py total)
python3 /tmp/space.py run "$OPS" "$SEED" || exit 1
sync
have=$(python3 /tmp/space.py total)
umount $M
dmsetup remove lw

bad=0
[ "$have" = "$want" ] || { echo "FAIL: $have of $want blocks without a crash"; bad=1; }
entries=$($REPLAY --log $LOG --num-entries)
echo "$entries writes recorded, $want blocks"
start=$((RANDOM % STEP)) lost=0
for ((e = 1; e <= entries; e++)); do
	$REPLAY --log $LOG --replay /tmp/base.img --start-entry $((e - 1)) --limit 1 \
	    >/dev/null || { echo "FAIL: replay-log"; bad=1; break; }
	[ $((e % STEP)) = $start ] || continue
	cat /tmp/base.img > $DEV
	mount -t advfs $DEV $M || { echo "FAIL: write $e: does not mount"; bad=$((bad + 1)); continue; }
	have=$(python3 /tmp/space.py total)
	umount $M
	if [ "$have" != "$want" ]; then
		echo "write $e: $have of $want blocks"
		lost=$((lost + 1))
	fi
	if ! /opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1; then
		echo "FAIL: write $e: fsck"; tail -n 5 /tmp/fsck.log
		bad=$((bad + 1))
	fi
	[ $((bad + lost)) -lt 40 ] || { echo "too many failures"; break; }
done
[ $lost = 0 ] || { echo "FAIL: $lost times blocks were lost"; bad=$((bad + 1)); }
echo "$bad failures"
[ $bad = 0 ]
