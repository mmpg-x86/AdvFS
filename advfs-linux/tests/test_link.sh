#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_link.sh — Hard link: create, verify nlink=2, rm one, other still works
# Phase 2 Step 2.4 — hard link
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

CONTENT="hardlink-test-$$"
echo "$CONTENT" | sudo tee "$MOUNT_POINT/original.txt" > /dev/null
sudo ln "$MOUNT_POINT/original.txt" "$MOUNT_POINT/linked.txt" \
	|| { echo "FAIL: ln failed"; exit $FAIL; }

# Both paths should return same content and same inode
INO_ORIG=$(stat -c '%i' "$MOUNT_POINT/original.txt")
INO_LINK=$(stat -c '%i' "$MOUNT_POINT/linked.txt")
[ "$INO_ORIG" = "$INO_LINK" ] \
	|| { echo "FAIL: inodes differ ($INO_ORIG vs $INO_LINK)"; exit $FAIL; }

NLINK=$(stat -c '%h' "$MOUNT_POINT/original.txt")
[ "$NLINK" -eq 2 ] || { echo "FAIL: nlink=$NLINK, expected 2"; exit $FAIL; }

# Delete one, other should still work
sudo rm "$MOUNT_POINT/original.txt"
[ -f "$MOUNT_POINT/linked.txt" ] || { echo "FAIL: linked.txt gone after rm original"; exit $FAIL; }
ACTUAL=$(cat "$MOUNT_POINT/linked.txt")
[ "$ACTUAL" = "$CONTENT" ] || { echo "FAIL: content lost after rm original"; exit $FAIL; }

NLINK_AFTER=$(stat -c '%h' "$MOUNT_POINT/linked.txt")
[ "$NLINK_AFTER" -eq 1 ] || { echo "FAIL: nlink=$NLINK_AFTER after rm (expected 1)"; exit $FAIL; }

sync; sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_link"
exit $PASS
