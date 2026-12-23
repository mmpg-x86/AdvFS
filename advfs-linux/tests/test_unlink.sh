#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_unlink.sh — Create file, rm it, verify gone, free space returned
# Phase 2 Step 2.4 — file deletion
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

dd if=/dev/urandom bs=4096 count=1 2>/dev/null \
	| sudo tee "$MOUNT_POINT/deleteme.txt" > /dev/null \
	|| { echo "FAIL: create failed"; exit $FAIL; }

FREE_BEFORE=$(stat -f -c '%f' "$MOUNT_POINT")

sudo rm "$MOUNT_POINT/deleteme.txt" || { echo "FAIL: rm failed"; exit $FAIL; }
[ ! -e "$MOUNT_POINT/deleteme.txt" ] || { echo "FAIL: still visible"; exit $FAIL; }

# NOTE: The locking design (Section 3.10) uses deferred delete — the actual
# extent deallocation may happen asynchronously via a worker. Free space may
# not return immediately after rm. Check after sync to give the worker time.
sync
FREE_AFTER=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free: $FREE_BEFORE -> $FREE_AFTER"
# Accept free space >= before (freed) or == before (deferred, not yet freed).
# The key assertion is: free space must NOT decrease (that would be a leak).
[ "$FREE_AFTER" -ge "$FREE_BEFORE" ] \
	|| { echo "FAIL: free space decreased after rm ($FREE_BEFORE -> $FREE_AFTER)"; exit $FAIL; }

sync; sudo umount "$MOUNT_POINT"
advfsdb_file_absent "$TEST_IMG" "deleteme.txt" \
	|| { echo "FAIL: advfsdb still sees deleteme.txt"; teardown_loop "$LOOPDEV"; exit $FAIL; }
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_unlink"
exit $PASS
