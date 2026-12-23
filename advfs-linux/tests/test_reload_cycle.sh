#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_reload_cycle.sh — 50x insmod/rmmod + mount variant, check for leaks
# Phase 1 Step 1.0 — module load/unload stability
# TDD: Written BEFORE kernel implementation exists.
#
# Per review S3: 50 cycles (10 too few). Per review m5: mount/read variant.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

BARE_CYCLES=50
MOUNT_CYCLES=10

echo "Building module..."
if [ ! -d "$MODULE_DIR" ]; then
	echo "FAIL: module source directory not found: $MODULE_DIR"
	exit $FAIL
fi
make -C "/lib/modules/$(uname -r)/build" M="$MODULE_DIR" modules 2>&1 \
	|| { echo "FAIL: module build failed"; exit $FAIL; }
[ -f "$MODULE_DIR/${MODULE_NAME}.ko" ] \
	|| { echo "FAIL: ${MODULE_NAME}.ko not produced"; exit $FAIL; }

SLAB_BEFORE=$(grep advfs /proc/slabinfo 2>/dev/null || true)

echo "Running $BARE_CYCLES bare insmod/rmmod cycles..."
for i in $(seq 1 $BARE_CYCLES); do
	sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" \
		|| { echo "FAIL: insmod on cycle $i"; exit $FAIL; }
	sudo rmmod "$MODULE_NAME" \
		|| { echo "FAIL: rmmod on cycle $i"; exit $FAIL; }
	[ $((i % 10)) -eq 0 ] && echo "  $i/$BARE_CYCLES"
done

echo "Creating test image for mount cycles..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"

echo "Running $MOUNT_CYCLES insmod/mount/read/umount/rmmod cycles..."
for i in $(seq 1 $MOUNT_CYCLES); do
	sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" \
		|| { echo "FAIL: insmod on mount cycle $i"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
		|| { echo "FAIL: mount on cycle $i"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	ls "$MOUNT_POINT" >/dev/null
	cat "$MOUNT_POINT"/* >/dev/null 2>&1 || true
	sudo umount "$MOUNT_POINT" \
		|| { echo "FAIL: umount on cycle $i"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	sudo rmmod "$MODULE_NAME" \
		|| { echo "FAIL: rmmod on mount cycle $i"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	echo "  $i/$MOUNT_CYCLES mount cycles"
done

teardown_loop "$LOOPDEV"

SLAB_AFTER=$(grep advfs /proc/slabinfo 2>/dev/null || true)
if [ -n "$SLAB_AFTER" ]; then
	echo "FAIL: advfs slab caches remain after all rmmod cycles:"
	echo "$SLAB_AFTER"
	exit $FAIL
fi

check_kmemleak || exit $FAIL
check_dmesg || exit $FAIL

echo "PASS: test_reload_cycle ($BARE_CYCLES bare + $MOUNT_CYCLES mount cycles)"
exit $PASS
