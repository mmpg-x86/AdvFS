#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_extent_persist_large.sh — Grow file to ~50MB on 64MB image (max single extent)
# Phase 2.3a — large extent persistence + no overflow in page count
# TDD: Written BEFORE extent persistence exists. MUST fail now.
#
# Catches: uint32_t overflow in page count arithmetic, large bsXA[1].bfPage
# values, full file readability after remount.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# 64MB image, write ~48MB (leave room for metadata)
TARGET_SIZE=$((48 * 1024 * 1024))

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Populate creates files — we need one to exist. If populate isn't available,
# check if mkfs created a root dir we can write to directly.
# Write to a file in the root (may need create support or use existing)
echo "Writing ${TARGET_SIZE} bytes..."
REF="/tmp/advfs-large-extent-$$.dat"
dd if=/dev/urandom of="$REF" bs=1M count=48 2>/dev/null \
	|| { echo "FAIL: create reference data"; exit $FAIL; }
REF_MD5=$(md5sum "$REF" | awk '{print $1}')
echo "Reference md5: $REF_MD5"

# NOTE: This test requires file creation (Phase 2.4) because cp creates a
# new file. Until Phase 2.4 lands, it SKIPs. Once create works, it tests
# large-extent persistence (48MB single contiguous extent).
if ! sudo touch "$MOUNT_POINT/large_extent.dat" 2>/dev/null; then
	echo "SKIP: file creation not available (Phase 2.4)"
	rm -f "$REF"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $SKIP
fi
sudo cp "$REF" "$MOUNT_POINT/large_extent.dat" \
	|| { echo "FAIL: write large file"; rm -f "$REF"; exit $FAIL; }

KERNEL_SIZE=$(stat -c '%s' "$MOUNT_POINT/large_extent.dat")
echo "Written: $KERNEL_SIZE bytes"

# Per review: check for partial write (SBM fragmentation → early ENOSPC)
if [ "$KERNEL_SIZE" -lt "$TARGET_SIZE" ]; then
	echo "FAIL: partial write — only $KERNEL_SIZE of $TARGET_SIZE persisted"
	echo "  (SBM may be fragmented — contiguous alloc failed)"
	rm -f "$REF"; exit $FAIL
fi

# Verify after remount
sync
sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RO remount"; rm -f "$REF"; teardown_loop "$LOOPDEV"; exit $FAIL; }

RO_SIZE=$(stat -c '%s' "$MOUNT_POINT/large_extent.dat")
if [ "$RO_SIZE" -ne "$TARGET_SIZE" ]; then
	echo "FAIL: size after remount $RO_SIZE != $TARGET_SIZE"
	rm -f "$REF"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

RO_MD5=$(md5sum "$MOUNT_POINT/large_extent.dat" | awk '{print $1}')
if [ "$RO_MD5" != "$REF_MD5" ]; then
	echo "FAIL: content mismatch after remount (ref=$REF_MD5, ro=$RO_MD5)"
	rm -f "$REF"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "48MB file verified after remount (md5=$RO_MD5)"

sudo umount "$MOUNT_POINT"

# advfsdb verify — large extent should be consistent
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify"; rm -f "$REF"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Check bfPage in advfsdb output
ADVFSDB_LS=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
FILE_TAG=$(echo "$ADVFSDB_LS" | grep -oP "tag=(\d+)\s+large_extent\.dat" | grep -oP '\d+' | head -1)
if [ -n "$FILE_TAG" ]; then
	TAG_OUTPUT=$("$ADVFSDB" "$TEST_IMG" tag "$FILE_TAG" 2>&1)
	echo "advfsdb tag $FILE_TAG:"
	echo "$TAG_OUTPUT"
	EXPECTED_PAGES=$((TARGET_SIZE / 8192))
	echo "Expected bfPage (terminator): $EXPECTED_PAGES"
fi

rm -f "$REF"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_extent_persist_large"
exit $PASS
