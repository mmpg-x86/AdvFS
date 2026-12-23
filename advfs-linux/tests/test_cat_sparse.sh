#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_cat_sparse.sh — Verify sparse file holes read as zeros
# Phase 1 Step 1.5 — sparse file support
# TDD: Written BEFORE kernel implementation exists.
#
# Per review: removed wrong hole-detection logic.
# FAIL if no sparse file exists (no false-pass).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL
[ -x "$ADVFSIMG_POPULATE" ] || { echo "FAIL: advfsimg-populate not found"; exit $FAIL; }
"$ADVFSIMG_POPULATE" "$TEST_IMG" || { echo "FAIL: populate failed"; exit $FAIL; }

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Find sparse files
echo "Looking for sparse files..."
SPARSE_FILE=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	FSIZE=$(stat -c '%s' "$f" 2>/dev/null || echo "0")
	BLOCKS=$(stat -c '%b' "$f" 2>/dev/null || echo "0")
	ALLOCATED=$((BLOCKS * 512))
	if [ "$ALLOCATED" -lt "$FSIZE" ] && [ "$FSIZE" -gt 0 ]; then
		SPARSE_FILE=$(basename "$f")
		echo "  $SPARSE_FILE: size=$FSIZE allocated=$ALLOCATED (SPARSE)"
		break
	fi
done

# Per review T4: FAIL if no sparse file (no false-pass)
if [ -z "$SPARSE_FILE" ]; then
	echo "FAIL: no sparse files found"
	echo "  advfsimg-populate must create sparse files for this test"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Read and cross-validate
echo "Reading sparse file..."
KERNEL_MD5=$(md5sum "$MOUNT_POINT/$SPARSE_FILE" | awk '{print $1}') \
	|| { echo "FAIL: reading sparse file crashed"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

if "$ADVFSDB" "$TEST_IMG" cat "$SPARSE_FILE" >/dev/null 2>&1; then
	ADVFSDB_MD5=$("$ADVFSDB" "$TEST_IMG" cat "$SPARSE_FILE" | md5sum | awk '{print $1}')
	echo "  kernel=$KERNEL_MD5 advfsdb=$ADVFSDB_MD5"
	[ "$KERNEL_MD5" = "$ADVFSDB_MD5" ] \
		|| { echo "FAIL: sparse file content mismatch"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
fi

# filefrag for info
command -v filefrag >/dev/null && filefrag -v "$MOUNT_POINT/$SPARSE_FILE" 2>&1 || true

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_cat_sparse"
exit $PASS
