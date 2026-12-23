#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_chown.sh — chown, stat, verify uid/gid persists after remount
# Phase 2 Step 2.4 — setattr (ownership)
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

sudo touch "$MOUNT_POINT/chown_test.txt"
sudo chown 1000:1000 "$MOUNT_POINT/chown_test.txt" \
	|| { echo "FAIL: chown failed"; exit $FAIL; }

UID_A=$(stat -c '%u' "$MOUNT_POINT/chown_test.txt")
GID_A=$(stat -c '%g' "$MOUNT_POINT/chown_test.txt")
[ "$UID_A" -eq 1000 ] || { echo "FAIL: uid=$UID_A"; exit $FAIL; }
[ "$GID_A" -eq 1000 ] || { echo "FAIL: gid=$GID_A"; exit $FAIL; }

# Verify persists
sync; sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
UID_B=$(stat -c '%u' "$MOUNT_POINT/chown_test.txt")
GID_B=$(stat -c '%g' "$MOUNT_POINT/chown_test.txt")
[ "$UID_B" -eq 1000 ] || { echo "FAIL: uid=$UID_B after remount"; exit $FAIL; }
[ "$GID_B" -eq 1000 ] || { echo "FAIL: gid=$GID_B after remount"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_chown"
exit $PASS
