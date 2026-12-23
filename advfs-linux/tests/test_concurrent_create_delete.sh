#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_concurrent_create_delete.sh — Parallel create+delete under FTX
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# Stream A: create files
(
    for i in $(seq 1 100); do
        sudo touch "$MOUNT_POINT/conc_$i.txt" 2>/dev/null
        echo "data-$i" | sudo tee "$MOUNT_POINT/conc_$i.txt" > /dev/null 2>&1
    done
) &
PID_CREATE=$!

# Stream B: delete files (with delay to let creates get ahead)
(
    sleep 1
    for i in $(seq 1 50); do
        sudo rm -f "$MOUNT_POINT/conc_$i.txt" 2>/dev/null
        sleep 0.05
    done
) &
PID_DELETE=$!

wait $PID_CREATE $PID_DELETE
sync

# Count surviving files
REMAINING=$(ls "$MOUNT_POINT"/conc_*.txt 2>/dev/null | wc -l)
echo "Files remaining: $REMAINING (expected ~50-100)"

sudo umount "$MOUNT_POINT"

# The key gate: advfsdb verify must pass
# If log records were interleaved, recovery would misassign redo/undo
# and leave inconsistent state
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after concurrent create+delete"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount verify
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
REMOUNT_COUNT=$(ls "$MOUNT_POINT"/conc_*.txt 2>/dev/null | wc -l)
echo "After remount: $REMOUNT_COUNT files (was $REMAINING)"

# Each surviving file should be fully intact (not partial)
PARTIAL=0
for f in "$MOUNT_POINT"/conc_*.txt; do
    [ -f "$f" ] || continue
    CONTENT=$(cat "$f" 2>/dev/null || echo "")
    if [ -z "$CONTENT" ]; then
        echo "PARTIAL: $(basename $f) exists but empty"
        PARTIAL=$((PARTIAL + 1))
    fi
done

if [ "$PARTIAL" -gt 0 ]; then
    echo "FAIL: $PARTIAL files in partial state"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_create_delete — $REMAINING files, 0 partial, verify clean"
exit $PASS
