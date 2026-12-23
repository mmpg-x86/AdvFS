#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ls_root.sh — Mount, ls /, cross-validate names + inode numbers against advfsdb
# Phase 1 Step 1.4 — directory listing (cross-validation)
# TDD: Written BEFORE kernel implementation exists.
#
# Per review C4: centralized advfsdb parsing. Per review S2: inode=tag check.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

echo "Getting listing from advfsdb..."
ADVFSDB_NAMES=$(advfsdb_list_names "$TEST_IMG")
[ -n "$ADVFSDB_NAMES" ] || { echo "FAIL: advfsdb returned empty listing"; exit $FAIL; }
echo "Expected: $ADVFSDB_NAMES"

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

KERNEL_NAMES=$(ls "$MOUNT_POINT" | sort)
echo "Kernel: $KERNEL_NAMES"

# Name cross-validation
DIFF_OUTPUT=$(diff <(echo "$ADVFSDB_NAMES") <(echo "$KERNEL_NAMES") 2>&1) || true
if [ -n "$DIFF_OUTPUT" ]; then
	echo "FAIL: directory listing mismatch"
	echo "$DIFF_OUTPUT"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Inode number = tag number cross-validation (per review S2)
echo "Cross-validating inode numbers..."
ADVFSDB_RAW=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
for name in $ADVFSDB_NAMES; do
	[ -e "$MOUNT_POINT/$name" ] || continue
	KERNEL_INO=$(stat -c '%i' "$MOUNT_POINT/$name" 2>/dev/null || echo "")
	EXPECTED_TAG=$(echo "$ADVFSDB_RAW" | grep -oP "tag=(\d+)\s+${name}\b" | grep -oP '\d+' | head -1)
	if [ -n "$KERNEL_INO" ] && [ -n "$EXPECTED_TAG" ] && [ "$KERNEL_INO" != "$EXPECTED_TAG" ]; then
		echo "FAIL: $name inode=$KERNEL_INO != tag=$EXPECTED_TAG"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
	echo "  $name: ino=$KERNEL_INO tag=$EXPECTED_TAG OK"
done

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ls_root"
exit $PASS
