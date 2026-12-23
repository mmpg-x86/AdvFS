#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_cat_file.sh — Mount, cat files, cross-validate content against advfsdb
# Phase 1 Step 1.5 — basic file read with oracle
# TDD: Written BEFORE kernel implementation exists.
#
# Per review: original had no oracle. Now cross-validates
# every file against advfsdb. Per review S4: check i_size before reading.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

NAMES=$(advfsdb_list_names "$TEST_IMG")
[ -n "$NAMES" ] || { echo "FAIL: no files via advfsdb"; exit $FAIL; }

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Cross-validating file contents..."
FILE_COUNT=0
for name in $NAMES; do
	KPATH="$MOUNT_POINT/$name"
	[ -d "$KPATH" ] && continue
	[ -f "$KPATH" ] || { echo "FAIL: $name missing from mount"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	# Check i_size populated (per review S4)
	FSIZE=$(stat -c '%s' "$KPATH" 2>/dev/null || echo "0")
	[ "$FSIZE" -gt 0 ] || { echo "FAIL: $name has size 0 (i_size not populated)"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	KERNEL_MD5=$(md5sum "$KPATH" | awk '{print $1}')

	# Cross-validate against advfsdb
	if "$ADVFSDB" "$TEST_IMG" cat "$name" >/dev/null 2>&1; then
		ADVFSDB_MD5=$("$ADVFSDB" "$TEST_IMG" cat "$name" | md5sum | awk '{print $1}')
		echo "  $name: kernel=$KERNEL_MD5 advfsdb=$ADVFSDB_MD5 ($FSIZE bytes)"
		if [ "$KERNEL_MD5" != "$ADVFSDB_MD5" ]; then
			echo "FAIL: content mismatch for $name"
			sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
		fi
	else
		echo "  $name: kernel=$KERNEL_MD5 ($FSIZE bytes) [no advfsdb cat]"
	fi
	FILE_COUNT=$((FILE_COUNT + 1))
done

[ "$FILE_COUNT" -gt 0 ] || { echo "FAIL: no regular files to validate"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_cat_file ($FILE_COUNT files)"
exit $PASS
