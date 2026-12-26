#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5 on a machine with little memory: many files, a folder with many names that
# stays in use, large files, and fsstress. Nothing may fail or hang, and what was
# written has to be there after another mount.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   QEMU_MEM=512 scripts/qemu-xfstests.sh -s 10G <bzImage> <advfs.ko> \
#       tests/vm/v5-small-machine.sh [KiB of a block] [thousands of files]
# With blocks larger than a page the kernel needs that much memory in one piece for each
# part of a file. With 2 GiB and less it does not always find that for blocks of 64 KiB,
# and then writes get ENOMEM, on XFS too. So these are only used from 4 GiB on.
set -u
DEV=/dev/vda M=/mnt/test FILES=${2:-200} failed=0
umount $M 2>/dev/null
mkdir -p $M

[ "$(blockdev --getsize64 $DEV)" -ge 10000000000 ] || {
	echo "Not run: needs a disk of 10 GB, see -s"; exit 77; }

fail() { echo "FAIL: $*"; failed=$((failed + 1)); }
memory() {
	awk -v at="$*" '{v[$1] = int($2 / 1024)} END{
		printf "%-22s MiB: available %d, dirty %d, buffers %d, slab %d (cannot be freed: %d), vmalloc %d\n",
		    at, v["MemAvailable:"], v["Dirty:"], v["Buffers:"], v["Slab:"],
		    v["SUnreclaim:"], v["VmallocUsed:"]}' /proc/meminfo
}
mnt() { mount -t advfs -o experimental $DEV $M; }

cat > /tmp/small.py <<'P'
"""small.py files|check <top> <process> <files>: files with contents that their name tells
small.py large|same <file> <MiB>"""
import mmap, os, sys
cmd, top = sys.argv[1:3]
if cmd in ("files", "check"):
    me, n = int(sys.argv[3]), int(sys.argv[4])
    for i in range(n):
        d = f"{top}/many" if i % 2 else f"{top}/p{me}/{i // 1000}"
        if i < 2 or i % 1000 == 0:
            os.makedirs(d, exist_ok=True)
        name = f"{d}/{me}-{i}"
        want = (name[len(top):] * (i % 97 + 1)).encode() if i % 3 else b""
        if cmd == "files":
            with open(name, "wb") as f:
                f.write(want)
        else:
            with open(name, "rb") as f:
                if f.read() != want:
                    sys.exit(f"{name}: other contents")
else:
    mib = int(sys.argv[3])
    block = lambda i: (f"{os.path.basename(top)}/{i:08}|".encode() * 65536)[:1 << 20]
    if cmd == "large":
        fd = os.open(top, os.O_RDWR | os.O_CREAT)
        os.ftruncate(fd, mib << 20)
        with mmap.mmap(fd, mib << 20) as m:
            for i in range(mib):
                if i % 2:
                    os.pwrite(fd, block(i), i << 20)
                else:
                    m[i << 20:(i + 1) << 20] = block(i)
    else:
        with open(top, "rb") as f:
            for i in range(mib):
                if f.read(1 << 20) != block(i):
                    sys.exit(f"{top}: MiB {i} is wrong")
P

many() {	# files or check
	local i pids=() bad=0

	for i in 0 1 2 3 4 5 6 7; do
		python3 /tmp/small.py "$1" $M $i $((FILES * 1000 / 8)) & pids+=($!)
	done
	for i in "${pids[@]}"; do wait "$i" || bad=1; done
	return $bad
}
large() {	# large or same
	local i pids=() bad=0

	for i in 1 2 3; do
		python3 /tmp/small.py "$1" $M/large$i 400 & pids+=($!)
	done
	for i in "${pids[@]}"; do wait "$i" || bad=1; done
	return $bad
}

grep MemTotal /proc/meminfo
[ "$(awk '/^MemTotal/{print $2}' /proc/meminfo)" -gt 3500000 ] && sizes="4 64" || sizes=4
for bs in ${1:-$sizes}; do
	echo "== blocks of $bs KiB"
	/opt/advfs/mkfs_advfs -F -x v5 -b "${bs}k" $DEV > /tmp/err 2>&1 || {
		fail "mkfs: $(cat /tmp/err)"; continue; }
	memory "not mounted"
	mnt || { fail "mount"; continue; }
	memory "mounted"
	mkdir $M/many
	exec 9< $M/many
	SECONDS=0
	many files || fail "make files"
	memory "files, ${SECONDS} s"
	SECONDS=0
	large large || fail "large files"
	memory "large, ${SECONDS} s"
	if [ -x /xfstests/ltp/fsstress ]; then
		mkdir $M/s
		SECONDS=0
		/xfstests/ltp/fsstress -d $M/s -p 8 -n 4000 -s 1 > /tmp/stress 2>&1 ||
			fail "fsstress: $(tail -n 3 /tmp/stress)"
		memory "fsstress, ${SECONDS} s"
	fi
	SECONDS=0
	sync
	memory "sync, ${SECONDS} s"
	exec 9<&-
	umount $M || { fail "umount"; break; }
	memory "not mounted"
	command -v v5check > /dev/null && { v5check $DEV > /tmp/check 2>&1 || {
		fail "v5check"; head -n 20 /tmp/check; }; }
	mnt || { fail "mount again"; continue; }
	SECONDS=0
	many check || fail "files"
	large same || fail "large files"
	memory "read, ${SECONDS} s"
	umount $M || { fail "umount"; break; }
done
if dmesg | grep -E "page allocation failure|Out of memory|oom-kill|blocked for more"; then
	fail "the kernel had no memory, or something was stuck"
fi
echo "$failed failures"
[ $failed = 0 ]
