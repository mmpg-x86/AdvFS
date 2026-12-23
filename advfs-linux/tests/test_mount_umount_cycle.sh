#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mount_umount_cycle.sh — 100x mount/ls/read/umount with drop_caches
# Phase 1 Step 1.6 — mount stress test
# TDD: Written BEFORE kernel implementation exists.
#
# Per review C2: added file reads + drop_caches (test actual lifecycle).
# Per review M4: read files not just ls.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

CYCLES=100

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"

MEMINFO_BEFORE=$(grep -E "^Slab:" /proc/meminfo | awk '{print $2}')

echo "Running $CYCLES mount/ls/read/umount cycles..."
for i in $(seq 1 $CYCLES); do
	sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
		|| { echo "FAIL: mount on cycle $i"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	ls "$MOUNT_POINT" >/dev/null
	cat "$MOUNT_POINT"/* >/dev/null 2>&1 || true
	sudo umount "$MOUNT_POINT" \
		|| { echo "FAIL: umount on cycle $i"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	# Drop caches to test actual allocation/free lifecycle (per review C2)
	sync
	echo 3 | sudo tee /proc/sys/vm/drop_caches > /dev/null
	[ $((i % 10)) -eq 0 ] && echo "  $i/$CYCLES"
done

# Check slab leaks
SLAB_ADVFS=$(grep advfs /proc/slabinfo 2>/dev/null || true)
if [ -n "$SLAB_ADVFS" ]; then
	ACTIVE=$(echo "$SLAB_ADVFS" | awk '{sum += $2} END {print sum+0}')
	if [ "$ACTIVE" -gt 0 ]; then
		echo "FAIL: $ACTIVE advfs slab objects after all umounts"
		echo "$SLAB_ADVFS"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
fi

MEMINFO_AFTER=$(grep -E "^Slab:" /proc/meminfo | awk '{print $2}')
SLAB_GROWTH=$(( ${MEMINFO_AFTER:-0} - ${MEMINFO_BEFORE:-0} ))
echo "Slab growth: ${SLAB_GROWTH} kB"
[ "$SLAB_GROWTH" -le 2048 ] \
	|| { echo "FAIL: slab grew ${SLAB_GROWTH}kB (>2MB, likely leak)"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_kmemleak || exit $FAIL
check_dmesg || exit $FAIL
echo "PASS: test_mount_umount_cycle ($CYCLES cycles)"
exit $PASS
