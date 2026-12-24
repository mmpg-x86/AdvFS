#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Files that were deleted while they were open, and a crash before the last user
# closed them: the next mount has to delete them, also if there is another
# crash at any point of that mount. For scripts/qemu-xfstests.sh, which runs it
# in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-deleted.sh
set -u
MB=48
DEV=/dev/vda LOG=/dev/vdb M=/mnt/test
REPLAY=/xfstests/src/log-writes/replay-log
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }

cat > /tmp/deleted.py <<'PY'
import fcntl, os, struct
M = "/mnt/test"
keep = []
def new(name, flags=os.O_CREAT | os.O_EXCL):
    fd = os.open(M + "/" + name, flags | os.O_RDWR)
    keep.append(fd)
    return fd
os.write(new("small"), b"x" * 100)
os.write(new("large"), b"x" * 5000000)
new("empty")
# Extents on more than the primary mcell, freed in several transactions
fd = new("extents")
for i in range(300):
    os.pwrite(fd, b"x" * 8192, i * 16384)
fd = new("xattr")
for i in range(20):
    os.setxattr(fd, "user.a%d" % i, b"v" * 500)
os.symlink("t" * 3000, M + "/link")
os.mkdir(M + "/dir")
keep.append(os.open(M + "/dir", os.O_RDONLY))
keep.append(os.open(M + "/link", os.O_PATH | os.O_NOFOLLOW))
os.write(new(".", os.O_TMPFILE), b"x" * 100000)
new("over")
new("other")
for fd in keep:
    try:
        os.fsync(fd)
    except OSError:     # O_PATH
        pass
os.sync()
for n in ("small", "large", "empty", "extents", "xattr", "link"):
    os.unlink(M + "/" + n)
os.rmdir(M + "/dir")
os.rename(M + "/other", M + "/over")
os.unlink(M + "/over")
fd = os.open(M, os.O_RDONLY)
os.fsync(fd)
fcntl.ioctl(fd, 0x8004587d, struct.pack("I", 2))        # as if the power failed
PY

# Free files are counted from what the mount has looked at, so fsck has to notice
# metadata that is left
free() { stat -f -c '%f blocks' $M; }
check() { # what
	local have
	have=$(free)
	[ "$have" = "$want" ] || fail "$1: free are $have, expected $want"
	[ "$(ls -A $M)" = stays ] || fail "$1: wrong names: $(ls -A $M)"
}
fsck() { # what
	/opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 && return
	fail "$1: fsck"
	tail -n 5 /tmp/fsck.log
}

FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s ${MB}m -d crash -f default $DEV >/dev/null || exit 1
mount -t advfs $DEV $M && echo hello > $M/stays && sync || exit 1
want=$(free)
echo "free: $want"
python3 /tmp/deleted.py || exit 1
umount $M
head -c ${MB}M $DEV > /tmp/base.img

echo "== a mount that is not interrupted, recorded"
dmesg -c > /dev/null
dmsetup create lw --table "0 $((MB * 2048)) log-writes $DEV $LOG" || exit 1
mount -t advfs /dev/mapper/lw $M || exit 1
dmesg | grep "without a name" || fail "no files were found"
check "first mount"
umount $M
dmsetup remove lw
fsck "first mount"

entries=$($REPLAY --log $LOG --num-entries)
echo "== a crash after each of its $entries writes"
for ((e = 1; e <= entries; e++)); do
	$REPLAY --log $LOG --replay /tmp/base.img --start-entry $((e - 1)) --limit 1 \
	    >/dev/null || { fail "replay-log"; break; }
	cat /tmp/base.img > $DEV
	mount -t advfs $DEV $M || { fail "write $e: does not mount"; continue; }
	check "write $e"
	umount $M
	fsck "write $e"
	[ $bad -lt 5 ] || { echo "too many failures"; break; }
done
echo "$bad failures"
[ $bad = 0 ]
