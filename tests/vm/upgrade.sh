#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Volumes that the module has filled as version 4, and what it sees after an
# upgrade to version 5, after the way back, and after another upgrade. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/upgrade.sh
# What the volumes are is in tests/upgrade/README.md.
#
# test images: tests/upgrade
set -u
DEV=/dev/vda M=/mnt/test U=/tmp/undo
HDR=131072 OLD_ID=132444
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
umount $M 2> /dev/null

# expected exit status, a text that must be in the output, arguments
fsck() {
	local want=$1 text=$2 have
	shift 2
	/opt/advfs/fsck_advfs "$@" $DEV > /tmp/fsck.log 2>&1
	have=$?
	[ $have = "$want" ] && grep -qF -- "$text" /tmp/fsck.log || {
		fail "fsck_advfs $*: exit status $have, not $want, or not there: $text"
		head -40 /tmp/fsck.log
	}
}

# All files with their contents, attributes and times. The size of a folder is
# another one in version 5.
list() {
	mount -t advfs -o ro $DEV $M || { fail "read-only mount"; return; }
	python3 /images/list.py $M |
	    awk -F'|' -v OFS='|' '$2 == "d" { $6 = 0 } { print }' > "$1"
	umount $M
}
same() {
	list /tmp/now
	cmp -s "$1" /tmp/now || {
		fail "$2: files differ"
		diff "$1" /tmp/now | cut -c1-300 | head -20
	}
}

change() {
	find $M -xdev -type f -size +1 2> /dev/null | head -50 |
	    while read -r f; do echo more >> "$f"; done 2> /dev/null
	mkdir "$M/$1" || return
	for i in {1..300}; do echo "$i" > "$M/$1/$i"; done
	cp /usr/bin/bash "$M/$1/" || return
	sync
	cmp /usr/bin/bash "$M/$1/bash"
}

for xz in /images/*.img.xz; do
	name=$(basename "$xz" .img.xz)
	echo "== $name"
	blkdiscard -z $DEV
	xz -dc "$xz" | dd of=$DEV bs=1M iflag=fullblock conv=sparse,fsync \
	    status=none
	rm -f $U.1 $U.2 $U.3
	list /tmp/first

	fsck 1 "has version 5 now" -U $U.1
	fsck 0 CLEAN -n --strict
	same /tmp/first "version 5"
	# Only a mount that writes ends the way back
	fsck 1 "The volume has version 4" -R $U.1
	fsck 0 CLEAN -n --strict
	same /tmp/first "version 4 again"

	# Version 4 goes on, and the first undo file is no way back to before that
	mount -t advfs $DEV $M || { fail "mount of version 4"; continue; }
	change four || fail "changes in version 4"
	umount $M
	fsck 0 CLEAN -n
	list /tmp/second
	fsck 1 "its files were left as they are" -R $U.1
	same /tmp/second "an old undo file"
	fsck 0 CLEAN -n
	/opt/advfs/fsck_advfs -p $DEV > /dev/null 2>&1

	fsck 1 "has version 5 now" -U $U.2
	fsck 8 "no way back" -R $U.1
	same /tmp/second "version 5 again"

	# The old identifier: the upgrade was interrupted
	printf '\x53\x19\x08\x11' |
	    dd of=$DEV bs=1 seek=$OLD_ID conv=notrunc,fsync status=none
	fsck 4 "has not finished" -n
	same /tmp/second "an upgrade that was interrupted"
	mount -t advfs -o experimental $DEV $M 2> /dev/null
	if grep -q " $M advfs rw" /proc/mounts; then
		fail "a writable mount before the upgrade is finished"
	fi
	umount $M 2> /dev/null
	fsck 1 "was finished" -p
	# That does not end the way back, nor does a damaged header
	dd if=/dev/urandom of=$DEV bs=512 count=1 seek=$((HDR / 512)) \
	    conv=notrunc,fsync status=none
	fsck 1 "The volume has version 4" -R $U.2
	same /tmp/second "back after a damaged header"

	fsck 1 "has version 5 now" -U $U.3
	opt=experimental
	[ "$name" != kinds ] || opt+=,usrquota,grpquota
	mount -t advfs -o $opt $DEV $M || { fail "mount of version 5"; continue; }
	umount $M
	fsck 8 "mounted to write" -R $U.3
	same /tmp/second "after a mount that changed no file"
	mount -t advfs -o $opt $DEV $M || { fail "second mount"; continue; }
	[ "$name" != kinds ] ||
	    ! setpriv --reuid=2000 --regid=3000 --clear-groups dd \
	    if=/dev/zero of=$M/user oflag=append conv=notrunc bs=1k count=1500 \
	    status=none 2> /dev/null || fail "a quota limit is not kept"
	change five || fail "changes in version 5"
	umount $M
	fsck 0 CLEAN -n --strict
	fsck 8 "no way back" -R $U.3
done
[ $bad = 0 ] || echo "$bad failed"
exit $((bad > 0))
