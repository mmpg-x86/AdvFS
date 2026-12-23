#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_alloc_free_cycle.sh — SBM consistency after alloc + free cycles
# Create 50 files -> delete 25 -> create 25 more -> advfsdb verify
# Tests: SBM bits freed correctly, no leaked blocks, no double-free
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Phase 1: create 50 files
for i in $(seq 1 50); do
    sudo touch "$MOUNT_POINT/cycle_$i.txt" 2>/dev/null || break
    echo "data-$i" | sudo tee "$MOUNT_POINT/cycle_$i.txt" > /dev/null 2>&1
done
sync
FREE_AFTER_CREATE=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free after 50 creates: $FREE_AFTER_CREATE"

# Phase 2: delete 25 odd files
for i in $(seq 1 2 50); do
    sudo rm -f "$MOUNT_POINT/cycle_$i.txt" 2>/dev/null
done
sync
FREE_AFTER_DELETE=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free after 25 deletes: $FREE_AFTER_DELETE"

# Free space should increase (SBM bits freed)
if [ "$FREE_AFTER_DELETE" -le "$FREE_AFTER_CREATE" ]; then
    echo "FAIL: free space didn't increase after deleting 25 files"
    echo "  after create: $FREE_AFTER_CREATE"
    echo "  after delete: $FREE_AFTER_DELETE"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Phase 3: create 25 more (reuse freed blocks)
for i in $(seq 51 75); do
    sudo touch "$MOUNT_POINT/cycle_$i.txt" 2>/dev/null || break
    echo "reuse-$i" | sudo tee "$MOUNT_POINT/cycle_$i.txt" > /dev/null 2>&1
done
sync

sudo umount "$MOUNT_POINT"

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after alloc+free cycle"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount: verify 50 files survive (25 even originals + 25 new)
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount after cycle"; teardown_loop "$LOOPDEV"; exit $FAIL; }
COUNT=$(find "$MOUNT_POINT" -maxdepth 1 -name 'cycle_*.txt' 2>/dev/null | wc -l)
echo "Files after remount: $COUNT (expected 50)"
if [ "$COUNT" -ne 50 ]; then
    echo "FAIL: expected 50 files, found $COUNT"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Per review: also verify deleted files are ABSENT (catches evict_inode not
# cleaning up — rm succeeded in-memory but on-disk entry still present)
for i in $(seq 1 2 50); do
    if [ -e "$MOUNT_POINT/cycle_$i.txt" ]; then
        echo "FAIL: deleted file cycle_$i.txt still present after remount"
        sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
    fi
done
echo "Deleted files confirmed absent"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_alloc_free_cycle"
exit $PASS
