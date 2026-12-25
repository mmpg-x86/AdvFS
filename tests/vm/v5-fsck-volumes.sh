#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Version 5: what fsck_advfs says when adding or removing a volume is interrupted at
# any moment, and that the filesystem still works after it. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-fsck-volumes.sh
# kernel modules: dm-delay
set -u
M=/mnt/test W=/mnt/v5
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=4g none $W || exit 1
cat > /tmp/vol.py <<'P'
"""vol.py add <device> | remove <number> | cancel <number> | down"""
import fcntl, os, struct, sys
fd = os.open("/mnt/test", os.O_RDONLY)
cmd = sys.argv[1]
if cmd == "down":
    fcntl.ioctl(fd, 0x8004587d, struct.pack("I", 1))
else:
    name, vd = (sys.argv[2], 0) if cmd == "add" else ("", int(sys.argv[2]))
    fcntl.ioctl(fd, 1 << 30 | 264 << 16 | ord("A") << 8 | (1 if cmd == "add" else 2),
                struct.pack("256sII", name.encode(), vd, cmd == "cancel"))
P
bad=0
declare -a V
declare -A seen
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
vol() { python3 /tmp/vol.py "$@" 2>/dev/null; }
mnt() { mount -t advfs -o "experimental${1:+,volumes=$1}" "${V[1]}" $M; }
attach() { V[1]=$(losetup -f --show $W/1.img); V[2]=$(losetup -f --show $W/2.img); }
detach() { losetup -d "${V[1]}"; losetup -d "${V[2]}"; }

# fsck <what> <option> <image> ...
fsck() {
	local what=$1 opt=$2 rc
	shift 2
	/opt/advfs/fsck_advfs "$opt" "$@" > /tmp/fsck.log 2>&1
	rc=$?
	if [ $rc = 0 ] || { [ $rc = 1 ] && [ "$opt" = -p ]; }; then
		grep -q '\[ERR\]' /tmp/fsck.log || return 0
	fi
	fail "$what: fsck_advfs $opt: exit status $rc"
	head -n 20 /tmp/fsck.log
	return 1
}

# After the crash: nothing is damage, with both disks, and -p changes no contents
after() {
	local what=$1 state=used
	/opt/advfs/fsck_advfs -n $W/1.img $W/2.img > /tmp/fsck.log 2>&1
	two=$W/2.img
	if grep -q "no good header" /tmp/fsck.log; then
		# Everything was done, or nothing yet
		state=none two=
	fi
	fsck "$what" -n $W/1.img $two
	grep -q "was being added" /tmp/fsck.log && state=adding
	grep -q "is being removed" /tmp/fsck.log && state=removing
	grep -q "does not belong" /tmp/fsck.log && state=left
	seen[$state]=$((${seen[$state]:-0} + 1))
	sum=$(sha256sum < $W/2.img)
	fsck "$what, $state" -p $W/1.img $two
	case $state in
	adding|left|none)
		[ "$sum" = "$(sha256sum < $W/2.img)" ] ||
		    fail "$what, $state: it has written to the other disk"
		fsck "$what, $state, one disk" -n $W/1.img ;;
	*)
		fsck "$what, $state, again" -n $W/1.img $W/2.img ;;
	esac
	attach
	if [ $state = none ]; then mnt ""; else mnt "${V[2]}"; fi ||
	    { fail "$what, $state: no mount"; detach; return 1; }
	(cd $M && sha256sum --quiet -c /tmp/sums) || fail "$what, $state: contents"
	return 0
}

run() {		# KiB of a block, moments
	local bs=$1 i kid t0 t1 all two
	truncate -s 0 $W/1.img $W/2.img
	truncate -s 200m $W/1.img; truncate -s 300m $W/2.img
	attach
	/opt/advfs/mkfs_advfs -F -x v5 -b "$bs"k "${V[1]}" > /tmp/err 2>&1 ||
	    { fail "mkfs $bs: $(cat /tmp/err)"; detach; return 1; }
	mnt "" 2>/dev/null || { echo "no blocks of $bs KiB"; detach; return 1; }
	vol add "${V[2]}" || fail "$bs: add"
	mkdir $M/d
	for i in {1..300}; do
		head -c $((RANDOM * 8)) /dev/urandom > $M/d/$i
		ln $M/d/$i $M/link$i
	done
	setfattr -n user.x -v "$(printf 'x%.0s' {1..3000})" $M/d
	(cd $M && find . -type f -print0 | xargs -0 sha256sum) > /tmp/sums
	umount $M
	detach
	cp $W/1.img $W/1.good; cp $W/2.img $W/2.good

	# How long the removal takes
	attach
	mnt "${V[2]}" || { fail "$bs: no mount"; detach; return 1; }
	t0=$(date +%s%N)
	vol remove 2 || fail "$bs: remove"
	t1=$(date +%s%N)
	all=$(((t1 - t0) / 1000))
	umount $M; detach
	fsck "$bs: after the removal" -n $W/1.img
	cp $W/1.img $W/1.one; cp $W/2.img $W/2.one

	for i in $(seq 1 "$2"); do
		cp $W/1.good $W/1.img; cp $W/2.good $W/2.img
		attach
		mnt "${V[2]}" || { fail "$bs: no mount"; detach; return 1; }
		vol remove 2 & kid=$!
		sleep "$(awk "BEGIN { print $all * $i / $2 / 1e6 }")"
		vol down
		wait $kid
		umount $M; detach
		after "$bs KiB, removal $i" || continue
		case $((i % 3)) in
		0) vol cancel 2 ;;
		1) vol remove 2 ;;
		esac
		(cd $M && sha256sum --quiet -c /tmp/sums) || fail "$bs, $i: contents at the end"
		umount $M; detach
		[ -z "$two" ] || [ $((i % 3)) = 1 ] ||
		    fsck "$bs KiB, removal $i, at the end" -n $W/1.img $W/2.img
		[ -n "$two" ] && [ $((i % 3)) != 1 ] ||
		    fsck "$bs KiB, removal $i, at the end" -n $W/1.img
	done
	for i in $(seq 1 "$2"); do
		cp $W/1.one $W/1.img; cp $W/2.one $W/2.img
		attach
		mnt "" || { fail "$bs: no mount"; detach; return 1; }
		# Only writes are slow
		dmsetup create slow --table "0 $(blockdev --getsz "${V[2]}") delay ${V[2]} 0 0 ${V[2]} 0 20" ||
		    { fail "no dm-delay"; umount $M; detach; return 1; }
		vol add /dev/mapper/slow & kid=$!
		sleep "$(awk "BEGIN { print 0.6 * $i / $2 }")"
		vol down
		wait $kid
		umount $M
		dmsetup remove slow || fail "$bs: dmsetup remove"
		detach
		after "$bs KiB, adding $i" || continue
		umount $M; detach
		fsck "$bs KiB, adding $i, at the end" -n $W/1.img $two
	done
	rm $W/*
}

for bs in 4 16 64; do
	echo "== blocks of $bs KiB"
	run $bs 24 || break
done
for i in "${!seen[@]}"; do echo "$i: ${seen[$i]} times"; done
echo "$bad failures"
[ $bad = 0 ]
