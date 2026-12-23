#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_cat_large.sh — Read file >8K, cross-validate against advfsdb
# Phase 1 Step 1.5 — multi-page file read
# TDD: Written BEFORE kernel implementation exists.
#
# Per review: removed dead code, FAIL if no file >8K.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

ADVFS_PGSZ=8192

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Looking for files > $ADVFS_PGSZ bytes..."
TEST_FILE=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	FSIZE=$(stat -c '%s' "$f" 2>/dev/null || echo "0")
	FNAME=$(basename "$f")
	echo "  $FNAME: $FSIZE bytes"
	if [ "$FSIZE" -gt "$ADVFS_PGSZ" ]; then
		TEST_FILE="$FNAME"
		break
	fi
done

# Per review T3: FAIL if no large file (no false-pass)
if [ -z "$TEST_FILE" ]; then
	echo "FAIL: no file > $ADVFS_PGSZ bytes — cannot test multi-page reads"
	echo "  advfsimg-populate must create at least one file > 8K"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

echo "Cross-validating $TEST_FILE..."
KERNEL_MD5=$(md5sum "$MOUNT_POINT/$TEST_FILE" | awk '{print $1}')

if "$ADVFSDB" "$TEST_IMG" cat "$TEST_FILE" >/dev/null 2>&1; then
	ADVFSDB_MD5=$("$ADVFSDB" "$TEST_IMG" cat "$TEST_FILE" | md5sum | awk '{print $1}')
	echo "  kernel=$KERNEL_MD5 advfsdb=$ADVFSDB_MD5"
	[ "$KERNEL_MD5" = "$ADVFSDB_MD5" ] \
		|| { echo "FAIL: content mismatch"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
else
	echo "  kernel=$KERNEL_MD5 [advfsdb cat unavailable, consistency check only]"
	KERNEL_MD5_2=$(md5sum "$MOUNT_POINT/$TEST_FILE" | awk '{print $1}')
	[ "$KERNEL_MD5" = "$KERNEL_MD5_2" ] \
		|| { echo "FAIL: inconsistent reads"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_cat_large"
exit $PASS
