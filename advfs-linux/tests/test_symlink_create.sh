#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_symlink_create.sh — ln -s, readlink verify, persists after remount
# Phase 2 Step 2.4 — symlink creation
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

echo "target-content" | sudo tee "$MOUNT_POINT/target.txt" > /dev/null
sudo ln -s "target.txt" "$MOUNT_POINT/symlink.txt" \
	|| { echo "FAIL: ln -s failed"; exit $FAIL; }

TARGET=$(readlink "$MOUNT_POINT/symlink.txt")
[ "$TARGET" = "target.txt" ] || { echo "FAIL: readlink='$TARGET' (expected target.txt)"; exit $FAIL; }

# Reading through symlink should work
CONTENT=$(cat "$MOUNT_POINT/symlink.txt")
[ "$CONTENT" = "target-content" ] || { echo "FAIL: content via symlink wrong"; exit $FAIL; }

# Verify symlink type
FTYPE=$(stat -c '%F' "$MOUNT_POINT/symlink.txt")
[ "$FTYPE" = "symbolic link" ] || { echo "FAIL: type='$FTYPE' (expected symbolic link)"; exit $FAIL; }

# Persists after remount
sync; sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
TARGET_AFTER=$(readlink "$MOUNT_POINT/symlink.txt")
[ "$TARGET_AFTER" = "target.txt" ] || { echo "FAIL: symlink target changed after remount"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_symlink_create"
exit $PASS
