#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_no_data_probe.sh — Verify the content-probe code path is removed
# Phase 1 — BMTR_FS_STAT pipeline: type from attrs, not from data probing
# TDD: Written BEFORE BMTR_FS_STAT support exists in kernel.
#
# Currently FAILS: kernel probes data content to infer file type.
# After BMTR_FS_STAT, file type comes from st_mode, no probing needed.
# dmesg should contain NO "probing" or "data_probe" messages.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Exercise all inodes to trigger any probing that might happen
echo "Exercising all inodes (stat + readdir + cat)..."
find "$MOUNT_POINT" -exec stat {} + >/dev/null 2>&1
find "$MOUNT_POINT" -type f -exec cat {} + >/dev/null 2>&1 || true

echo "Checking dmesg for data probe messages..."
DMESG_NEW=$(get_new_dmesg)

# Check for any probing-related messages from the advfs module
PROBE_PATTERNS="advfs.*prob|advfs.*data.probe|advfs.*content.detect|advfs.*guessing.type|advfs.*infer.*type"
if echo "$DMESG_NEW" | grep -qiE "$PROBE_PATTERNS"; then
	echo "FAIL: data probe messages found in dmesg:"
	echo "$DMESG_NEW" | grep -iE "$PROBE_PATTERNS"
	echo ""
	echo "The kernel should determine file type from BMTR_FS_STAT.advfs_st_mode,"
	echo "not by probing data content."
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "No data probe messages in dmesg (good)"

# Verify no extra I/O for type detection — reading a file's inode should
# Per review: stronger signal than dmesg — count kern_reads via debugfs.
# With BMTR_FS_STAT: stat requires 1-2 reads (tagdir + BMT mcell).
# With data probe: stat requires 3+ reads (tagdir + BMT + data page).
DEBUGFS="/sys/kernel/debug/advfs"
if [ -d "$DEBUGFS" ]; then
	echo "Checking debugfs stats..."
	for stat_file in "$DEBUGFS"/*; do
		[ -f "$stat_file" ] || continue
		SNAME=$(basename "$stat_file")
		SVAL=$(cat "$stat_file" 2>/dev/null || echo "?")
		echo "  $SNAME=$SVAL"
	done

	# Read-count test: stat a single file should not need >3 reads
	if [ -f "$DEBUGFS/kern_reads" ] || [ -f "$DEBUGFS/bmt_reads" ]; then
		READS_FILE="$DEBUGFS/kern_reads"
		[ -f "$READS_FILE" ] || READS_FILE="$DEBUGFS/bmt_reads"

		FIRST_FILE=$(find "$MOUNT_POINT" -maxdepth 1 -type f | head -1)
		if [ -n "$FIRST_FILE" ]; then
			READS_BEFORE=$(cat "$READS_FILE")
			stat "$FIRST_FILE" > /dev/null 2>&1
			READS_AFTER=$(cat "$READS_FILE")
			EXTRA_READS=$((READS_AFTER - READS_BEFORE))
			echo "  Reads for stat: $EXTRA_READS (expected <= 3 without data probe)"
			if [ "$EXTRA_READS" -gt 3 ]; then
				echo "FAIL: $EXTRA_READS reads for stat (>3 suggests data probe still active)"
				sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
			fi
		fi
	fi
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_no_data_probe"
exit $PASS
