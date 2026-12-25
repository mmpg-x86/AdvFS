#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: swap files, on a filesystem with two volumes.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-swap.sh
set -u
M=/mnt/test A=${TEST_DEV:-/dev/vda} B=${SCRATCH_DEV:-/dev/vdb}
umount $M 2>/dev/null
mkdir -p $M
cat > /tmp/v5swap.py <<'P'
"""v5swap.py <command> ..."""
import ctypes, errno, fcntl, hashlib, mmap, os, struct, sys
libc = ctypes.CDLL(None, use_errno=True)
CMD, ARGS = sys.argv[1], sys.argv[2:]

def data(name, size):
    return (hashlib.sha256(name.encode()).digest() * (size // 32 + 1))[:size]

if CMD == "volume":
    # mount point, number of the ioctl, device or number, what it returns
    path, vd = (ARGS[2], 0) if ARGS[1] == "1" else ("", int(ARGS[2]))
    try:
        fcntl.ioctl(os.open(ARGS[0], os.O_RDONLY),
                    1 << 30 | 264 << 16 | ord("A") << 8 | int(ARGS[1]),
                    struct.pack("256sII", path.encode(), vd, 0))
        got = "OK"
    except OSError as e:
        got = errno.errorcode[e.errno]
    if got != ARGS[3]:
        sys.exit(f"volume: {got}, not {ARGS[3]}")
elif CMD == "press":
    # MiB that go to the swap files and come back, three times, with other contents
    n = int(ARGS[0])
    m = mmap.mmap(-1, n << 20)
    m.madvise(mmap.MADV_NOHUGEPAGE)
    for turn in range(3):
        for i in range(n << 8):
            m[i << 12:(i << 12) + 24] = struct.pack("QQQ", i, turn, i * 7919)
        m.madvise(21)		# MADV_PAGEOUT
        used = sum(int(l.split()[3]) for l in open("/proc/swaps").readlines()[1:])
        if used < n << 9:
            sys.exit(f"only {used} KiB are in the swap files")
        for i in range(n << 8):
            if m[i << 12:(i << 12) + 24] != struct.pack("QQQ", i, turn, i * 7919):
                sys.exit(f"page {i} is wrong in turn {turn}")
elif CMD == "refused":
    # Nothing may change a swap file that is in use
    def call(what, fn, want):
        try:
            fn()
            got = 0
        except OSError as e:
            got = e.errno
        if got not in want:
            sys.exit(f"{what}: {got}")
    f = os.open(ARGS[0], os.O_RDWR)
    def falloc(mode):
        if libc.fallocate(f, mode, ctypes.c_long(1 << 20), ctypes.c_long(1 << 20)):
            raise OSError(ctypes.get_errno(), "")
    call("write", lambda: os.pwrite(f, b"x", 5000), (errno.ETXTBSY,))
    call("truncate", lambda: os.ftruncate(f, 4096), (errno.ETXTBSY,))
    call("map", lambda: mmap.mmap(f, 4096), (errno.ETXTBSY,))
    call("unlink", lambda: os.unlink(ARGS[0]), (errno.EPERM,))
    for mode in (0, 1, 3, 8, 16, 32):
        call(f"fallocate {mode}", lambda: falloc(mode), (errno.ETXTBSY,))
elif CMD == "write":
    for i in range(int(ARGS[1])):
        with open(f"{ARGS[0]}/{i}", "wb") as f:
            f.write(data(f"{i}", 1000000 + i * 111))
elif CMD == "check":
    for i in range(int(ARGS[1])):
        with open(f"{ARGS[0]}/{i}", "rb") as f:
            if f.read() != data(f"{i}", 1000000 + i * 111):
                sys.exit(f"file {i} is wrong")
P
bad=0
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
py() { python3 /tmp/v5swap.py "$@"; }
check() {
	command -v v5check >/dev/null || return 0
	v5check "$@" > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return; }
	fail "v5check"; head -n 20 /tmp/check
}
page=$(getconf PAGESIZE)
for bs in ${V5_BLOCKS:-4 16 64}; do
	echo "== blocks of $bs KiB"
	wipefs -qa "$B"
	/opt/advfs/mkfs_advfs -F -x v5 -b "$bs"k "$A" > /tmp/err 2>&1 ||
	    { fail "mkfs $bs: $(cat /tmp/err)"; break; }
	if ! mount -t advfs -o experimental "$A" $M; then
		[ $((bs * 1024)) -gt "$page" ] && { echo "no blocks of $bs KiB"; break; }
		fail "$bs: no mount"; break
	fi
	py volume $M 1 "$B" OK || { fail "$bs: add"; umount $M; break; }
	if [ $((bs * 1024)) -gt "$page" ]; then
		# Linux has no swap files with such blocks, see swapon in mm/swapfile.c
		fallocate -l 64m $M/swap; chmod 600 $M/swap; mkswap $M/swap > /dev/null
		swapon $M/swap 2>/dev/null &&
		    { fail "$bs: blocks that are larger than a page"; swapoff $M/swap; }
		umount $M; check "$A" "$B"
		continue
	fi
	mkdir $M/before $M/after
	py write $M/before 200
	# The volume of a file is a matter of chance, so take some
	for i in 1 2 3 4 5 6 7 8; do
		if [ $((i % 2)) = 0 ]; then
			fallocate -l 64m $M/swap$i
		else
			head -c 64m /dev/zero > $M/swap$i
		fi
		chmod 600 $M/swap$i
		mkswap $M/swap$i > /dev/null || fail "$bs: mkswap"
		swapon -p 5 $M/swap$i || fail "$bs: swapon $i"
	done
	py write $M/after 200 & kid=$!
	py press 400 || fail "$bs: memory"
	wait $kid || fail "$bs: write"
	for i in 1 2; do py refused $M/swap$i || fail "$bs: change swap$i"; done
	py volume $M 2 2 ETXTBSY || fail "$bs: remove a volume with a swap file"
	py press 200 || fail "$bs: memory after that"
	umount $M 2>/dev/null && fail "$bs: umount"
	for i in 1 2 3 4 5 6 7 8; do swapoff $M/swap$i || fail "$bs: swapoff $i"; done
	py check $M/before 200 || fail "$bs: files from before"
	py check $M/after 200 || fail "$bs: files from after"
	truncate -s 64m $M/hole; mkswap $M/hole > /dev/null 2>&1
	swapon $M/hole 2>/dev/null && { fail "$bs: a hole"; swapoff $M/hole; }
	# The volumes are too small for a file with pieces on only one of them
	rm $M/swap?
	fallocate -l 1100m $M/big && chmod 600 $M/big && mkswap $M/big > /dev/null ||
	    fail "$bs: big"
	swapon $M/big 2>/dev/null && { fail "$bs: a file on two volumes"; swapoff $M/big; }
	dmesg | tail -n 3 | grep -q "outside the main device" || fail "$bs: big, no message"
	rm $M/big
	py volume $M 2 2 OK || fail "$bs: remove"
	py check $M/before 200 || fail "$bs: files after the removal"
	umount $M || fail "$bs: umount in the end"
	check "$A"
done
echo "$bad failures"
[ $bad = 0 ]
