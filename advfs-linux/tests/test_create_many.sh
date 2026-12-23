#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_create_many.sh — Create 500 files, verify count, rm all, verify empty
# Phase 2 Step 2.4 — bulk directory operations
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

FILE_COUNT=500

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

echo "Creating $FILE_COUNT files..."
for i in $(seq 1 $FILE_COUNT); do
	sudo touch "$MOUNT_POINT/file_$(printf '%04d' $i).txt" \
		|| { echo "FAIL: touch failed at $i"; exit $FAIL; }
	[ $((i % 100)) -eq 0 ] && echo "  $i/$FILE_COUNT"
done

KERNEL_COUNT=$(ls -1 "$MOUNT_POINT" | wc -l)
[ "$KERNEL_COUNT" -eq "$FILE_COUNT" ] \
	|| { echo "FAIL: expected $FILE_COUNT, found $KERNEL_COUNT"; exit $FAIL; }

# Verify on disk
sync; sudo umount "$MOUNT_POINT"
ADVFS_COUNT=$(advfsdb_count_entries "$TEST_IMG")
[ "$ADVFS_COUNT" -eq "$FILE_COUNT" ] \
	|| { echo "FAIL: advfsdb count $ADVFS_COUNT != $FILE_COUNT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount RW and delete all
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount RW failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
# Per review: use find -delete to avoid ARG_MAX with 500 files
sudo find "$MOUNT_POINT" -name 'file_*.txt' -delete \
	|| { echo "FAIL: bulk delete failed"; exit $FAIL; }

REMAINING=$(ls -1 "$MOUNT_POINT" 2>/dev/null | wc -l)
[ "$REMAINING" -eq 0 ] || { echo "FAIL: $REMAINING files remain"; exit $FAIL; }

sync; sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify after bulk delete"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_create_many ($FILE_COUNT created+deleted)"
exit $PASS
