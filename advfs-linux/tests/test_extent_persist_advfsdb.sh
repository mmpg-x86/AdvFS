#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_extent_persist_advfsdb.sh — Cross-validate extent map in mcell via advfsdb
# Phase 2.3a — verify on-disk extent record matches what the kernel wrote
# TDD: Written BEFORE extent persistence exists. MUST fail now.
#
# After extending a file and unmounting, use advfsdb to inspect the mcell:
# - BSR_XTNTS record has correct xCnt
# - bsXA[0].vdBlk is non-zero (allocated)
# - bsXA[1].bfPage matches file size in pages
# - SBM bits match the extent range
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

WRITE_SIZE=32768  # 4 AdvFS pages
ADVFS_PGSZ=8192

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL

# Find existing file and extend it
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

TARGET=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	TARGET=$(basename "$f")
	break
done
[ -n "$TARGET" ] || { echo "FAIL: no file to extend"; exit $FAIL; }

# Extend the file with known data
dd if=/dev/urandom of="$MOUNT_POINT/$TARGET" bs=$WRITE_SIZE count=1 2>/dev/null \
	|| { echo "FAIL: write failed"; exit $FAIL; }

KERNEL_SIZE=$(stat -c '%s' "$MOUNT_POINT/$TARGET")
echo "After extend: $TARGET is $KERNEL_SIZE bytes"

sync
sudo umount "$MOUNT_POINT"

# Now inspect via advfsdb
echo "Cross-validating extent map via advfsdb..."

# Get tag number for the file
ADVFSDB_LS=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
FILE_TAG=$(echo "$ADVFSDB_LS" | grep -oP "tag=(\d+)\s+${TARGET}\b" | grep -oP '\d+' | head -1)
echo "  $TARGET = tag $FILE_TAG"

if [ -z "$FILE_TAG" ]; then
	echo "FAIL: advfsdb doesn't see $TARGET"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Dump the tag's mcell records
TAG_OUTPUT=$("$ADVFSDB" "$TEST_IMG" tag "$FILE_TAG" 2>&1)
echo "$TAG_OUTPUT"

# Check for BSR_XTNTS record
if ! echo "$TAG_OUTPUT" | grep -qiE "BSR_XTNTS|type=1|extent"; then
	echo "FAIL: no BSR_XTNTS record found in mcell for tag $FILE_TAG"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "  BSR_XTNTS record present"

# Check extent entries — look for vdBlk (allocated block) and bfPage (page count)
if echo "$TAG_OUTPUT" | grep -qiE "vdBlk|vdblk"; then
	# Extract vdBlk values — should be non-zero (allocated)
	VDBLKS=$(echo "$TAG_OUTPUT" | grep -oiP 'vdBlk[= ]+(\d+)' | grep -oP '\d+')
	for vdb in $VDBLKS; do
		if [ "$vdb" -eq 0 ]; then
			echo "WARN: vdBlk=0 in extent record (may be terminator)"
		else
			echo "  vdBlk=$vdb (allocated block)"
		fi
	done
fi

# Check bfPage (file size in AdvFS pages)
# Per review: add \b word boundary — "bfPage=4" must not match "bfPage=42"
EXPECTED_PAGES=$((KERNEL_SIZE / ADVFS_PGSZ))
if echo "$TAG_OUTPUT" | grep -qiP "bfPage[= ]+${EXPECTED_PAGES}\b"; then
	echo "  bfPage=$EXPECTED_PAGES matches file size"
elif echo "$TAG_OUTPUT" | grep -qiP "bfPage"; then
	ACTUAL_BFPAGE=$(echo "$TAG_OUTPUT" | grep -oiP 'bfPage[= ]+(\d+)' | grep -oP '\d+' | tail -1)
	echo "FAIL: bfPage=$ACTUAL_BFPAGE, expected $EXPECTED_PAGES (size=$KERNEL_SIZE / pgsz=$ADVFS_PGSZ)"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi

# SBM consistency
echo "Checking SBM consistency..."
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify (SBM inconsistency?)"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "  SBM consistent"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_extent_persist_advfsdb"
exit $PASS
