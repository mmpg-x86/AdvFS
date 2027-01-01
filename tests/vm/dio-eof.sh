#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A direct write to the block with the end of the file in it, which is still on
# its way to a slow disk when the file grows, or when the page cache reads the
# block. Also two of them, of which the second one begins at the end of the file.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/dio-eof.sh
# kernel modules: dm-delay
DEV=/dev/vdb M=/mnt/scratch
fail() { echo "FAIL: $*"; exit 1; }
size=$(blockdev --getsz $DEV)
table() { echo "0 $size delay $DEV 0 0 $DEV 0 $1"; }

mkfs.advfs $DEV > /dev/null 2>&1 || fail mkfs
modprobe dm-delay
dmsetup create slow --table "$(table 0)" || fail "no dm-delay"
mount -t advfs /dev/mapper/slow $M || fail mount
for how in "pwrite -q -S 1 4700 10" "pwrite -q 100k 4k" "falloc 0 100k" "truncate 100k"; do
	rm -f $M/f
	xfs_io -f -c "pwrite -q -S 1 0 5000" -c fsync $M/f; sync
	echo 3 > /proc/sys/vm/drop_caches
	# The first one after the inode is read looks for a capability to remove
	xfs_io -d -c "pwrite -q -S 1 0 512" $M/f
	dmsetup suspend slow && dmsetup reload slow --table "$(table 1000)" &&
		dmsetup resume slow || fail "slow down"
	# A synchronous write would keep the lock until it is done
	fio --name=x --filename=$M/f --rw=write --bs=512 --offset=4096 --size=512 \
	    --direct=1 --ioengine=libaio --allow_file_create=0 --buffer_pattern=0x02 \
	    --overwrite=1 --output=/tmp/fio.txt &
	for ((i = 0; i < 100; i++)); do
		sleep 0.05
		# Writes that wait
		[ "$(dmsetup status slow | awk '{ print $5 }')" = 0 ] || break
	done
	[ $i -lt 100 ] || fail "the write did not start"
	xfs_io -c "$how" $M/f || fail "$how"
	wait $! || { cat /tmp/fio.txt; fail fio; }
	sync
	dmsetup suspend slow && dmsetup reload slow --table "$(table 0)" &&
		dmsetup resume slow || fail "speed up"
	echo 3 > /proc/sys/vm/drop_caches
	[ "$(od -An -v -tx1 -j4096 -N512 $M/f | tr -d ' \n' | sed 's/02//g')" = "" ] ||
		fail "$how: the direct write is lost"
	[ "$(od -An -v -tx1 -j5000 -N3000 $M/f | tr -d ' \n' | sed 's/00//g')" = "" ] ||
		fail "$how: no zeros behind the old end"
done

# The first write ends at the end of the file, in the middle of a block, and the
# kernel writes zeros up to the end of that block. A second one behind it must not
# overtake these zeros. It has to wait for the first one, so both take 8 seconds.
delay() {
	dmsetup suspend slow && dmsetup reload slow --table "$(table $1)" &&
		dmsetup resume slow || fail "delay of $1 ms"
}
rm -f $M/f
xfs_io -f -c "pwrite -q -S 1 0 4608" -c fsync $M/f; sync
xfs_io -d -c "pwrite -q -S 1 0 512" $M/f
delay 4000
start=$(date +%s%N)
fio --name=x --filename=$M/f --rw=write --bs=512 --offset=4096 --size=512 \
    --direct=1 --ioengine=libaio --allow_file_create=0 --buffer_pattern=0x02 \
    --overwrite=1 --output=/tmp/fio.txt &
for ((i = 0; i < 100; i++)); do
	sleep 0.05
	[ "$(dmsetup status slow | awk '{ print $5 }')" = 0 ] || break
done
[ $i -lt 100 ] || fail "the write did not start"
xfs_io -d -c "pwrite -q -S 3 4608 512" $M/f || fail "write at the end"
ms=$((($(date +%s%N) - start) / 1000000))
wait $! || { cat /tmp/fio.txt; fail fio; }
echo "two direct writes at the end: $ms ms"
[ $ms -ge 7900 ] || fail "the write at the end did not wait for the one before"
delay 0
echo 3 > /proc/sys/vm/drop_caches
[ "$(od -An -v -tx1 -j4096 -N1024 $M/f | tr -d ' \n')" = \
    "$(printf '02%.0s' {1..512})$(printf '03%.0s' {1..512})" ] ||
	fail "one of the two direct writes is lost"
umount $M; dmsetup remove slow
fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail fsck; }
echo PASS
