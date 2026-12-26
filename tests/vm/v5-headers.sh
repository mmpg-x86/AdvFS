#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: what a mount does with copies of the header that are not equal, as after a
# power cut in the middle of a change, and with a journal that was damaged while the
# mount was read-only. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-headers.sh
set -u
M=/mnt/test W=/mnt/v5
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
cat > /tmp/v5hdr.py <<'P'
"""v5hdr.py <command> <image> ..."""
import struct, sys
CMD, IMAGE, ARGS = sys.argv[1], sys.argv[2], sys.argv[3:]
MAIN, NEAR = 131072, 196608
GEN, UUID, CRC = 8, 40, 508
table = []
for i in range(256):
    for _ in range(8):
        i = i >> 1 ^ (0x82F63B78 if i & 1 else 0)
    table.append(i)

def crc32c(b):
    c = 0xFFFFFFFF
    for x in b:
        c = c >> 8 ^ table[(c ^ x) & 255]
    return c ^ 0xFFFFFFFF

f = open(IMAGE, "r+b")

def get(at, n):
    f.seek(at)
    return f.read(n)

def put(at, b):
    f.seek(at)
    f.write(b)

def u(b, off, kind="Q"):
    return struct.unpack_from("<" + kind, b, off)[0]

first = get(MAIN, 512)
PLACE = {"main": MAIN, "near": NEAR, "far": u(first, 128)}
if CMD == "set":
    # place, by how much the generation goes up, visible UUID
    for i in range(0, len(ARGS), 3):
        at = PLACE[ARGS[i]]
        h = bytearray(get(at, 512))
        struct.pack_into("<Q", h, GEN, u(h, GEN) + int(ARGS[i + 1]))
        h[UUID:UUID + 16] = ARGS[i + 2].encode() * 16
        struct.pack_into("<I", h, CRC, crc32c(h[:CRC]))
        put(at, h)
elif CMD == "mark":
    # The copy of an upgrade that is not finished, with another generation
    at = PLACE[ARGS[0]]
    h = bytearray(get(at, 512))
    struct.pack_into("<Q", h, GEN, u(h, GEN) + int(ARGS[1]))
    struct.pack_into("<I", h, 76, 1)
    struct.pack_into("<I", h, CRC, crc32c(h[:CRC]))
    put(at, h)
elif CMD == "old":
    # The identifier of version 4, or nothing
    put(MAIN + 1372, struct.pack("<I", int(ARGS[0], 0)))
elif CMD == "nofar":
    # There is no far copy, and something else is there: an old marked copy
    put(0, b"boot" * 1024)
    h = bytearray(get(PLACE["far"], 512))
    struct.pack_into("<I", h, 76, 1)
    struct.pack_into("<I", h, CRC, crc32c(h[:CRC]))
    put(PLACE["far"], h)
    for at in MAIN, NEAR:
        h = bytearray(get(at, 512))
        struct.pack_into("<Q", h, 128, 0)
        struct.pack_into("<I", h, CRC, crc32c(h[:CRC]))
        put(at, h)
elif CMD == "sum":
    import hashlib
    print(hashlib.sha256(get(int(ARGS[0]), 65536)).hexdigest())
elif CMD == "far":
    print(PLACE["far"])
elif CMD == "spoil":
    at = PLACE[ARGS[0]] + 300
    put(at, bytes([get(at, 1)[0] ^ 1]))
elif CMD == "show":
    # All copies have to be equal: the generation and the UUID
    hs = [get(at, 512) for at in PLACE.values()]
    for h in hs:
        if u(h, CRC, "I") != crc32c(h[:CRC]):
            sys.exit("a copy with a wrong checksum")
        if h[:16] + h[24:CRC] != hs[0][:16] + hs[0][24:CRC]:
            sys.exit("the copies are not equal")
    print(u(hs[0], GEN), chr(hs[0][UUID]))
elif CMD == "log":
    # Change a byte in the middle of the segments that a replay needs, or in the newest
    # one. A second time puts it back.
    blk = u(first, 64, "I")
    unit = u(first, 68, "I")
    start = u(first, 104) * blk
    end = start + u(first, 112) * blk
    a = max((get(start + i * unit, 128) for i in (0, 1)), key=lambda a: u(a, 24))
    epoch, tail = u(a, 32), u(a, 48)
    seen = {}
    for at in range(start + 2 * unit, end, 4096):
        p = get(at, 64)
        # The one before this one on the same device had the same epoch
        if u(p, 0, "I") == 0x504C5641 and p[8:24] == first[24:40] and \
                u(p, 24) == epoch and u(p, 32) >= tail:
            seen.setdefault(u(p, 32), at)
    last = tail
    while last + 1 in seen:
        last += 1
    if ARGS[0] == "middle" and last - tail < 4:
        sys.exit(f"only segments {tail} to {last}")
    at = seen[(tail + last) // 2 if ARGS[0] == "middle" else last] + 100
    put(at, bytes([get(at, 1)[0] ^ 1]))
    print(f"segments {tail} to {last}, byte {at}")
P
bad=0
declare -a V
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
h() { local c=$1 i=$2; shift 2; python3 /tmp/v5hdr.py "$c" "$W/$i.img" "$@"; }
sum() { cat $W/1.img $W/2.img 2>/dev/null | sha256sum; }
detach() { local i; for i in "${!V[@]}"; do losetup -d "${V[$i]}"; done; V=(); }
# The images are only changed while no device has them in its cache
attach() { local i; for i; do V[$i]=$(losetup -f --show "$W/$i.img"); done; }
mnt() {		# rw or ro
	local o=experimental,$1
	[ -z "${V[2]:-}" ] || o=$o,volumes=${V[2]}
	mount -t advfs -o "$o" "${V[1]}" $M 2>/tmp/err
}
down() {
	python3 -c 'import fcntl, os, struct, sys
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 0x8004587d, struct.pack("I", 1))' $M
}

# What the copies have, if the mount can be writable, the generation and UUID after that
copies() {	# image, what, result, h set ...
	local i=$1 what=$2 want=$3 old got
	shift 3
	cp $W/1.good $W/1.img; cp $W/2.good $W/2.img
	what="$what of volume $i"
	h set "$i" "$@"
	old=$(sum)
	attach 1 2
	mnt ro || fail "$what: no read-only mount: $(cat /tmp/err)"
	[ "$(cat $M/file)" = contents ] || fail "$what: contents"
	if [ "$want" = refused ]; then
		mount -i -o remount,rw,experimental $M 2>/dev/null &&
		    fail "$what: writable after ro"
		umount $M
		mnt rw && { fail "$what: writable"; umount $M; }
		detach
		[ "$old" = "$(sum)" ] || fail "$what: it was written"
		return
	fi
	umount $M
	detach
	[ "$old" = "$(sum)" ] || fail "$what: written by a read-only mount"
	attach 1 2
	if [ $((RANDOM % 2)) = 0 ]; then
		mnt rw || fail "$what: not writable: $(cat /tmp/err)"
	else
		mnt ro
		mount -i -o remount,rw,experimental $M ||
		    fail "$what: not writable after ro"
	fi
	echo new > $M/new || fail "$what: write"
	umount $M
	mnt rw || fail "$what: no second mount: $(cat /tmp/err)"
	[ "$(cat $M/file $M/new)" = "$(printf 'contents\nnew')" ] ||
	    fail "$what: contents after it"
	umount $M
	detach
	got=$(h show "$i") || fail "$what: $got"
	[ "$got" = "$want" ] || fail "$what: generation and UUID $got, not $want"
}

headers() {	# KiB of a block
	local g1 g2 i old far
	truncate -s 200m $W/1.img; truncate -s 100m $W/2.img
	attach 1 2
	/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k "${V[1]}" > /tmp/err 2>&1 ||
	    { fail "mkfs $1: $(cat /tmp/err)"; detach; return 1; }
	mount -t advfs -o experimental "${V[1]}" $M || { fail "$1: no mount"; detach; return 1; }
	python3 -c 'import fcntl, os, struct, sys
fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 1 << 30 | 264 << 16 | ord("A") << 8 | 1,
            struct.pack("256sII", sys.argv[2].encode(), 0, 0))' $M "${V[2]}" ||
	    fail "$1: add"
	echo contents > $M/file
	umount $M
	detach
	h set 1 main 0 A near 0 A far 0 A
	h set 2 main 0 A near 0 A far 0 A
	cp $W/1.img $W/1.good; cp $W/2.img $W/2.good
	g1=$(h show 1) g2=$(h show 2); g1=${g1% *} g2=${g2% *}

	# A power cut between two of the writes, in any order. Volume 2 follows volume 1.
	copies 1 "a newer header" "$((g1 + 1)) B" main 1 B
	copies 1 "a newer near copy" "$((g1 + 1)) B" near 1 B
	copies 1 "a newer far copy" "$((g1 + 1)) B" far 1 B
	copies 1 "an older far copy" "$((g1 + 1)) B" main 1 B near 1 B
	copies 1 "an older header" "$((g1 + 1)) B" near 1 B far 1 B
	copies 2 "a newer header" "$((g2 + 2)) A" main 1 B
	copies 2 "a newer near copy" "$((g2 + 2)) A" near 1 B
	copies 2 "an older far copy" "$((g2 + 2)) A" main 1 B near 1 B
	copies 2 "only a new generation" "$((g2 + 1)) A" main 1 A
	# Not from a power cut
	for i in 1 2; do
		copies $i "another near copy" refused near 0 B
		copies $i "another far copy" refused far 0 B
		copies $i "another header" refused main 0 B
		copies $i "a far newer header" refused main 2 B
		copies $i "a far newer copy" refused near 2 A
		copies $i "a far older copy" refused main 1 A near 1 A far -1 A
	done
	# A copy with a wrong checksum is written again
	for i in near far; do
		cp $W/1.good $W/1.img; cp $W/2.good $W/2.img
		h spoil 1 $i; h spoil 2 $i
		attach 1 2
		mnt rw || fail "$1: the $i copies are damaged: $(cat /tmp/err)"
		umount $M; detach
		[ "$(h show 1)$(h show 2)" = "$g1 A$g2 A" ] ||
		    fail "$1: the $i copies are still damaged"
	done
	# As after a power cut at the end of an upgrade. Such a copy is never used.
	for i in "near 0" "near 1" "far 0" "far 5"; do
		cp $W/1.good $W/1.img; cp $W/2.good $W/2.img
		h mark 1 $i; h mark 2 $i
		old=$(sum)
		attach 1 2
		mnt ro || fail "$1: a marked copy, $i, read-only: $(cat /tmp/err)"
		umount $M
		[ "$old" = "$(sum)" ] || fail "$1: a marked copy, $i: written"
		mnt rw || fail "$1: a marked copy, $i: $(cat /tmp/err)"
		umount $M; detach
		[ "$(h show 1)$(h show 2)" = "$g1 A$g2 A" ] ||
		    fail "$1: a marked copy, $i, is still there"
	done
	# The last step of an upgrade from version 4 is missing, on one of the volumes
	for i in 1 2; do
		cp $W/1.good $W/1.img; cp $W/2.good $W/2.img
		h old $i 0x11081953
		old=$(sum)
		attach 1 2
		mnt ro || fail "$1: volume $i, identifier of version 4, read-only"
		[ "$(cat $M/file)" = contents ] || fail "$1: volume $i: contents"
		mount -i -o remount,rw,experimental $M 2>/dev/null &&
		    fail "$1: volume $i, identifier of version 4: writable after ro"
		dmesg | tail -n 3 | grep -q "is not finished" || fail "$1: volume $i: no message"
		umount $M
		mnt rw 2>/dev/null &&
		    { fail "$1: volume $i, identifier of version 4: writable"; umount $M; }
		detach
		[ "$old" = "$(sum)" ] || fail "$1: volume $i, identifier of version 4: written"
		h old $i 0
		attach 1 2
		mnt rw || fail "$1: volume $i: not writable after the upgrade"
		umount $M; detach
	done
	# Without a far copy, its place can belong to a file
	cp $W/1.good $W/1.img; cp $W/2.good $W/2.img
	far=($(h far 1) $(h far 2))
	h nofar 1; h nofar 2
	old=$(h sum 1 ${far[0]})$(h sum 2 ${far[1]})$(h sum 2 0)
	attach 1 2
	mnt rw || fail "$1: no far copy: $(cat /tmp/err)"
	umount $M
	mnt rw || fail "$1: no far copy, again: $(cat /tmp/err)"
	# The bitmap still has the blocks of the copy, and so somebody uses them
	python3 -c 'import errno, fcntl, os, struct, sys
try:
    fcntl.ioctl(os.open(sys.argv[1], os.O_RDONLY), 1 << 30 | 264 << 16 | ord("A") << 8 | 2,
                struct.pack("256sII", b"", 2, 0))
except OSError as e:
    sys.exit(e.errno != errno.EBUSY)
sys.exit(1)' $M || fail "$1: no far copy: remove"
	dmesg | tail -n 5 | grep -q "still has $((64 / $1)) blocks" ||
	    fail "$1: no far copy: other blocks"
	umount $M; detach
	[ "$old" = "$(h sum 1 ${far[0]})$(h sum 2 ${far[1]})$(h sum 2 0)" ] ||
	    fail "$1: written where a far copy could be"
	rm $W/*.img $W/*.good
}

# A journal that is damaged after a mount has read it: the mount must not get writable,
# as a program that repairs the filesystem can have written blocks already
journal() {	# KiB of a block
	local how old
	truncate -s 200m $W/1.img
	for how in middle newest quiet; do
		attach 1
		/opt/advfs/mkfs_advfs -F -x v5 -b "$1"k "${V[1]}" > /tmp/err 2>&1
		mnt rw || { fail "journal $1: no mount"; detach; return; }
		for i in {1..20}; do echo $i > $M/f$i; sync $M/f$i; done
		if [ $how = quiet ]; then
			mount -o remount,ro $M || fail "journal $1: remount ro"
		else
			down; umount $M
			mnt ro || fail "journal $1: no mount after a crash"
		fi
		[ "$(ls $M | wc -l)" = 20 ] || fail "journal $1: files"
		h log 1 $how || fail "journal $1: $how"
		old=$(sum)
		mount -i -o remount,rw,experimental $M 2>/dev/null &&
		    fail "journal $1: $how is damaged, and it is writable"
		dmesg | tail -n 4 | grep -q "changed since the mount" ||
		    fail "journal $1, $how: no message"
		[ "$(cat $M/f20)" = 20 ] || fail "journal $1, $how: contents"
		[ "$old" = "$(sum)" ] || fail "journal $1, $how: it was written"
		if [ $how = middle ]; then
			# Later segments tell that this one was there
			umount $M
			mnt rw && { fail "journal $1: a new mount"; umount $M; }
			[ "$old" = "$(sum)" ] || fail "journal $1: written by a new mount"
			h log 1 $how > /dev/null
			mnt rw || fail "journal $1: no mount when it is right again"
		else
			h log 1 $how > /dev/null
			mount -i -o remount,rw,experimental $M ||
			    fail "journal $1, $how: not writable when it is right again"
		fi
		echo new > $M/new || fail "journal $1, $how: write"
		umount $M
		mnt rw && [ "$(ls $M | wc -l)" = 21 ] || fail "journal $1, $how: files in the end"
		umount $M
		detach
	done
	rm $W/1.img
}

page=$(getconf PAGESIZE)
for bs in 4 16 64; do
	[ $((bs * 1024)) -gt "$page" ] && ! grep -q TRANSPARENT_HUGEPAGE=y /proc/config 2>/dev/null &&
	    ! [ -d /sys/kernel/mm/transparent_hugepage ] && break
	echo "== blocks of $bs KiB"
	headers $bs || break
	journal $bs
done
echo "$bad failures"
[ $bad = 0 ]
