#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mount_zero_image.sh — Mount a zero-filled image, verify rejection (not panic)
# Phase 1 Step 1.6 — robustness: garbage/zero image
# TDD: Written BEFORE kernel implementation exists.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating zero-filled image (8M)..."
dd if=/dev/zero of="$TEST_IMG" bs=1M count=8 2>/dev/null \
	|| { echo "FAIL: cannot create zero image"; exit $FAIL; }

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"

echo "Attempting mount of zero-filled image (should fail)..."
if sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
	echo "FAIL: mount succeeded on zero-filled image"
	sudo umount "$MOUNT_POINT" 2>/dev/null || true
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "Mount correctly rejected zero image"

teardown_loop "$LOOPDEV"

# Critical: no kernel panic or oops
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|general.protection|null.ptr|divide.error"; then
	echo "FAIL: kernel panic/oops on zero-filled image!"
	echo "$DMESG_NEW" | grep -iE "kernel.panic|Oops:|general.protection|null.ptr|divide.error"
	exit $FAIL
fi

# Verify module is still functional after rejecting garbage
unload_module || { echo "FAIL: rmmod stuck after zero-image mount attempt"; exit $FAIL; }
sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" || { echo "FAIL: re-insmod failed"; exit $FAIL; }
sudo rmmod "$MODULE_NAME" || { echo "FAIL: re-rmmod failed"; exit $FAIL; }

check_dmesg || exit $FAIL
echo "PASS: test_mount_zero_image"
exit $PASS
