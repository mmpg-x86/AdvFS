#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_concurrent_4thread.sh — 4-thread mixed workload (fsstress preview)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 256m no || exit $FAIL

# 4 parallel streams, each doing create+write+delete
for stream in A B C D; do
    (
        for i in $(seq 1 100); do
            sudo touch "$MOUNT_POINT/${stream}_$i.txt" 2>/dev/null
            echo "${stream}-data-$i" | sudo tee "$MOUNT_POINT/${stream}_$i.txt" > /dev/null 2>&1
            # Delete every other file
            [ $((i % 2)) -eq 0 ] && sudo rm -f "$MOUNT_POINT/${stream}_$((i-1)).txt" 2>/dev/null
        done
    ) &
done
wait
sync

# Count results
TOTAL=$(ls "$MOUNT_POINT"/*.txt 2>/dev/null | wc -l)
echo "Total files after 4-thread stress: $TOTAL"

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after 4-thread stress"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount verify
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
REMOUNT_TOTAL=$(ls "$MOUNT_POINT"/*.txt 2>/dev/null | wc -l)
echo "After remount: $REMOUNT_TOTAL files (was $TOTAL)"

# Spot check content
SPOT_OK=0
for stream in A B C D; do
    f="$MOUNT_POINT/${stream}_100.txt"
    if [ -f "$f" ]; then
        CONTENT=$(cat "$f")
        [ "$CONTENT" = "${stream}-data-100" ] && SPOT_OK=$((SPOT_OK + 1))
    fi
done
echo "Spot check: $SPOT_OK/4 streams have correct last file"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_4thread — $TOTAL files, verify clean"
exit $PASS
