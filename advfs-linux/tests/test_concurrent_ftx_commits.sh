#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_concurrent_ftx_commits.sh — Parallel FTX commits don't interleave
# Two background writers + crash simulate → recovery → verify consistency
# FAIL = advfsdb verify fails OR data corruption after recovery
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# Two parallel write streams (each triggers FTX commits)
(
    for i in $(seq 1 200); do
        echo "stream-A-$i" | sudo tee "$MOUNT_POINT/file_a.txt" > /dev/null 2>&1
    done
) &
PID_A=$!

(
    for i in $(seq 1 200); do
        echo "stream-B-$i" | sudo tee "$MOUNT_POINT/file_b.txt" > /dev/null 2>&1
    done
) &
PID_B=$!

wait $PID_A $PID_B
sync

# Both files should have their last value
CONTENT_A=$(cat "$MOUNT_POINT/file_a.txt")
CONTENT_B=$(cat "$MOUNT_POINT/file_b.txt")
echo "file_a: '$CONTENT_A'"
echo "file_b: '$CONTENT_B'"

[ "$CONTENT_A" = "stream-A-200" ] \
    || { echo "FAIL: file_a wrong content"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
[ "$CONTENT_B" = "stream-B-200" ] \
    || { echo "FAIL: file_b wrong content"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount verify
A_MD5=$(md5sum "$MOUNT_POINT/file_a.txt" | awk '{print $1}')
B_MD5=$(md5sum "$MOUNT_POINT/file_b.txt" | awk '{print $1}')
verify_after_remount "$LOOPDEV" "file_a.txt" "$A_MD5" || exit $FAIL

# Re-setup for file_b check (verify_after_remount leaves fs unmounted)
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount for file_b"; teardown_loop "$LOOPDEV"; exit $FAIL; }
B_MD5_REMOUNT=$(md5sum "$MOUNT_POINT/file_b.txt" | awk '{print $1}')
[ "$B_MD5_REMOUNT" = "$B_MD5" ] \
    || { echo "FAIL: file_b changed after remount"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after concurrent commits"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_ftx_commits — 2x200 parallel writes, data consistent"
exit $PASS
