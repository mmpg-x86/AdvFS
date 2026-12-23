#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mkfs_bmtr.sh — Verify mkfs writes BMTR_FS_STAT records in mcells
# TDD: Written BEFORE mkfs writes BMTR_FS_STAT.
#
# After mkfs creates an image, use advfsdb to dump the root dir's mcell
# records and verify a record with type 255 exists containing S_IFDIR.
# Currently FAILS: mkfs doesn't write BMTR_FS_STAT yet.
set -euo pipefail

MKFS="$(cd "$(dirname "$0")" && pwd)/../../tools/mkfs/mkfs_advfs"
ADVFSDB="$(cd "$(dirname "$0")" && pwd)/../../tools/advfsdb/advfsdb"
TEST_IMG="/tmp/test-mkfs-bmtr-$$.img"

PASS=0; FAIL=1

cleanup() {
	rm -f "$TEST_IMG"
}
trap cleanup EXIT

[ -x "$MKFS" ] || { echo "FAIL: mkfs_advfs not found at $MKFS"; exit $FAIL; }
[ -x "$ADVFSDB" ] || { echo "FAIL: advfsdb not found at $ADVFSDB"; exit $FAIL; }

# Create a minimal image
echo "Creating test image..."
"$MKFS" -s 8m -d testdom -f default "$TEST_IMG" \
	|| { echo "FAIL: mkfs_advfs failed"; exit $FAIL; }

# Dump root dir's mcell records (tag 2)
echo "Dumping root dir mcell records (tag 2)..."
TAG_OUTPUT=$("$ADVFSDB" "$TEST_IMG" tag 2 2>&1) || true
echo "$TAG_OUTPUT"

# Look for a record with type 255 (BMTR_FS_STAT)
echo "Looking for type 255 record..."
if echo "$TAG_OUTPUT" | grep -qiE "type[= ]*255|BMTR_FS_STAT|fs_stat"; then
	echo "Found type 255 (BMTR_FS_STAT) record in root dir mcell"
else
	echo "FAIL: no type 255 (BMTR_FS_STAT) record found in root dir mcell"
	echo "  mkfs_advfs must be updated to write BMTR_FS_STAT records"
	exit $FAIL
fi

# Verify the record contains S_IFDIR (0040000) in st_mode for the root dir
# This depends on advfsdb's output format for type 255 records.
if echo "$TAG_OUTPUT" | grep -qiE "mode.*0?40755|mode.*16877|S_IFDIR"; then
	echo "BMTR_FS_STAT contains S_IFDIR mode bits for root dir"
else
	echo "FAIL: BMTR_FS_STAT record does not contain S_IFDIR for root dir"
	echo "  Expected mode with S_IFDIR (040755 or 16877 decimal)"
	exit $FAIL
fi

# Per review: also check that non-root files get BMTR_FS_STAT records
POPULATE="$(cd "$(dirname "$0")" && pwd)/../../tools/advfsimg-populate/advfsimg-populate"
if [ -x "$POPULATE" ]; then
	echo "Populating image and checking file tags..."
	"$POPULATE" "$TEST_IMG" 2>&1 || true
	FIRST_FILE_TAG=$("$ADVFSDB" "$TEST_IMG" ls 2>&1 \
		| grep -oP 'tag=(\d+)' | grep -v 'tag=2' | head -1 | grep -oP '\d+')
	if [ -n "$FIRST_FILE_TAG" ]; then
		FILE_OUTPUT=$("$ADVFSDB" "$TEST_IMG" tag "$FIRST_FILE_TAG" 2>&1)
		echo "$FILE_OUTPUT"
		if echo "$FILE_OUTPUT" | grep -qiE "type[= ]*255|BMTR_FS_STAT|fs_stat"; then
			echo "File tag $FIRST_FILE_TAG has BMTR_FS_STAT record"
		else
			echo "FAIL: file tag $FIRST_FILE_TAG has no BMTR_FS_STAT record"
			exit $FAIL
		fi
	fi
fi

# Verify advfsdb can still verify the image
echo "Running advfsdb verify..."
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify failed on image with BMTR_FS_STAT"; exit $FAIL; }

echo "PASS: test_mkfs_bmtr"
exit $PASS
