#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_rmdir.sh — mkdir then rmdir, verify gone
# Phase 2 Step 2.4 — directory removal
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

sudo mkdir "$MOUNT_POINT/rmtest" || { echo "FAIL: mkdir failed"; exit $FAIL; }
sudo rmdir "$MOUNT_POINT/rmtest" || { echo "FAIL: rmdir failed"; exit $FAIL; }
[ ! -e "$MOUNT_POINT/rmtest" ] || { echo "FAIL: still visible"; exit $FAIL; }

# Non-empty dir rmdir should fail
sudo mkdir "$MOUNT_POINT/notempty"
sudo touch "$MOUNT_POINT/notempty/file.txt"
sudo rmdir "$MOUNT_POINT/notempty" 2>/dev/null \
	&& { echo "FAIL: rmdir succeeded on non-empty"; exit $FAIL; }
sudo rm "$MOUNT_POINT/notempty/file.txt"
sudo rmdir "$MOUNT_POINT/notempty"

sync; sudo umount "$MOUNT_POINT"
advfsdb_file_absent "$TEST_IMG" "rmtest" \
	|| { echo "FAIL: advfsdb still sees rmtest"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_rmdir"
exit $PASS
