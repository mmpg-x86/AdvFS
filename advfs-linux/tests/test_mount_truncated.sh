#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mount_truncated.sh — Truncate image, attempt mount, expect graceful failure
# Phase 1 Step 1.6 — truncated image robustness
# TDD: Written BEFORE kernel implementation exists.
#
# Per review M2: verify clean module state after failed mount (no leaks).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL
ORIG_SIZE=$(stat -c '%s' "$TEST_IMG")

HALF_SIZE=$((ORIG_SIZE / 2))
echo "Truncating to $HALF_SIZE bytes..."
truncate -s "$HALF_SIZE" "$TEST_IMG"

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"

echo "Attempting mount of truncated image (should fail)..."
if sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
	echo "FAIL: mount succeeded on truncated image"
	sudo umount "$MOUNT_POINT" 2>/dev/null || true
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "Mount correctly rejected"
teardown_loop "$LOOPDEV"

# No panic
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|general.protection|null.ptr"; then
	echo "FAIL: kernel panic on truncated image!"
	exit $FAIL
fi

# Per review M2: verify clean module state after failed mount
echo "Verifying clean module state..."
unload_module || { echo "FAIL: rmmod stuck after failed mount"; exit $FAIL; }
sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" \
	|| { echo "FAIL: re-insmod failed"; exit $FAIL; }
sudo rmmod "$MODULE_NAME" \
	|| { echo "FAIL: re-rmmod failed"; exit $FAIL; }

grep -q advfs /proc/slabinfo 2>/dev/null \
	&& { echo "FAIL: slab leak after failed mount"; grep advfs /proc/slabinfo; exit $FAIL; }

check_dmesg || exit $FAIL
echo "PASS: test_mount_truncated"
exit $PASS
