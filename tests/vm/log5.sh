#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The log of version 5 with several threads, on a disk in memory with a write
# cache, see advfs-linux/module/advfs_log5_kunit.c. For a kernel with
# CONFIG_KUNIT and a module built with CONFIG_ADVFS_KUNIT_TEST=y. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/log5.sh
# kernel modules: null_blk
set -u
if ! modinfo -p /opt/advfs.ko | grep -q ^log5_test:; then
	echo "Not run: the module has no KUnit tests"
	exit 0
fi
modprobe null_blk nr_devices=1 gb=1 bs=4096 memory_backed=1 cache_size=64 \
    submit_queues=2 irqmode=2 completion_nsec=20000 || exit 1
rmmod advfs || exit 1

# Somebody else reads the device meanwhile, through its cache. Not with KCSAN,
# which reports each read of a page that changes.
if [ ! -e /sys/kernel/debug/kcsan ]; then
	while :; do
		dd if=/dev/nullb0 of=/dev/null bs=1M skip=16 count=48
	done > /dev/null 2>&1 &
	reader=$!
fi
# insmod waits for the tests, which take longer than the limit of the VM
echo 400 > /proc/sys/kernel/hung_task_timeout_secs
dmesg -c > /dev/null
insmod /opt/advfs.ko log5_test=/dev/nullb0 || exit 1
[ -z "${reader:-}" ] || kill "$reader"

dmesg | sed 's/^\[[ 0-9.]*\] //' > /tmp/dmesg
sed -n '/# Subtest: advfs_log5$/,/^\(not \)\?ok [0-9]* advfs_log5$/p' /tmp/dmesg
grep -q "ok 1 advfs_test_log5_4k$" /tmp/dmesg &&
    grep -q "^ok [0-9]* advfs_log5$" /tmp/dmesg
