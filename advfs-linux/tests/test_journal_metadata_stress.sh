#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_journal_metadata_stress.sh — 100 rapid overwrites under journal
# Phase 2.3b — journal lock contention + rapid commit/checkpoint
# TDD: Fails until journal is implemented.
#
# Each overwrite triggers write_inode → journal transaction for BMTR_FS_STAT.
# Catches: journal lock contention, LSN overflow, rapid cycling.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

ITERATIONS=100

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Find an existing file
TARGET=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	TARGET=$(basename "$f")
	break
done
[ -n "$TARGET" ] || { echo "FAIL: no file to overwrite"; exit $FAIL; }

echo "Overwriting $TARGET $ITERATIONS times..."
for i in $(seq 1 $ITERATIONS); do
	echo "iteration-$i-$$" | sudo tee "$MOUNT_POINT/$TARGET" > /dev/null \
		|| { echo "FAIL: overwrite $i failed"; exit $FAIL; }
done
echo "All $ITERATIONS overwrites succeeded"

# Verify last write content
EXPECTED="iteration-$ITERATIONS-$$"
ACTUAL=$(cat "$MOUNT_POINT/$TARGET")
[ "$ACTUAL" = "$EXPECTED" ] \
	|| { echo "FAIL: content is '$ACTUAL', expected '$EXPECTED'"; exit $FAIL; }

# Verify after remount — only last write should survive
FINAL_MD5=$(md5sum "$MOUNT_POINT/$TARGET" | awk '{print $1}')
sync; sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RO remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

RO_CONTENT=$(cat "$MOUNT_POINT/$TARGET")
[ "$RO_CONTENT" = "$EXPECTED" ] \
	|| { echo "FAIL: content after remount is '$RO_CONTENT'"; exit $FAIL; }
echo "Final content verified after remount"

sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_journal_metadata_stress ($ITERATIONS overwrites)"
exit $PASS
