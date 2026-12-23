#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_mixed_dual_path.sh — 200-file mixed workload
# create/delete -> Phase 2 journal (dir ops, until 3.1g)
# write/extend -> FTX (write_inode + SBM + extent agents)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# Create 200 files with data
for i in $(seq 1 200); do
    sudo touch "$MOUNT_POINT/mix_$i.txt" 2>/dev/null || break
    echo "data-$i" | sudo tee "$MOUNT_POINT/mix_$i.txt" > /dev/null 2>&1
done

# Delete odd files
for i in $(seq 1 2 200); do
    sudo rm -f "$MOUNT_POINT/mix_$i.txt" 2>/dev/null
done

# Update even files
for i in $(seq 2 2 200); do
    echo "updated-$i" | sudo tee "$MOUNT_POINT/mix_$i.txt" > /dev/null 2>&1
done
sync

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after mixed workload"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount RO, spot-check
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

COUNT=$(find "$MOUNT_POINT" -maxdepth 1 -name 'mix_*.txt' 2>/dev/null | wc -l)
echo "Files surviving: $COUNT (expected ~100)"

# Per review: verify deleted odd files are absent
for i in 1 3 5 99 199; do
    if [ -e "$MOUNT_POINT/mix_$i.txt" ]; then
        echo "FAIL: deleted file mix_$i.txt still present after remount"
        sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
    fi
done
echo "Deleted odd files confirmed absent"

# Spot-check even files for correct updated content
SPOT_OK=0
for i in 2 50 100 200; do
    if [ -f "$MOUNT_POINT/mix_$i.txt" ]; then
        CONTENT=$(cat "$MOUNT_POINT/mix_$i.txt")
        if [ "$CONTENT" = "updated-$i" ]; then
            SPOT_OK=$((SPOT_OK + 1))
        else
            echo "FAIL: mix_$i.txt content wrong: '$CONTENT'"
            sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
        fi
    fi
done
# Per review: gate on minimum spot-checks passing (not vacuous pass)
if [ "$SPOT_OK" -lt 2 ]; then
    echo "FAIL: only $SPOT_OK spot-checks passed (expected >= 2)"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "Spot check: $SPOT_OK/4 pass"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_mixed_dual_path"
exit $PASS
