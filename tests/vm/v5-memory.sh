#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Folders of version 5 without an index on the disk have one in memory. It has to go when
# the memory is needed, although the folder is in use, and nobody may notice that.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-memory.sh [names] [seconds]
set -u
M=/mnt/test W=/mnt/v5 NAMES=${1:-100000} SECS=${2:-60} failed=0
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1

fail() { echo "FAIL: $*"; failed=$((failed + 1)); }
# Objects of at most 128 bytes that are counted for a group: a name has one of them
# (KASAN keeps those that were freed for a while, so it cannot tell)
grep -q ' kasan_report$' /proc/kallsyms && KASAN=y || KASAN=
small() { awk '/^kmalloc-cg-(16|32|64|96|128) /{n += $2} END{print n + 0}' /proc/slabinfo; }

cat > /tmp/names.py <<'P'
"""names.py make <folder> <names> | churn <folder> <seconds> <processes>"""
import os, random, sys, time
D = sys.argv[2]
if sys.argv[1] == "make":
    os.makedirs(D, exist_ok=True)
    for i in range(int(sys.argv[3])):
        os.close(os.open(f"{D}/file{i}", os.O_CREAT | os.O_EXCL))
    sys.exit()

def churn(me, end):
    """Names of its own, and it knows which of them there are"""
    rnd, have, ops = random.Random(me), set(), 0
    fd = os.open(D, os.O_RDONLY)
    while time.time() < end:
        n = f"p{me}-{rnd.randrange(3000)}"
        if rnd.random() < 0.5:
            try:
                os.stat(n, dir_fd=fd)
                there = True
            except FileNotFoundError:
                there = False
            if there != (n in have):
                sys.exit(f"{n}: found {there}, and that is wrong")
        elif n in have:
            os.unlink(n, dir_fd=fd)
            have.remove(n)
        else:
            os.close(os.open(n, os.O_CREAT | os.O_EXCL, dir_fd=fd))
            have.add(n)
        ops += 1
    got = {e for e in os.listdir(D) if e.startswith(f"p{me}-")}
    if got != have:
        sys.exit(f"process {me}: {len(got ^ have)} names differ")
    print(f"process {me}: {ops} steps, {len(have)} names", flush=True)

pids = []
for me in range(int(sys.argv[4])):
    pid = os.fork()
    if not pid:
        churn(me, time.time() + int(sys.argv[3]))
        sys.exit()
    pids.append(pid)
sys.exit(any(os.waitpid(p, 0)[1] for p in pids))
P

for bs in 4 64; do
	echo "== blocks of $bs KiB"
	rm -f $W/1.img
	truncate -s 1g $W/1.img
	/opt/advfs/mkfs_advfs -F -x v5 -b ${bs}k $W/1.img > /tmp/err 2>&1 || {
		fail "mkfs: $(cat /tmp/err)"; continue; }
	mount -t advfs -o loop,experimental $W/1.img $M || {
		fail "mount"; continue; }
	python3 /tmp/names.py make $M/d "$NAMES" || fail "make"
	sync
	for _ in 1 2 3; do echo 3 > /proc/sys/vm/drop_caches; done
	exec 9< $M/d
	before=$(small)
	stat $M/d/nothing 2>/dev/null && fail "a name that is not there"
	with=$(small)
	# The first time finds that it was used
	for _ in 1 2 3; do echo 2 > /proc/sys/vm/drop_caches; done
	after=$(small)
	echo "small objects: $before without the index, $with with it, $after when memory was needed"
	[ -n "$KASAN" ] || [ $((with - before)) -gt $((NAMES * 9 / 10)) ] ||
		fail "there was no index"
	[ -n "$KASAN" ] || [ $((after - before)) -lt $((NAMES / 10)) ] || fail "the index is still there"
	stat $M/d/file$((NAMES - 1)) > /dev/null || fail "a name that is there"

	while sleep 0.05; do echo 2 > /proc/sys/vm/drop_caches; done &
	drop=$!
	python3 /tmp/names.py churn $M/d "$SECS" 8 || fail "churn"
	kill $drop
	wait $drop 2>/dev/null
	n=$(ls $M/d | grep -c ^file)
	[ "$n" = "$NAMES" ] || fail "$n of $NAMES names"
	exec 9<&-
	# With an index in memory
	stat $M/d/nothing 2>/dev/null
	umount $M || fail "umount"
	if command -v v5check > /dev/null; then
		v5check $W/1.img > /tmp/check 2>&1 || { fail "v5check"; head -n 20 /tmp/check; }
	fi
done
umount $W
echo "$failed failures"
[ $failed = 0 ]
