#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Make the volumes of version 4 here, and larger ones that are not in the
# repository. See README.md.
set -u
DEV=/dev/vda M=/mnt/test O=/out/volumes bad=0
fail() { echo "FAIL: $*"; bad=1; }
mkdir -p $O
umount $M 2> /dev/null

vol() { # name MB what
	local name=$1 mb=$2
	/opt/advfs/mkfs_advfs -F -s ${mb}m -d "$name" -f "fs-$name" $DEV \
	    > /dev/null < /dev/null || { fail "mkfs $name"; return; }
	mount -t advfs -o usrquota,grpquota $DEV $M || { fail "mount"; return; }
	python3 /images/fill.py $M "$3" || fail "$name"
	[ "$name" != kinds ] || quotas
	umount $M
	mount -t advfs $DEV $M && python3 /images/list.py $M > "$O/$name.list"
	umount $M
	/opt/advfs/fsck_advfs -n $DEV > "$O/$name.fsck" || fail "fsck $name"
	dd if=$DEV of="$O/$name.img" bs=1M count="$mb" iflag=direct \
	    conv=sparse status=none
	truncate -s "${mb}m" "$O/$name.img"
}

quotas() {
	local id
	chmod 777 $M
	quotacheck -ugc $M && quotaon -ug $M || fail "quotas"
	for id in 1000 2000 3000 70000; do
		setquota -u $id 1000 2001 10 20 $M
		setquota -g $id 0 0 5 0 $M
	done
	setquota -t -u 1000 2000 $M
	# Above a soft limit, so that a time runs
	setpriv --reuid=2000 --regid=3000 --clear-groups dd if=/dev/zero \
	    of=$M/user bs=1k count=1500 status=none || fail "a file of a user"
}

vol kinds 512 "kinds()"
vol pieces 256 "pieces(5000)"
vol names 64 "names(3000)"
vol many 512 "names(30000)"
# Every n-th file of a full volume is deleted
for n in 2 9 300; do
	vol "full$n" 64 "full($n)"
done
exit $bad
