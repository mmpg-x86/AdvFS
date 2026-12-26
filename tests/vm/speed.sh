#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Speed with 1, 8 and 32 processes next to ext4 and XFS, on /dev/vdb with the defaults of
# each. For scripts/qemu-xfstests.sh, on a partition and with a kernel without debug
# options:
#   QEMU_CPUS=32 QEMU_MEM=24576 ADVFS_ANY_KERNEL=1 scripts/qemu-xfstests.sh -j 1 \
#       -t 7200 -s 100G -d <partition> <bzImage> <advfs.ko> tests/vm/speed.sh
# kernel modules: xfs
#
# The result is /out/speed.txt: file system, processes, test, number, unit.
set -u
FS="v5 v4 ext4 xfs"
ROUNDS=2	# so often each is measured
DEV=/dev/vdb M=/mnt/scratch OUT=/out/speed.txt
fail() { echo "FAIL: $*"; dmesg | tail -n 5; exit 1; }
drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
result() { printf '%-5s %3s %-22s %10s %s\n' "$fs" "$p" "$1" "$2" "$3" | tee -a $OUT; }

new() {
	mountpoint -q $M && { umount $M || fail "umount"; }
	blkdiscard -f $DEV 2> /dev/null
	case $fs in
	v5) /opt/advfs/mkfs_advfs -F -x v5 $DEV ;;
	v4) /opt/advfs/mkfs_advfs -F $DEV ;;
	ext4) mkfs.ext4 -F -E lazy_itable_init=0,lazy_journal_init=0 $DEV ;;
	xfs) modprobe xfs; mkfs.xfs -f $DEV ;;
	esac > /tmp/mkfs 2>&1 || { cat /tmp/mkfs; fail "mkfs $fs"; }
	case $fs in
	v5) mount -t advfs -o experimental $DEV $M ;;
	v4) mount -t advfs $DEV $M ;;
	*) mount -t "$fs" $DEV $M ;;
	esac || fail "mount $fs"
}

files() {	# name, number of all files, command with $d and $n
	local i d n=$(($2 / p)) start pids=()
	drop
	start=$(date +%s%N)
	for ((i = 0; i < p; i++)); do d=$M/d$i; (eval "$3") & pids+=($!); done
	for i in "${pids[@]}"; do wait "$i" || fail "$fs: $1"; done
	sync -f $M
	result "$1" $((n * p * 1000000000 / ($(date +%s%N) - start))) files/s
}

disk() {	# name, field of the terse format, options of fio
	local name=$1 field=$2
	shift 2
	fio --name=x --directory=$M --minimal --terse-version=3 --group_reporting \
	    --numjobs=$p --runtime=8 "$@" > /tmp/fio 2>&1 || { cat /tmp/fio; fail "$fs: $name"; }
	case $field in
	7|48) result "$name" "$(awk -F';' -v n="$field" '{printf "%.0f", $n / 1024}' /tmp/fio)" MB/s ;;
	*) result "$name" "$(awk -F';' -v n="$field" '{print $n}' /tmp/fio)" "per s" ;;
	esac
}

rm -f $OUT
for round in $(seq $ROUNDS); do
for fs in $FS; do
	echo "== $fs, round $round"
	for p in 1 8 32; do
		new
		for ((i = 0; i < p; i++)); do mkdir $M/d$i; done
		all=$((p == 1 ? 200000 : 640000))
		files "create" $all 'seq -f $d/%.0f $n | xargs touch'
		files "stat" $all 'ls -lU $d > /dev/null'
		files "delete" $all 'seq -f $d/%.0f $n | xargs rm'
		all=$((p == 1 ? 100000 : 320000))
		files "write 4 KiB files" $all 'fio --name=w --directory=$d --rw=write --bs=4k --filesize=4k --nrfiles=$n --openfiles=1 --file_service_type=sequential --fallocate=none --output=/dev/null'
		files "read 4 KiB files" $all 'find $d -name "w.*" -print0 | xargs -0 cat > /dev/null'
		rm -rf $M/d*
		disk "append + fsync 4 KiB" 49 --rw=write --bs=4k --size=512M --fsync=1 --fallocate=none
		rm -f $M/x.*
		drop
		disk "write 1 MiB" 48 --rw=write --bs=1M --size=$((32 / p))G --end_fsync=1
		drop
		disk "read 1 MiB" 7 --rw=read --bs=1M --size=$((32 / p))G
		disk "direct read 4 KiB" 8 --rw=randread --bs=4k --size=$((32 / p))G --direct=1 --ioengine=io_uring --iodepth=16 --time_based
		disk "direct write 4 KiB" 49 --rw=randwrite --bs=4k --size=$((32 / p))G --direct=1 --ioengine=io_uring --iodepth=16 --time_based
	done
done
done
umount $M || fail "umount"
echo PASS
