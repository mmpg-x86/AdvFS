#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_rename.sh — Create file, mv, verify old gone + new has content + inode preserved
# Phase 2 Step 2.4 — rename
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

CONTENT="rename-content-$$"
echo "$CONTENT" | sudo tee "$MOUNT_POINT/oldname.txt" > /dev/null
OLD_INO=$(stat -c '%i' "$MOUNT_POINT/oldname.txt")

sudo mv "$MOUNT_POINT/oldname.txt" "$MOUNT_POINT/newname.txt" \
	|| { echo "FAIL: mv failed"; exit $FAIL; }

[ ! -e "$MOUNT_POINT/oldname.txt" ] || { echo "FAIL: old path exists"; exit $FAIL; }
[ -f "$MOUNT_POINT/newname.txt" ] || { echo "FAIL: new path missing"; exit $FAIL; }

ACTUAL=$(cat "$MOUNT_POINT/newname.txt")
[ "$ACTUAL" = "$CONTENT" ] || { echo "FAIL: content changed"; exit $FAIL; }

NEW_INO=$(stat -c '%i' "$MOUNT_POINT/newname.txt")
[ "$NEW_INO" = "$OLD_INO" ] || { echo "FAIL: inode changed ($OLD_INO -> $NEW_INO)"; exit $FAIL; }

# Cross-dir rename
sudo mkdir "$MOUNT_POINT/subdir"
echo "xdir" | sudo tee "$MOUNT_POINT/subdir/xfile.txt" > /dev/null
sudo mv "$MOUNT_POINT/subdir/xfile.txt" "$MOUNT_POINT/moved.txt" \
	|| { echo "FAIL: cross-dir rename failed"; exit $FAIL; }
[ -f "$MOUNT_POINT/moved.txt" ] || { echo "FAIL: moved file missing"; exit $FAIL; }
[ ! -e "$MOUNT_POINT/subdir/xfile.txt" ] || { echo "FAIL: old still exists"; exit $FAIL; }

sync; sudo umount "$MOUNT_POINT"
advfsdb_file_absent "$TEST_IMG" "oldname.txt" \
	|| { echo "FAIL: advfsdb sees old name"; teardown_loop "$LOOPDEV"; exit $FAIL; }
advfsdb_file_exists "$TEST_IMG" "newname.txt" \
	|| { echo "FAIL: advfsdb doesn't see new name"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_rename"
exit $PASS
