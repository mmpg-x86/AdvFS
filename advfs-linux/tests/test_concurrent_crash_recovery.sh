#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_concurrent_crash_recovery.sh — Concurrent FTX + crash + recovery
# Two streams write in parallel. Crash (loop detach). Recover. Verify.
# FAIL = advfsdb verify fails, partial files, or KASAN
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 128m || exit $FAIL
build_and_load || exit $FAIL

# Phase 1: clean mount, establish baseline
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Write synced baseline
echo "baseline" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
sync

# Phase 2: two parallel streams + crash
(
    for i in $(seq 1 100); do
        sudo touch "$MOUNT_POINT/crash_a_$i.txt" 2>/dev/null
        echo "a-$i" | sudo tee "$MOUNT_POINT/crash_a_$i.txt" > /dev/null 2>&1
    done
) &
PID_A=$!

(
    for i in $(seq 1 100); do
        sudo touch "$MOUNT_POINT/crash_b_$i.txt" 2>/dev/null
        echo "b-$i" | sudo tee "$MOUNT_POINT/crash_b_$i.txt" > /dev/null 2>&1
    done
) &
PID_B=$!

# Let streams run for 2 seconds then crash
sleep 2
kill $PID_A $PID_B 2>/dev/null
wait $PID_A $PID_B 2>/dev/null

# Crash: lazy umount + loop detach
sudo umount -l "$MOUNT_POINT" 2>/dev/null
sudo losetup -d "$LOOPDEV" 2>/dev/null
sleep 1

# Phase 3: recover and verify
save_dmesg_pos
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
if ! sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
    sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
        || { echo "FAIL: mount after crash"; sudo losetup -d "$LOOPDEV"; exit $FAIL; }
fi

DMESG_NEW=$(get_new_dmesg)
echo "Recovery messages:"
echo "$DMESG_NEW" | grep -iE 'advfs.*recovery|advfs.*replay|advfs.*dirty' | head -5

# Baseline must survive
if [ -f "$MOUNT_POINT/hello.txt" ]; then
    CONTENT=$(cat "$MOUNT_POINT/hello.txt")
    echo "hello.txt: '$CONTENT'"
    [ "$CONTENT" = "baseline" ] \
        || { echo "FAIL: baseline corrupted"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
else
    echo "FAIL: hello.txt missing (synced baseline)"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Concurrent files: some survive, some don't (both OK)
A_COUNT=$(ls "$MOUNT_POINT"/crash_a_*.txt 2>/dev/null | wc -l)
B_COUNT=$(ls "$MOUNT_POINT"/crash_b_*.txt 2>/dev/null | wc -l)
echo "Stream A survived: $A_COUNT, Stream B survived: $B_COUNT"

# Check for partial state (atomicity gate)
PARTIAL=0
for f in "$MOUNT_POINT"/crash_*.txt; do
    [ -f "$f" ] || continue
    CONTENT=$(cat "$f" 2>/dev/null || echo "")
    if [ -z "$CONTENT" ]; then
        PARTIAL=$((PARTIAL + 1))
    fi
done
echo "Partial files: $PARTIAL"

if [ "$PARTIAL" -gt 0 ]; then
    echo "FAIL: $PARTIAL files in partial state after concurrent crash recovery"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"

# advfsdb verify: THE KEY GATE
# If records were interleaved, recovery would misassign them →
# wrong redo/undo → corruption here
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after concurrent crash recovery"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "advfsdb verify: CLEAN"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_crash_recovery"
exit $PASS
