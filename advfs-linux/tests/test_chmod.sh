#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_chmod.sh — chmod, stat, verify mode persists after remount
# Phase 2 Step 2.4 — setattr (mode)
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

sudo touch "$MOUNT_POINT/chmod_test.txt"

for mode in 755 644 600 400 777; do
	sudo chmod "$mode" "$MOUNT_POINT/chmod_test.txt"
	ACTUAL=$(stat -c '%a' "$MOUNT_POINT/chmod_test.txt")
	[ "$ACTUAL" = "$mode" ] || { echo "FAIL: chmod $mode -> got $ACTUAL"; exit $FAIL; }
done

# Verify persists
sudo chmod 750 "$MOUNT_POINT/chmod_test.txt"
sync; sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
REMOUNT_MODE=$(stat -c '%a' "$MOUNT_POINT/chmod_test.txt")
[ "$REMOUNT_MODE" = "750" ] \
	|| { echo "FAIL: mode $REMOUNT_MODE after remount (expected 750)"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_chmod"
exit $PASS
