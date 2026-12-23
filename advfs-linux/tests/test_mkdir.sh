#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mkdir.sh — mkdir, verify . and .., nlink, advfsdb, remount
# Phase 2 Step 2.4 — directory creation
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

NEWDIR="testdir-$$"
sudo mkdir "$MOUNT_POINT/$NEWDIR" || { echo "FAIL: mkdir failed"; exit $FAIL; }
[ -d "$MOUNT_POINT/$NEWDIR" ] || { echo "FAIL: not a directory"; exit $FAIL; }

NLINK=$(stat -c '%h' "$MOUNT_POINT/$NEWDIR")
[ "$NLINK" -ge 2 ] || { echo "FAIL: nlink=$NLINK (expected >= 2)"; exit $FAIL; }

ls -a "$MOUNT_POINT/$NEWDIR" | grep -q '^\.$' || { echo "FAIL: no ."; exit $FAIL; }
ls -a "$MOUNT_POINT/$NEWDIR" | grep -q '^\.\.$' || { echo "FAIL: no .."; exit $FAIL; }

sync; sudo umount "$MOUNT_POINT"
advfsdb_file_exists "$TEST_IMG" "$NEWDIR" \
	|| { echo "FAIL: advfsdb doesn't see $NEWDIR"; teardown_loop "$LOOPDEV"; exit $FAIL; }

sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
[ -d "$MOUNT_POINT/$NEWDIR" ] || { echo "FAIL: dir gone after remount"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_mkdir"
exit $PASS
