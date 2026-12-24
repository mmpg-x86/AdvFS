#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Usage and limits of users and groups. For scripts/qemu-xfstests.sh, which runs
# it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/quota.sh
set -u
DEV=/dev/vda M=/mnt/test
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
/opt/advfs/mkfs_advfs $FORCE -s 512m -d quota -f default $DEV >/dev/null || exit 1

# space in KiB and files that belong to a user or group: usage -u|-g <name>
usage() { quota "$1" -v -w -p "$2" 2>/dev/null | awk '$1 ~ "^/dev" { print $2 + 0, $6 + 0 }'; }
want() {	# text, -u|-g, name, expected
	local have
	have=$(usage "$2" "$3")
	[ "$have" = "$4" ] || fail "$1: usage of $3 is '$have', not '$4'"
}
# What the kernel has counted is what quotacheck counts
report() { repquota -ugn $M | awk '/^\*\*\*/ { t = $4 } /^#/ { print t, $0 }' | sort; }
recount() {
	report > /tmp/kernel
	quotaoff -ug $M
	quotacheck -ugm $M || fail "$1: quotacheck"
	report > /tmp/counted
	diff /tmp/kernel /tmp/counted || fail "$1: quotacheck counts something else"
	quotaon -ug $M || fail "$1: quotaon"
}
as() { setpriv --reuid=2000 --regid=2000 --clear-groups "$@"; }

mount -t advfs -o usrquota,grpquota $DEV $M || exit 1
grep "$M" /proc/mounts | grep -q "usrquota,grpquota" || fail "mount options"
chmod 777 $M
quotacheck -ugc $M && quotaon -ug $M || exit 1

echo "== files of all kinds"
as touch $M/file
as mkdir $M/dir
as ln -s short $M/link
as ln -s "$(printf 'x%.0s' {1..3000})" $M/longlink
as mkfifo $M/fifo
as dd if=/dev/zero of=$M/file bs=8k count=10 status=none
# 10 pages, and one each for the directory and the two links
want "after creation" -u fsgqa "104 5"
want "after creation" -g fsgqa "104 5"
as truncate -s 8192 $M/file
want "after truncate" -u fsgqa "32 5"
as ln $M/file $M/hard
as rm $M/file
want "one of two links gone" -u fsgqa "32 5"
as mv -f $M/hard $M/fifo
want "after a rename over a file" -u fsgqa "32 4"

echo "== an open file without a name"
rm -f /tmp/ready /tmp/go
as bash -c "exec 5> $M/open; rm $M/open; head -c 81920 /dev/zero >&5; > /tmp/ready
    while [ ! -e /tmp/go ]; do sleep 0.1; done" &
while [ ! -e /tmp/ready ]; do sleep 0.1; done
want "an open file" -u fsgqa "112 5"
touch /tmp/go
wait
want "after its last user" -u fsgqa "32 4"

echo "== chown"
chown fsgqa2 $M/fifo
want "old owner" -u fsgqa "24 3"
want "new owner" -u fsgqa2 "8 1"
want "same group" -g fsgqa "32 4"
recount "chown"

echo "== limits"
setquota -u fsgqa 0 100 0 6 $M
as dd if=/dev/zero of=$M/big bs=64k count=10 2>&1 | grep -q "quota exceeded" ||
	fail "no error at the limit for space"
# 100 KiB have room for 12 pages, 3 are in use
want "at the limit for space" -u fsgqa "96 4"
as mkdir $M/dir2 2>&1 | grep -q "quota exceeded" ||
	fail "a directory beyond the limit"
want "after the failed mkdir" -u fsgqa "96 4"
[ ! -e $M/dir2 ] || fail "the directory is there"
as touch $M/f1 $M/f2 || fail "two more files"
as touch $M/f3 2>&1 | grep -q "quota exceeded" || fail "a file beyond the limit"
[ ! -e $M/f3 ] || fail "the file is there"
want "at the limit for files" -u fsgqa "96 6"
setpriv --bounding-set=-sys_resource --inh-caps=-sys_resource \
    chown fsgqa $M/fifo 2>&1 | grep -q "quota exceeded" ||
	fail "chown beyond the limit"
want "after the failed chown" -u fsgqa2 "8 1"
as python3 - $M/map <<'P'
import mmap, os, sys
os.rename(os.path.dirname(sys.argv[1]) + "/f1", sys.argv[1])
fd = os.open(sys.argv[1], os.O_RDWR)
os.ftruncate(fd, 65536)
m = mmap.mmap(fd, 65536)
if os.fork() == 0:
    for i in range(0, 65536, 8192):
        m[i] = 1
    os._exit(0)
if os.wait()[1] != 7:
    print("FAIL: no SIGBUS for a mapped page beyond the limit")
P
recount "limits"

echo "== the files that are in use"
echo x 2>/dev/null >> $M/aquota.user && fail "aquota.user can be written"
chattr -i $M/aquota.user 2>/dev/null && fail "chattr on aquota.user"

echo "== remount"
mount -o remount,ro $M || fail "remount read-only"
mount -o remount,rw $M || fail "remount read-write"
as rm $M/big || fail "rm after the remount"
want "after the remount" -u fsgqa "24 5"

echo "== many users, so that the files grow, with other work going on"
setquota -u fsgqa 0 0 0 0 $M
( for i in {1..300}; do echo $i > $M/w$((i % 7)); sync -f $M; done ) &
python3 - $M <<'P'
import os, sys
for i in range(3000):
    p = "%s/u%d" % (sys.argv[1], i)
    with open(p, "wb") as f:
        f.write(b"x" * 100)
    os.chown(p, 10000 + i * 7919, 10000 + i)
P
wait
recount "many users"
( while [ ! -e /tmp/stop ]; do sync -f $M; quotasync -ug $M; done ) &
for i in {1..15}; do quotaoff -ug $M; quotaon -ug $M || fail "quotaon"; done
touch /tmp/stop; wait
rm $M/u*
recount "rm"

echo "== unmount with quota on, and a crash"
report > /tmp/before
umount $M || fail "umount"
/opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { fail "fsck"; tail /tmp/fsck.log; }
mount -t advfs -o usrquota,grpquota $DEV $M || exit 1
quotaon -ug $M || fail "quotaon after a mount"
report | diff /tmp/before - || fail "usage lost over an unmount"
as dd if=/dev/zero of=$M/new bs=8k count=5 conv=fsync status=none
/xfstests/src/godown $M
umount $M
mount -t advfs -o usrquota,grpquota $DEV $M || exit 1
quotacheck -ugm $M || fail "quotacheck after a crash"
quotaon -ug $M
want "after a crash and quotacheck" -u fsgqa "64 6"
umount $M
/opt/advfs/fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { fail "fsck"; tail /tmp/fsck.log; }
echo "$bad failures"
[ $bad = 0 ]
