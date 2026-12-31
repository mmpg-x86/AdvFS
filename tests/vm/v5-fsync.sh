#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: the inode of a file cannot be stored in the background, as its record
# cannot be read at that time. The next fsync() has to store it.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-fsync.sh
# kernel modules: dm-flakey
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
cat > /tmp/v5fsync.py <<'P'
"""v5fsync.py <mountpoint> <table> <table with read errors>
Prints the access time that is stored after the last fsync()."""
import ctypes, errno, fcntl, mmap, os, struct, subprocess, sys

M, GOOD, BAD = sys.argv[1:]
libc = ctypes.CDLL(None, use_errno=True)

def table(t):
    for cmd in ("suspend", "--nolockfs", "bad"), ("load", "bad", "--table", t), ("resume", "bad"):
        subprocess.run(("dmsetup",) + cmd, check=True)

with open(M + "/other", "wb") as f:
    f.write(b"o" * 100)
fd = os.open(M + "/file", os.O_RDWR | os.O_CREAT)
os.pwrite(fd, b"f" * mmap.PAGESIZE, 0)
os.fsync(fd)
# This page stays, so it can be read without the device
page = mmap.mmap(fd, mmap.PAGESIZE)
at = ctypes.addressof(ctypes.c_char.from_buffer(page))
if libc.mlock(ctypes.c_void_p(at), ctypes.c_size_t(mmap.PAGESIZE)):
    sys.exit("mlock: " + os.strerror(ctypes.get_errno()))
# The volume gets all that is in the log, and nothing stays in memory
top = os.open(M, os.O_RDONLY)
fcntl.ioctl(top, 0xc0045877, 0)
fcntl.ioctl(top, 0xc0045878, 0)
with open("/proc/sys/vm/drop_caches", "w") as f:
    f.write("3")
old = os.fstat(fd).st_atime_ns

table(BAD)
os.pread(fd, 1, 0)
new = os.fstat(fd).st_atime_ns
os.sync()
try:
    os.stat(M + "/other")
    print("the device can be read", file=sys.stderr)
    old = new
except OSError as e:
    if e.errno != errno.EIO:
        raise
table(GOOD)
if old == new:
    sys.exit("nothing to store")
os.fsync(fd)
fcntl.ioctl(top, 0x8004587d, struct.pack("<I", 2))	# as if the power had failed
print(new)
P
bad=0 V=
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
mkfs() {	# KiB of a block
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	truncate -s 300m $I
	/opt/advfs/mkfs_advfs -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}

page=$(getconf PAGESIZE)
modprobe dm-flakey
for bs in ${V5_BLOCKS:-4 16 64}; do
	mkfs "$bs" || { fail "mkfs $bs: $(cat /tmp/err)"; break; }
	n=$(blockdev --getsz "$V")
	good="0 $n linear $V 0"
	dmsetup create bad --table "$good" || { fail "dmsetup"; break; }
	if ! mount -t advfs -o experimental,strictatime /dev/mapper/bad $M; then
		dmsetup remove bad
		[ $((bs * 1024)) -gt "$page" ] && { echo "no blocks of $bs KiB"; break; }
		fail "$bs: no mount"; break
	fi
	want=$(python3 /tmp/v5fsync.py $M "$good" "0 $n flakey $V 0 0 3600 1 error_reads") || fail "$bs: no result"
	umount $M
	mount -t advfs -o experimental /dev/mapper/bad $M || { fail "$bs: no second mount"; break; }
	have=$(python3 -c "import os; print(os.stat('$M/file').st_atime_ns)")
	[ "$have" = "$want" ] || fail "$bs: fsync has not stored the access time: $have, not $want"
	umount $M
	dmsetup remove --retry bad || fail "dmsetup remove"
	echo "blocks of $bs KiB: stored $have"
done
echo "$bad failures"
[ $bad = 0 ]
