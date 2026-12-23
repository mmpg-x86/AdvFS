#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mount_ro.sh — mkfs, mount -t advfs -o ro, verify mount/dmesg/RO enforcement
# Phase 1 Step 1.2 — basic read-only mount
# TDD: Written BEFORE kernel implementation exists.
#
# Per review M4: use /proc/mounts. Per review: add show_options check.
# Per review M5: test write rejection for multiple VFS entry points.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL

echo "Mounting advfs read-only..."
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount -t advfs -o ro failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Verify in /proc/mounts (stable format, per review M4)
echo "Checking /proc/mounts..."
if ! awk -v mp="$MOUNT_POINT" '$2 == mp && $3 == "advfs"' /proc/mounts | grep -q "ro"; then
	echo "FAIL: advfs not in /proc/mounts with ro at $MOUNT_POINT"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Check show_options (per review, review M4)
PROC_OPTS=$(awk -v mp="$MOUNT_POINT" '$2 == mp && $3 == "advfs" {print $4}' /proc/mounts)
echo "Mount options: $PROC_OPTS"
echo "$PROC_OPTS" | grep -q "ro" \
	|| { echo "FAIL: show_options doesn't include 'ro'"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Check dmesg for advfs mount message
DMESG_NEW=$(get_new_dmesg)
echo "$DMESG_NEW" | grep -qi "advfs" \
	|| { echo "FAIL: no advfs message in dmesg"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Verify read-only: multiple VFS entry points (per review M5)
echo "Verifying RO mount rejects writes..."
sudo touch "$MOUNT_POINT/testfile" 2>/dev/null && { echo "FAIL: touch succeeded on RO"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
sudo sh -c "echo test > $MOUNT_POINT/hello.txt" 2>/dev/null && { echo "FAIL: write succeeded on RO"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
sudo rm "$MOUNT_POINT/hello.txt" 2>/dev/null && { echo "FAIL: rm succeeded on RO"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
sudo mkdir "$MOUNT_POINT/newdir" 2>/dev/null && { echo "FAIL: mkdir succeeded on RO"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
sudo chmod 777 "$MOUNT_POINT/hello.txt" 2>/dev/null && { echo "FAIL: chmod succeeded on RO"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "All write operations correctly rejected"

echo "Unmounting..."
sudo umount "$MOUNT_POINT" \
	|| { echo "FAIL: umount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
teardown_loop "$LOOPDEV"

awk -v mp="$MOUNT_POINT" '$2 == mp' /proc/mounts | grep -q "advfs" \
	&& { echo "FAIL: still in /proc/mounts after umount"; exit $FAIL; }

check_dmesg || exit $FAIL
echo "PASS: test_mount_ro"
exit $PASS
