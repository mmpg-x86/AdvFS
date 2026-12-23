#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_statfs.sh — mount, run df/stat -f, verify block sizes and counts
# Phase 1 Step 1.2 — statfs/statvfs support
# TDD: Written BEFORE kernel implementation exists.
#
# Per review R3: sb_set_blocksize(8192) impossible on 4K pages.
# f_frsize must be 4096. Per review: verify block counts reasonable, f_bfree=0 for RO.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Running df..."
DF_OUTPUT=$(df "$MOUNT_POINT" 2>&1) || { echo "FAIL: df failed"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "$DF_OUTPUT"

TOTAL_BLOCKS=$(echo "$DF_OUTPUT" | tail -1 | awk '{print $2}')
[ -n "$TOTAL_BLOCKS" ] && [ "$TOTAL_BLOCKS" != "0" ] \
	|| { echo "FAIL: df reports zero total blocks"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Checking df -T..."
df -T "$MOUNT_POINT" | grep -q "advfs" \
	|| { echo "FAIL: df -T doesn't show advfs"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# f_frsize must be 4096 (per review: impossible to set 8K on 4K-page x86_64)
FRSIZE=$(stat -f -c '%S' "$MOUNT_POINT" 2>/dev/null || echo "")
echo "f_frsize: $FRSIZE"
if [ -n "$FRSIZE" ] && [ "$FRSIZE" != "4096" ]; then
	echo "FAIL: f_frsize=$FRSIZE, expected 4096"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Total blocks reasonable for 64MB (per review S1)
STAT_TOTAL=$(stat -f -c '%b' "$MOUNT_POINT" 2>/dev/null || echo "0")
echo "Total blocks: $STAT_TOTAL"
[ "$STAT_TOTAL" != "0" ] || { echo "FAIL: 0 total blocks"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
EXPECTED_MIN=$((64 * 1024 * 1024 / 4096 / 2))
[ "$STAT_TOTAL" -ge "$EXPECTED_MIN" ] \
	|| { echo "FAIL: total blocks $STAT_TOTAL too low (expected > $EXPECTED_MIN)"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Per review R4: RO mount should report real free space from ODS (not 0).
# Reporting 0 makes df show "100% used" which is misleading. ext4/XFS
# report real free space on RO mounts. Check sane range instead.
FREE_BLOCKS=$(stat -f -c '%f' "$MOUNT_POINT" 2>/dev/null || echo "")
echo "Free blocks: $FREE_BLOCKS"
if [ -n "$FREE_BLOCKS" ]; then
	[ "$FREE_BLOCKS" -ge 0 ] \
		|| { echo "FAIL: negative free blocks"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	[ "$FREE_BLOCKS" -le "$STAT_TOTAL" ] \
		|| { echo "FAIL: free blocks ($FREE_BLOCKS) > total ($STAT_TOTAL)"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_statfs"
exit $PASS
