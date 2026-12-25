#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: data for unwritten blocks sets blocks aside for the map of its file. If
# others need them, all data is written, and then there must be room. That has to work
# whatever else happens at that time.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-flush.sh
# kernel modules: dm-delay
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
cat > /tmp/v5flush.py <<'P'
"""v5flush.py <command> <mountpoint> ..."""
import ctypes, mmap, os, sys, time

CMD, M = sys.argv[1:3]
BLK = os.statvfs(M).f_bsize

def files(name, n):
    for i in range(n):
        if i % 1000 == 0:
            os.mkdir(f"{M}/{name}{i // 1000}")
        open(f"{M}/{name}{i // 1000}/{i}", "wb").close()

if CMD == "files":
    files(sys.argv[3], int(sys.argv[4]))
elif CMD == "pieces":
    # Every other block of a file: each one is a piece of its own in the map. Each
    # round needs a file whose blocks are unwritten.
    for name in sys.argv[3:]:
        fd = os.open(f"{M}/{name}", os.O_RDWR)
        for at in range(0, os.fstat(fd).st_size, 2 * BLK):
            os.pwrite(fd, b"p" * 512, at)
        os.close(fd)
elif CMD == "quotaon":
    libc = ctypes.CDLL(None, use_errno=True)
    begin = time.time()
    for kind in 0, 1, 2:
        if libc.quotactl(ctypes.c_uint(0x800002 << 8 | kind),
                         sys.argv[3].encode(), ctypes.c_uint(4), M.encode()):
            sys.exit(f"quotaon: {os.strerror(ctypes.get_errno())}")
    print(f"quotas on after {time.time() - begin:.1f} s")
    sys.exit(time.time() - begin < 6 and "too fast to test anything")
P
bad=0 V=
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
py() { local c=$1; shift; python3 /tmp/v5flush.py "$c" $M "$@"; }
table() { echo "0 $(blockdev --getsz "$V") delay $V 0 $1 $V 0 0"; }
check() {
	command -v v5check >/dev/null || return 0
	v5check $I > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return 0; }
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}
mkfs() {	# KiB of a block, size
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	truncate -s "$2" $I
	/opt/advfs/mkfs_advfs -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}
room() { stat -f -c '%a * %S / 1048576' $M; }

# The thread that turns quotas on has the lock that others need to write all data
counting() {	# KiB of a block, files
	local kid
	mount -t advfs -o experimental,usrquota,grpquota,prjquota /dev/mapper/slow $M ||
	    { fail "counting $1: no mount"; return; }
	py files old "$2" || fail "counting $1: files"
	# Half of the room is unwritten
	fallocate -l $(($(room) * 3 / 8))m $M/a
	fallocate -l $(($(room) * 3 / 8))m $M/b
	sync; umount $M
	dmsetup suspend slow && dmsetup reload slow --table "$(table $(($1 * 3)))" &&
	    dmsetup resume slow || fail "slow down"
	mount -t advfs -o experimental,usrquota,grpquota,prjquota /dev/mapper/slow $M ||
	    { fail "counting $1: no second mount"; return; }
	py quotaon /dev/mapper/slow & kid=$!
	sleep 0.5
	py pieces a b || fail "counting $1: no room for data"
	kill -0 $kid 2>/dev/null || echo "the data was slower"
	py files new 300 || fail "counting $1: no room for files"
	wait $kid || fail "counting $1: quotaon"
	umount $M
}

# One file is written all the time, so that its data is never all on the disk
busy() {	# KiB of a block, name, options of fio
	local kid name=$2 size
	size=$(($(room) / 2))m
	fallocate -l $size $M/$name || fail "$name $1: fallocate"
	fio --name=x --filename=$M/$name --rw=randwrite --bs="$1"k --size=$size \
	    --norandommap --time_based --runtime=25 --output=/tmp/fio.txt \
	    "${@:3}" & kid=$!
	sleep 12
	py files "$name-" 2000 || fail "$name $1: no room for files"
	kill -0 $kid 2>/dev/null || echo "the files were slower"
	wait $kid || { fail "$name $1: fio"; tail -n 5 /tmp/fio.txt; }
	grep -E "err=|IOPS" /tmp/fio.txt
	rm -r "$M/$name"*
}

page=$(getconf PAGESIZE)
modprobe dm-delay
for bs in ${V5_BLOCKS:-4 16 64}; do
	mkfs "$bs" $((200 + bs * 5))m || { fail "mkfs $bs: $(cat /tmp/err)"; break; }
	if ! mount -t advfs -o experimental "$V" $M; then
		[ $((bs * 1024)) -gt "$page" ] && { echo "no blocks of $bs KiB"; break; }
		fail "$bs: no mount"; break
	fi
	umount $M
	echo "== blocks of $bs KiB: quotas are turned on"
	dmsetup create slow --table "$(table 0)" || fail "no dm-delay"
	counting "$bs" 12000
	dmsetup remove slow || fail "dmsetup remove"
	check "$bs: counting"
	mount -t advfs -o experimental "$V" $M || fail "$bs: no mount"
	rm -r $M/*
	echo "== blocks of $bs KiB: direct writes that never pause"
	busy "$bs" direct --direct=1 --ioengine=libaio --iodepth=32
	echo "== blocks of $bs KiB: a file that is always dirty"
	busy "$bs" dirty --numjobs=4 --ioengine=psync --thread
	umount $M
	check "$bs: busy"
done
echo "$bad failures"
[ $bad = 0 ]
