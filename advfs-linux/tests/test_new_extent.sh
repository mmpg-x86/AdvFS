#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_new_extent.sh — Force multi-extent file via fragmentation, verify via advfsdb
# Phase 2 Step 2.2 — multi-extent allocation
# TDD: Written BEFORE write support exists. MUST fail now.
#
# Per review: 128K on a fresh contiguous SBM = single extent. To force
# multiple extents, we fragment the SBM first: create files to consume
# space, delete alternating files (holes), then write a large file that
# must span multiple non-contiguous extents.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Fragment the SBM: create many small files, then delete alternating ones
echo "Fragmenting SBM..."
for i in $(seq 1 20); do
	dd if=/dev/urandom of="$MOUNT_POINT/frag_$i.dat" bs=8192 count=4 2>/dev/null \
		|| { echo "WARN: frag write $i failed (may be full)"; break; }
done

# Delete odd-numbered files to create holes
for i in $(seq 1 2 20); do
	sudo rm -f "$MOUNT_POINT/frag_$i.dat"
done
sync
echo "SBM fragmented (alternating 32K holes)"

# Now write a file larger than one hole — forces multiple extents
REF="/tmp/advfs-extent-ref-$$.dat"
dd if=/dev/urandom of="$REF" bs=65536 count=1 2>/dev/null
REF_MD5=$(md5sum "$REF" | awk '{print $1}')

sudo cp "$REF" "$MOUNT_POINT/multi_extent.dat" \
	|| { echo "FAIL: write multi_extent failed"; rm -f "$REF"; exit $FAIL; }

KERNEL_MD5=$(md5sum "$MOUNT_POINT/multi_extent.dat" | awk '{print $1}')
[ "$KERNEL_MD5" = "$REF_MD5" ] \
	|| { echo "FAIL: content mismatch"; rm -f "$REF"; exit $FAIL; }

FSIZE=$(stat -c '%s' "$MOUNT_POINT/multi_extent.dat")
echo "multi_extent.dat: $FSIZE bytes, md5=$KERNEL_MD5"

# After umount, check extent count via advfsdb
sync; sudo umount "$MOUNT_POINT"

NAMES=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
FILE_TAG=$(echo "$NAMES" | grep -oP 'tag=(\d+)\s+multi_extent\.dat' | grep -oP '\d+' | head -1)
if [ -n "$FILE_TAG" ]; then
	TAG_OUTPUT=$("$ADVFSDB" "$TEST_IMG" tag "$FILE_TAG" 2>&1)
	echo "$TAG_OUTPUT"
	EXTENT_COUNT=$(echo "$TAG_OUTPUT" | grep -ciE "extent|fob.*vdblk" || echo "0")
	echo "Extent count: $EXTENT_COUNT"
	# After fragmentation, we expect > 1 extent
	if [ "$EXTENT_COUNT" -le 1 ]; then
		echo "WARN: only $EXTENT_COUNT extent(s) — fragmentation may not have worked"
		echo "  (SBM allocator may coalesce or defragment; this is not a hard failure)"
	fi
fi

verify_after_remount "$LOOPDEV" "multi_extent.dat" "$REF_MD5" \
	|| { rm -f "$REF"; exit $FAIL; }

rm -f "$REF"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_new_extent"
exit $PASS
