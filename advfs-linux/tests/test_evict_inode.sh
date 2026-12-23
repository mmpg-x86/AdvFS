#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_evict_inode.sh — Verify evict_inode frees all resources
# Phase 1 Step 1.6 — inode lifecycle cleanup
# TDD: Written BEFORE kernel implementation exists.
#
# Per review M1: the most important missing test. Mount, touch every inode,
# read every file, unmount, check kmemleak and slab.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

KMEMLEAK=/sys/kernel/debug/kmemleak
[ -f "$KMEMLEAK" ] && echo clear | sudo tee "$KMEMLEAK" >/dev/null

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Exercising all inodes..."
find "$MOUNT_POINT" -exec stat {} + >/dev/null 2>&1
find "$MOUNT_POINT" -type f -exec cat {} + >/dev/null 2>&1 || true

echo "Unmounting..."
sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"

echo "Forcing cache reclaim..."
sync
echo 2 | sudo tee /proc/sys/vm/drop_caches >/dev/null

# kmemleak check
if [ -f "$KMEMLEAK" ]; then
	echo scan | sudo tee "$KMEMLEAK" >/dev/null
	local_i=0
	while [ $local_i -lt 20 ]; do
		sudo grep -q "scanning" "$KMEMLEAK" 2>/dev/null || break
		sleep 0.5; local_i=$((local_i + 1))
	done
	if sudo grep -q "advfs" "$KMEMLEAK" 2>/dev/null; then
		echo "FAIL: kmemleak detected advfs leaks after umount"
		sudo cat "$KMEMLEAK"; exit $FAIL
	fi
	echo "kmemleak: clean"
fi

# slab check
SLAB=$(grep advfs /proc/slabinfo 2>/dev/null || true)
if [ -n "$SLAB" ]; then
	ACTIVE=$(echo "$SLAB" | awk '{sum += $2} END {print sum+0}')
	[ "$ACTIVE" -eq 0 ] || { echo "FAIL: $ACTIVE slab objects after umount"; echo "$SLAB"; exit $FAIL; }
fi

unload_module || { echo "FAIL: rmmod failed (resource leak?)"; exit $FAIL; }
check_dmesg || exit $FAIL
echo "PASS: test_evict_inode"
exit $PASS
