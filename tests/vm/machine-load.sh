#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Work, power cuts and checks for hours, see tests/machines/load.py. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   QEMU_CPUS=8 QEMU_MEM=10000 scripts/qemu-xfstests.sh -j 1 -t <seconds> \
#       <bzImage> <advfs.ko> tests/vm/machine-load.sh
# scripts/machines/chaos.sh gives it a folder with settings and null_blk.ko. For more than an hour
# the kernel needs CONFIG_LOCKDEP_CHAINS_BITS=20.
# kernel modules: configfs
# kernel parameters: ftrace_dump_on_oops trace_buf_size=1M trace_event=block:block_rq_error,writeback:writeback_single_inode
# test images: tests/machines
set -u
umount /mnt/test 2>/dev/null
mkdir -p /mnt/test
MODE=cuts FORMAT=v4 SEED=$RANDOM WORK=0
[ ! -f /images/settings ] || . /images/settings
echo "$MODE $FORMAT, seed $SEED"
if [ "$MODE" = soak ]; then
	# The ledger of the boots before this one. The new one is written to the host at once
	mkdir -p /out/ledger
	[ ! -d /images/ledger ] || cp /images/ledger/* /out/ledger/
	python3 /images/load.py soak "$FORMAT" "$WORK" "$SEED" /dev/vdb /out/ledger 2>&1 |
		tee /out/long.txt
else
	mount | grep -q /sys/kernel/config || mount -t configfs none /sys/kernel/config || {
		modprobe configfs; mount -t configfs none /sys/kernel/config; }
	# That of the kernel writes past its cache, see tests/machines/null_blk-cache.patch
	insmod /images/null_blk.ko nr_devices=0 || exit 1
	python3 /images/load.py cuts "$FORMAT" $(($(cat /out/limit) - 600)) "$SEED" 2>&1 |
		tee /out/long.txt
fi
[ "${PIPESTATUS[0]}" = 0 ]
