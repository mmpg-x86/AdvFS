#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Whether fsck_advfs --upgrade understands all that the kernel and the quota
# tools write to a volume of version 4. For scripts/qemu-xfstests.sh, which runs
# it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/upgrade-check.sh
set -u
DEV=/dev/vda M=/mnt/test
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }

# expected exit status, and then texts that must be in the output
try() {
	local want=$1 have text
	shift
	/opt/advfs/fsck_advfs -nv --upgrade $DEV > /tmp/up.log 2>&1
	have=$?
	[ $have = "$want" ] || { fail "exit status $have, not $want"; cat /tmp/up.log; }
	for text; do
		grep -qF -- "$text" /tmp/up.log || { fail "not there: $text"; cat /tmp/up.log; }
	done
}

for format in vfsv0 vfsv1; do
	echo "== $format"
	/opt/advfs/mkfs_advfs -F -s 512m -d up -f default $DEV > /dev/null || exit 1
	mount -t advfs -o usrquota,grpquota $DEV $M || exit 1

	mkdir $M/dir $M/dir/sub
	echo text > $M/file
	ln $M/file $M/dir/hard
	ln -s file $M/link
	ln -s "$(printf 'x%.0s' {1..4000})" $M/longlink
	mkfifo $M/fifo
	mknod $M/dev b 259 70000
	truncate -s 1G $M/sparse
	# Many extents, so that the map needs more cells
	for i in {0..299}; do
		dd if=/dev/zero of=$M/sparse bs=8k count=1 seek=$((i * 3)) conv=notrunc status=none
	done
	fallocate -n -l 1M $M/file || fail "fallocate"
	setfattr -n user.short -v value $M/file || fail "setfattr"
	setfattr -n user.long -v "$(printf 'y%.0s' {1..1200})" $M/file || fail "long setfattr"
	setfattr -n trusted.t -v value $M/dir || fail "trusted"
	setfattr -n user.gone -v value $M/dir && setfattr -x user.gone $M/dir
	setfacl -m u:1000:rw,g:1000:r $M/file || fail "setfacl"
	setfacl -d -m u:1000:rwx $M/dir || fail "default setfacl"
	chattr +i $M/fifo 2>/dev/null
	chattr +a $M/file || fail "chattr"
	for i in {1..400}; do echo $i > $M/dir/f$i; done
	rm $M/dir/f1*

	quotacheck -F $format -ugc $M || fail "quotacheck"
	quotaon -F $format -ug $M || fail "quotaon"
	setquota -F $format -t 1000 2000 -u $M || fail "grace"
	want=()
	# Ids that need several blocks on each level
	for id in 1 255 256 65535 65536 70000 16777216 4000000000; do
		setquota -F $format -u $id $((id % 1000 + 1)) $((id % 1000 + 2)) 3 4 $M ||
			fail "setquota $id"
		want+=("/aquota.user: id $id: KiB $((id % 1000 + 1)) soft, $((id % 1000 + 2)) hard, until 0; files 3 soft, 4 hard, until 0")
	done
	setquota -F $format -g 5 0 77 0 0 $M || fail "setquota for a group"
	# Above the soft limit: the time runs
	setquota -F $format -u 3000 8 800 0 0 $M || fail "setquota 3000"
	dd if=/dev/zero of=$M/over bs=8k count=20 status=none
	chown 3000 $M/over
	until=$(quota -F $format -u -v -w -p 3000 2>/dev/null | awk '$1 ~ "^/dev" { print $5 }')
	[ "${until:-0}" -gt 0 ] || fail "no time runs"
	quotaoff -ug $M || fail "quotaoff"
	umount $M || fail "umount"
	/opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { fail "fsck"; tail /tmp/fsck.log; }

	try 0 "${want[@]}" \
	    "/aquota.user: id 3000: KiB 8 soft, 800 hard, until $until; files 0 soft" \
	    "/aquota.group: id 5: KiB 0 soft, 77 hard" \
	    "/aquota.user: 9 users have limits, quotas will be on" \
	    "/aquota.group: 1 groups have limits, quotas will be on" \
	    "/aquota.user: grace for KiB 1000 seconds, for files 2000" \
	    "Nothing on this volume forbids the upgrade"
done

echo "== after a crash"
mount -t advfs $DEV $M || exit 1
echo more > $M/new
sync -f $M
/xfstests/src/godown $M
umount $M
try 8 "The volume was not unmounted"
/opt/advfs/fsck_advfs -p $DEV > /tmp/fsck.log 2>&1
[ $? -le 1 ] || { fail "fsck -p"; cat /tmp/fsck.log; }
try 0 "Nothing on this volume forbids the upgrade"

echo "$bad failures"
[ $bad = 0 ]
