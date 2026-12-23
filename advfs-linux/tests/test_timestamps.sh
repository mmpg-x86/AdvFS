#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_timestamps.sh — Create file, sleep, modify, verify mtime changed
# Phase 2 Step 2.4 — setattr (timestamps)
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

sudo touch "$MOUNT_POINT/ts_test.txt"
MTIME_1=$(stat -c '%Y' "$MOUNT_POINT/ts_test.txt")
echo "mtime after create: $MTIME_1"

sleep 2

echo "update" | sudo tee "$MOUNT_POINT/ts_test.txt" > /dev/null
MTIME_2=$(stat -c '%Y' "$MOUNT_POINT/ts_test.txt")
echo "mtime after write: $MTIME_2"

[ "$MTIME_2" -gt "$MTIME_1" ] \
	|| { echo "FAIL: mtime not updated by write ($MTIME_1 -> $MTIME_2)"; exit $FAIL; }

# Explicit touch -m (per review: use TZ=UTC to avoid timezone-dependent epoch)
sudo env TZ=UTC touch -m -d "2025-06-15 12:30:00" "$MOUNT_POINT/ts_test.txt"
MTIME_3=$(stat -c '%Y' "$MOUNT_POINT/ts_test.txt")
echo "mtime after touch -m: $MTIME_3"
[ "$MTIME_3" -eq 1750001400 ] \
	|| { echo "FAIL: touch -m didn't set mtime (got $MTIME_3, expected 1750001400 = 2025-06-15T12:30Z)"; exit $FAIL; }

# Persists
sync; sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
MTIME_R=$(stat -c '%Y' "$MOUNT_POINT/ts_test.txt")
[ "$MTIME_R" -eq 1750001400 ] \
	|| { echo "FAIL: mtime=$MTIME_R after remount (expected 1750001400 = 2025-06-15T12:30Z)"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_timestamps"
exit $PASS
