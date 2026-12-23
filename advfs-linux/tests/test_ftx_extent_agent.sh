#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_extent_agent.sh — extent agent 17 correctness after 5 extends
# Per review: use tee -a (not dd oflag=append), parse bfPage from advfsdb
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

ADVFS_PGSZ=8192
EXTENDS=5

setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

ORIG_SIZE=$(stat -c '%s' "$MOUNT_POINT/hello.txt")

# Use tee -a (reliable append via write(2)) instead of dd oflag=append
for i in $(seq 1 $EXTENDS); do
    dd if=/dev/urandom bs=$ADVFS_PGSZ count=1 2>/dev/null \
        | sudo tee -a "$MOUNT_POINT/hello.txt" > /dev/null \
        || { echo "FAIL: append $i failed"; exit $FAIL; }
done
sync

EXPECTED_SIZE=$((ORIG_SIZE + EXTENDS * ADVFS_PGSZ))
ACTUAL_SIZE=$(stat -c '%s' "$MOUNT_POINT/hello.txt")
echo "Size: $ORIG_SIZE -> $ACTUAL_SIZE (expected $EXPECTED_SIZE)"

AFTER_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')

verify_after_remount "$LOOPDEV" "hello.txt" "$AFTER_MD5" \
    || { teardown_loop "$LOOPDEV"; exit $FAIL; }

# advfsdb extent check with bfPage verification
sudo umount "$MOUNT_POINT" 2>/dev/null || true
TAG_OUT=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
FILE_TAG=$(echo "$TAG_OUT" | grep -oP 'tag=(\d+)\s+hello\.txt' | grep -oP '\d+' | head -1)
if [ -n "$FILE_TAG" ]; then
    echo "Extent info for tag $FILE_TAG:"
    TAG_DETAIL=$("$ADVFSDB" "$TEST_IMG" tag "$FILE_TAG" 2>&1)
    echo "$TAG_DETAIL"

    # Per review: verify bfPage matches expected page count
    EXPECTED_PAGES=$((EXPECTED_SIZE / ADVFS_PGSZ))
    if echo "$TAG_DETAIL" | grep -qiP "bfPage"; then
        ACTUAL_BFPAGE=$(echo "$TAG_DETAIL" | grep -oiP 'bfPage[= ]+(\d+)' | grep -oP '\d+' | tail -1)
        echo "bfPage: $ACTUAL_BFPAGE (expected $EXPECTED_PAGES)"
        if [ -n "$ACTUAL_BFPAGE" ] && [ "$ACTUAL_BFPAGE" -ne "$EXPECTED_PAGES" ]; then
            echo "FAIL: bfPage mismatch ($ACTUAL_BFPAGE != $EXPECTED_PAGES)"
            teardown_loop "$LOOPDEV"; exit $FAIL
        fi
    fi
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_extent_agent ($EXTENDS extends)"
exit $PASS
