#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# When a name is on disk after a power failure, so are the times and links of
# its directory and the new ctime of a file that was renamed. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/dir-times.sh
set -u
D=/dev/vda M=/mnt/test
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
state() { (cd $M && find . | sort | xargs stat -c '%n %h %Y %y %Z %z' | cut -c1-200); }

cat > /tmp/exchange.py <<'P'
import ctypes, sys
libc = ctypes.CDLL(None, use_errno=True)
sys.exit(libc.renameat2(-100, sys.argv[1].encode(), -100, sys.argv[2].encode(), 2) != 0)
P

mount -t advfs $D $M || exit 1
mkdir $M/a $M/b $M/a/sub $M/b/old
touch $M/a/f $M/a/g $M/b/h $M/a/gone $M/log
sync
while read -r cmd; do
	sleep 0.02
	(cd $M && eval "$cmd") || fail "$cmd"
	# This takes the journal to the disk, but no inode of the names
	python3 -c 'import os, sys; os.fsync(os.open(sys.argv[1], os.O_WRONLY))' $M/log
	state > /tmp/want
	/xfstests/src/godown $M
	umount $M
	mount -t advfs $D $M || { fail "mount after $cmd"; break; }
	state > /tmp/have
	diff /tmp/want /tmp/have > /tmp/diff || { fail "$cmd"; cat /tmp/diff; }
done <<'C'
touch a/new
mkdir a/newdir
mknod b/fifo p
ln a/f b/f2
ln -s target b/link
rm a/gone
rmdir b/old
mv a/f a/f3
mv a/g b/g
mv a/sub b/sub
mv b/g b/h
python3 /tmp/exchange.py a/f3 b/sub
C
umount $M
/opt/advfs/fsck_advfs -n $D > /tmp/fsck.log 2>&1 || { fail fsck; tail -n 5 /tmp/fsck.log; }
echo "$bad failures"
[ $bad = 0 ]
