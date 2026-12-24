#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Add a volume to a mounted domain, use it, move everything around while files
# are open, and take the volume out again. For scripts/qemu-xfstests.sh, which
# runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/volumes.sh
set -u
A=/dev/vda B=/dev/vdb M=/mnt/test
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }

cat > /tmp/vol.py <<'P'
import fcntl, os, struct, sys
cmd, mnt = sys.argv[1:3]
fd = os.open(mnt, os.O_RDONLY)
def iow(nr, size): return 1 << 30 | size << 16 | ord('A') << 8 | nr
if cmd == "balance":
    fcntl.ioctl(fd, iow(3, 4), struct.pack("I", 0))
else:
    buf = bytearray(struct.pack("256sII", sys.argv[3].encode(), int(sys.argv[4]), 0))
    fcntl.ioctl(fd, iow({"add": 1, "remove": 2}[cmd], len(buf)), buf)
    print(cmd, "volume", struct.unpack("256sII", buf)[1])
P
vol() { timeout 200 python3 /tmp/vol.py "$@" || fail "$*"; }
sums() { (cd $M && find . -path ./stress -prune -o -type f ! -name log ! -name mapped -print | sort | xargs md5sum); }
files() { # name
	local n
	for n in 1 2 3 4 5 6 7 8; do head -c $((n * 700000)) /dev/urandom > $M/$1$n; done
	# Many extents
	for ((n = 0; n < 80; n++)); do
		dd if=/dev/urandom of=$M/$1frag bs=8k count=1 seek=$((n * 2)) conv=notrunc status=none
		dd if=/dev/urandom of=$M/$1frag2 bs=8k count=1 seek=$((n * 3)) conv=notrunc status=none
	done
	mkdir $M/$1dir && for n in $(seq 100); do echo "$1 $n" > $M/$1dir/$n; done
}
remount() { # options
	umount $M && mount -t advfs ${1:+-o "$1"} $A $M || { fail "remount $*"; dmesg | tail -n 5; }
}
same() { sums > /tmp/now; diff /tmp/want /tmp/now > /tmp/diff || { fail "$1: files changed"; head -n 5 /tmp/diff; }; }

fsck() { # volumes
	/opt/advfs/fsck_advfs -n "$@" > /tmp/fsck.log 2>&1 || { fail "fsck $*"; grep -v "OK" /tmp/fsck.log | head -n 20; }
}
# Load for as long as the command runs
busy() { # command
	local n
	mkdir -p $M/stress
	(exec 5>> $M/log; for ((n = 0; n < 3000; n++)); do echo "line $n" >&5; done) & local w=$!
	# From the start again and again, or it fills both volumes
	(while [ ! -e /tmp/stop ]; do
		rm -rf $M/stress/*
		/xfstests/ltp/fsstress -d $M/stress -n 1500 -p 4 -S c
	done) > /dev/null 2>&1 & local f=$!
	python3 /tmp/mapped.py $M/mapped /tmp/stop & local m=$!
	sleep 1
	"$@"
	touch /tmp/stop
	wait $m || fail "mmap: read back something else than written"
	wait $w $f 2> /dev/null
	rm /tmp/stop
}
cat > /tmp/mapped.py <<'P'
import mmap, os, random, sys
size = 4 << 20
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT)
os.ftruncate(fd, size)
m, want = mmap.mmap(fd, size), {}
for o in range(0, size, 4096): want[o] = m[o:o + 8]
while not os.path.exists(sys.argv[2]):
    o = random.randrange(size // 4096) * 4096
    if m[o:o + 8] != want[o]: sys.exit(1)
    want[o] = m[o:o + 8] = os.urandom(8)
sys.exit(any(m[o:o + 8] != v for o, v in want.items()))
P
mount -t advfs $A $M || exit 1
dd if=/dev/urandom of=$M/big bs=1M count=500 status=none
files a
sums > /tmp/want
echo "== add"
vol add $M $B 0
same add
files b
sums > /tmp/want
sync
df -k $M | tail -n 1
remount "volumes=$B"
same "remount with two volumes"

echo "== balance with open files that are written"
busy vol balance $M
dmesg | grep "balance complete" | tail -n 1
dmesg | grep -q "balance complete (0 passes)" && fail "balance had nothing to do"
same balance
[ "$(tail -n 1 $M/log)" = "line 2999" ] || fail "log"
df -k $M | tail -n 1
sync
umount $M
fsck $A $B
mount -t advfs -o "volumes=$B" $A $M || fail "mount after balance"
same "remount after balance"
[ "$(wc -l < $M/log)" = 3000 ] || fail "log has $(wc -l < $M/log) lines"
umount $M
mount -t advfs $A $M 2> /dev/null && { fail "mounted with a volume missing"; umount $M; }
mount -t advfs -o "volumes=$B" $A $M

echo "== remove"
busy vol remove $M $B 2
same remove
remount
same "remount with one volume"
[ "$(wc -l < $M/log)" = 6000 ] || fail "log has $(wc -l < $M/log) lines"
umount $M
fsck $A

echo "== power failure after add, with data on it, and after remove"
mount -t advfs $A $M
vol add $M $B 0
/xfstests/src/godown $M
remount "volumes=$B"
same "power failure after add"
files c
sums > /tmp/want
sync
/xfstests/src/godown $M
remount "volumes=$B"
same "power failure with data"
vol remove $M $B 2
/xfstests/src/godown $M
remount
same "power failure after remove"
umount $M
fsck $A
echo "$bad failures"
[ $bad = 0 ]
