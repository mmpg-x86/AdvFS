#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_nlink.sh — Verify nlink from BMTR_FS_STAT (not hardcoded)
# Phase 1 — BMTR_FS_STAT pipeline: link count from on-disk record
# TDD: Written BEFORE BMTR_FS_STAT support exists in kernel.
#
# Currently FAILS: kernel hardcodes nlink=1 for files, nlink=2 for dirs.
# After BMTR_FS_STAT, nlink comes from st_nlink in the on-disk record.
#
# Per review: mkfs must write st_nlink=2 for root dir. advfsimg-populate
# must maintain the Unix convention: dir nlink = 2 + number_of_subdirs.
# Both tools must keep BMTR_FS_STAT.st_nlink consistent with actual
# directory entries. The kernel reads nlink from disk, not computed.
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

# --- Root directory: nlink should be >= 2 (. and ..) ---
# With subdirectories, nlink = 2 + number_of_subdirectories
echo "Checking root directory nlink..."
ROOT_NLINK=$(stat -c '%h' "$MOUNT_POINT")
echo "  /: nlink=$ROOT_NLINK"

if [ "$ROOT_NLINK" -lt 2 ]; then
	echo "FAIL: root nlink=$ROOT_NLINK (expected >= 2 for . and ..)"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Count subdirectories — nlink should be 2 + subdircount
SUBDIR_COUNT=$(find "$MOUNT_POINT" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | wc -l)
EXPECTED_NLINK=$((2 + SUBDIR_COUNT))
echo "  Subdirectories: $SUBDIR_COUNT, expected nlink=$EXPECTED_NLINK"

if [ "$ROOT_NLINK" -ne "$EXPECTED_NLINK" ]; then
	echo "FAIL: root nlink=$ROOT_NLINK, expected $EXPECTED_NLINK (2 + $SUBDIR_COUNT subdirs)"
	echo "  If nlink=2 regardless of subdirectories, kernel is hardcoding"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# --- Regular files: nlink should be >= 1 ---
echo "Checking file nlink values..."
while read -r f; do
	[ -f "$f" ] || continue
	FNAME=$(basename "$f")
	NLINK=$(stat -c '%h' "$f")
	echo "  $FNAME: nlink=$NLINK"

	if [ "$NLINK" -lt 1 ]; then
		echo "FAIL: $FNAME nlink=$NLINK (expected >= 1)"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
done < <(find "$MOUNT_POINT" -maxdepth 1 -type f 2>/dev/null)

# --- Subdirectories: nlink should be >= 2 ---
while read -r d; do
	[ -d "$d" ] || continue
	[ "$d" = "$MOUNT_POINT" ] && continue
	DNAME=$(basename "$d")
	NLINK=$(stat -c '%h' "$d")
	echo "  $DNAME/: nlink=$NLINK"

	if [ "$NLINK" -lt 2 ]; then
		echo "FAIL: $DNAME/ nlink=$NLINK (expected >= 2 for dirs)"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
done < <(find "$MOUNT_POINT" -mindepth 1 -maxdepth 1 -type d 2>/dev/null)

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_nlink"
exit $PASS
