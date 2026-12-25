#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Speed next to ext4, XFS and btrfs, on /dev/vdb with the defaults of each. For
# scripts/qemu-xfstests.sh, on a partition and with a kernel without debug
# options:
#   QEMU_CPUS=8 QEMU_MEM=8192 ADVFS_ANY_KERNEL=1 scripts/qemu-xfstests.sh -j 1 \
#       -t 3600 -s 40G -d <partition> <bzImage> <advfs.ko> tests/vm/bench.sh
# kernel modules: xfs btrfs
#
# The result is /out/bench.txt: test, file system, number, unit.
DEV=/dev/vdb M=/mnt/scratch
OUT=/out/bench.txt
fail() { echo "FAIL: $*"; exit 1; }
cpus=$(nproc)

drop() { sync; echo 3 > /proc/sys/vm/drop_caches; }
result() { printf '%-22s %-6s %12s %s\n' "$1" "$fs" "$2" "$3" | tee -a $OUT; }
# job <name> <read|write> <bw|iops> <fio options>
job() {
	local name=$1 dir=$2 what=$3 n; shift 3
	fio --name=x --directory=$M --minimal --terse-version=3 --group_reporting "$@" > /tmp/fio.txt 2>&1 ||
		{ cat /tmp/fio.txt; fail "$fs: $name"; }
	# Fields of the terse format: 7 and 8 for reads, 48 and 49 for writes
	n=7; [ "$dir" = read ] || n=48
	if [ "$what" = bw ]; then
		result "$name" "$(awk -F';' -v n=$n '{ printf "%.0f", $n / 1024 }' /tmp/fio.txt)" MB/s
	else
		result "$name" "$(awk -F';' -v n=$((n + 1)) '{ print $n }' /tmp/fio.txt)" IOPS
	fi
}
# Run something in parallel on a directory of its own for each CPU
timed() { # name, count, command with $d
	local name=$1 count=$2 start end p pids=() d
	drop; start=$(date +%s%N)
	for ((p = 0; p < cpus; p++)); do d=$M/m$p; (eval "$3") & pids+=($!); done
	wait "${pids[@]}" || fail "$fs: $name"
	[ "$4" = nosync ] || sync -f $M
	end=$(date +%s%N)
	result "$name" $((count * 1000000000 / (end - start))) files/s
}

# BENCH_FS and BENCH_PERF=1 can come from /out/bench.conf
[ ! -f /out/bench.conf ] || . /out/bench.conf
rm -f $OUT
for fs in ${BENCH_FS:-advfs ext4 xfs btrfs}; do
	case $fs in
	xfs|btrfs) modprobe $fs || fail "no $fs"; force=-f ;;
	ext4) force=-F ;;
	*) force= ;;
	esac
	blkdiscard -f $DEV
	mkfs.$fs $force $DEV > /tmp/mkfs.log 2>&1 || { cat /tmp/mkfs.log; fail "mkfs.$fs"; }
	mount -t $fs $DEV $M || fail "mount $fs"

	job "write 1M" write bw --rw=write --bs=1M --size=8G --end_fsync=1 --filename=big
	drop
	job "read 1M" read bw --rw=read --bs=1M --size=8G --filename=big
	drop
	job "direct write 1M" write bw --rw=write --bs=1M --size=8G --direct=1 --ioengine=io_uring --iodepth=8 --filename=big
	job "direct read 1M" read bw --rw=read --bs=1M --size=8G --direct=1 --ioengine=io_uring --iodepth=8 --filename=big
	job "direct randread 4k" read iops --rw=randread --bs=4k --size=8G --direct=1 --ioengine=io_uring --iodepth=16 --numjobs=$cpus --runtime=10 --time_based --filename=big
	job "direct randwrite 4k" write iops --rw=randwrite --bs=4k --size=8G --direct=1 --ioengine=io_uring --iodepth=16 --numjobs=$cpus --runtime=10 --time_based --filename=big
	job "randwrite 4k" write iops --rw=randwrite --bs=4k --size=1G --numjobs=$cpus --end_fsync=1 --io_size=256M
	rm -f $M/x.*
	job "sparse randwrite 4k" write iops --rw=randwrite --bs=4k --size=4G --numjobs=1 --end_fsync=1 --io_size=512M --filename=sparse --fallocate=none
	job "append+fsync 4k" write iops --rw=write --bs=4k --size=64M --numjobs=$cpus --fsync=1 --runtime=10 --fallocate=none
	rm -f $M/x.* $M/sparse $M/big

	for ((p = 0; p < cpus; p++)); do mkdir -p $M/m$p; done
	n=20000
	timed "create" $((n * cpus)) "seq -f \$d/%.0f $n | xargs touch"
	timed "stat" $((n * cpus)) "ls -lU \$d > /dev/null" nosync
	timed "write 4k files" $((n * cpus)) "fio --name=w --directory=\$d --rw=write --bs=4k --filesize=4k --nrfiles=$n --openfiles=1 --file_service_type=sequential --fallocate=none --output=/dev/null"
	timed "read 4k files" $((n * cpus)) "find \$d -name 'w.*' -print0 | xargs -0 cat > /dev/null" nosync
	timed "delete" $((2 * n * cpus)) "rm -rf \$d"
	dbench -D $M -t 20 -c /usr/share/dbench/client.txt $cpus > /tmp/dbench.txt 2>&1 || { tail /tmp/dbench.txt; fail dbench; }
	result dbench "$(awk '/^Throughput/ { printf "%.0f", $2 }' /tmp/dbench.txt)" MB/s
	umount $M || fail "umount $fs"
done
echo PASS
