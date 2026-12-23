#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_real_timestamps.sh — Verify real timestamps from BMTR_FS_STAT (not synthetic)
# Phase 1 — BMTR_FS_STAT pipeline: timestamps from on-disk record
# TDD: Written BEFORE BMTR_FS_STAT support exists in kernel.
#
# Currently FAILS: kernel synthesizes mtime = mount_time - tag.num.
# After BMTR_FS_STAT, timestamps should be within ~1 hour of image creation.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Record the time BEFORE creating the image
BEFORE_CREATE=$(date +%s)

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL

AFTER_CREATE=$(date +%s)
echo "Image created between $BEFORE_CREATE and $AFTER_CREATE"

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# --- Root dir timestamps should be near image creation time ---
echo "Checking root directory timestamps..."
ROOT_MTIME=$(stat -c '%Y' "$MOUNT_POINT")
ROOT_ATIME=$(stat -c '%X' "$MOUNT_POINT")
ROOT_CTIME=$(stat -c '%Z' "$MOUNT_POINT")
echo "  mtime=$ROOT_MTIME atime=$ROOT_ATIME ctime=$ROOT_CTIME"

# mtime should be within 1 hour of image creation
# (mkfs sets the timestamp when writing BMTR_FS_STAT)
WINDOW=3600  # 1 hour slack
LOW=$((BEFORE_CREATE - WINDOW))
HIGH=$((AFTER_CREATE + WINDOW))

if [ "$ROOT_MTIME" -lt "$LOW" ] || [ "$ROOT_MTIME" -gt "$HIGH" ]; then
	echo "FAIL: root mtime=$ROOT_MTIME not within 1hr of creation ($BEFORE_CREATE-$AFTER_CREATE)"
	echo "  If mtime looks like mount_time - tag_number, kernel is synthesizing"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# atime and ctime should also be reasonable (after 2020, before 2030)
MIN_REASONABLE=1577836800  # 2020-01-01
MAX_REASONABLE=1893456000  # 2030-01-01

for ts_name in atime ctime; do
	ts_val=$(stat -c "%$(echo "$ts_name" | head -c1 | tr 'a' 'X' | tr 'c' 'Z')" "$MOUNT_POINT")
	# stat -c '%X' for atime, '%Z' for ctime
	case "$ts_name" in
		atime) ts_val=$ROOT_ATIME ;;
		ctime) ts_val=$ROOT_CTIME ;;
	esac

	if [ "$ts_val" -lt "$MIN_REASONABLE" ]; then
		echo "FAIL: root $ts_name=$ts_val (before 2020, likely not from disk)"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
	if [ "$ts_val" -gt "$MAX_REASONABLE" ]; then
		echo "FAIL: root $ts_name=$ts_val (after 2030, likely corrupt)"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
done
echo "All root timestamps within expected range"

# --- Detect synthetic timestamps via remount stability (per review) ---
# Gold standard: real on-disk timestamps don't change across remount.
# Synthetic timestamps (mount_time - tag.num) change every mount because
# mount_time changes. Mount twice with a gap and compare.
echo "Testing timestamp stability across remount..."
ROOT_MTIME_1=$ROOT_MTIME
sudo umount "$MOUNT_POINT"
sleep 2
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
ROOT_MTIME_2=$(stat -c '%Y' "$MOUNT_POINT")
echo "  mtime mount 1: $ROOT_MTIME_1"
echo "  mtime mount 2: $ROOT_MTIME_2"

if [ "$ROOT_MTIME_1" != "$ROOT_MTIME_2" ]; then
	echo "FAIL: mtime changed across remount ($ROOT_MTIME_1 -> $ROOT_MTIME_2)"
	echo "  This proves timestamps are synthetic (depend on mount time)"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "Timestamps stable across remount (real, not synthetic)"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_real_timestamps"
exit $PASS
