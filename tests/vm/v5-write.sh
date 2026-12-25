#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Writable mounts of version 5. After each step the volume is checked by v5check
# if that is in the guest tools, and by another mount. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-write.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
page=$(getconf PAGESIZE)
bad=0 V=
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
mnt() { mount -t advfs -o "experimental,$1" "$V" $M 2>/tmp/err; }
check() {
	command -v v5check >/dev/null || return 0
	v5check $I > /tmp/check 2>&1 && return 0
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}
# A header without its place and its checksum
hdr() { od -An -tx1 -j $(($1 + 24)) -N 484 $I | sha256sum; }
# 1 byte in the volume is another one
spoil() {
	printf "\\x$(printf %02x $(($(od -An -tu1 -j "$1" -N1 $I) ^ 255)))" |
	    dd of=$I bs=1 seek="$1" conv=notrunc 2>/dev/null
}

mounts() {	# block size
	local far=$(($(stat -c %s $I) / 65536 * 65536 - 65536)) a
	a=$(sha256sum < $I)
	mount -t advfs "$V" $M && {
		touch $M/x 2>/dev/null && fail "$1: written without experimental"
		umount $M
	}
	[ "$a" = "$(sha256sum < $I)" ] || fail "$1: changed without experimental"
	mnt rw,norecovery && { grep -q " $M advfs ro" /proc/mounts ||
	    fail "$1: writable with norecovery"; umount $M; }

	# Copies that differ are equal after the mount
	losetup -d "$V"
	spoil 196700
	spoil $((far + 100))
	# The copy of the block with the cells of the metadata
	meta=$(od -An -tu8 -j $((131072 + 176)) -N8 $I)
	spoil $((meta * $1 * 1024 + 1000))
	V=$(losetup -f --show $I)
	mnt rw || { fail "$1: no mount: $(cat /tmp/err)"; return; }
	grep -q " $M advfs rw" /proc/mounts || fail "$1: not writable"
	sync -f $M
	mount -o remount,ro $M || fail "$1: remount,ro"
	check "$1: remounted"
	mount -o remount,rw $M || fail "$1: remount,rw"
	umount $M
	mount -t advfs "$V" $M
	mount -o remount,rw $M 2>/dev/null && fail "$1: writable after ro"
	umount $M
	sync
	for pos in 196608 $far; do
		[ "$(hdr 131072)" = "$(hdr $pos)" ] ||
		    fail "$1: the copy of the header at $pos is still wrong"
	done
	check "$1: empty mount"
}

for bs in 4 16 64; do
	truncate -s 0 $I; truncate -s 300m $I
	if ! /opt/advfs/mkfs_advfs -x v5 -b ${bs}k $I > /tmp/err 2>&1; then
		echo "mkfs does not know version 5"; exit 77
	fi
	V=$(losetup -f --show $I)
	dmesg -C
	if ! mnt rw; then
		if [ $((bs * 1024)) -gt "$page" ] &&
		    dmesg | grep -q 'can only use up to'; then
			echo "blocks of $bs KiB: not with this kernel"
		else
			fail "$bs: no mount: $(cat /tmp/err)"
		fi
		losetup -d "$V"
		continue
	fi
	umount $M
	check "$bs: new"
	mounts $bs
	losetup -d "$V"
	echo "blocks of $bs KiB: done"
done
umount $W
[ $bad = 0 ]
