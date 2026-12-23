#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_create_file.sh — touch new file, verify exists, advfsdb, remount
# Phase 2 Step 2.4 — file creation
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

NEWFILE="created-$$.txt"
sudo touch "$MOUNT_POINT/$NEWFILE" || { echo "FAIL: touch failed"; exit $FAIL; }
[ -f "$MOUNT_POINT/$NEWFILE" ] || { echo "FAIL: file not visible"; exit $FAIL; }

INO=$(stat -c '%i' "$MOUNT_POINT/$NEWFILE")
[ "$INO" -gt 0 ] || { echo "FAIL: inode 0"; exit $FAIL; }
echo "  $NEWFILE: ino=$INO"

# Verify persists after remount
sync; sudo umount "$MOUNT_POINT"
advfsdb_file_exists "$TEST_IMG" "$NEWFILE" \
	|| { echo "FAIL: advfsdb doesn't see $NEWFILE"; teardown_loop "$LOOPDEV"; exit $FAIL; }

sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
[ -f "$MOUNT_POINT/$NEWFILE" ] \
	|| { echo "FAIL: file gone after remount"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_create_file"
exit $PASS
