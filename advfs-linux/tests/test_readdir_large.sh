#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_readdir_large.sh — Mount image with 100+ entries, cross-validate
# Phase 1 Step 1.4 — large directory readdir
# TDD: Written BEFORE kernel implementation exists.
#
# Per review T5: FAIL if <100 entries (no false-pass WARN).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

EXPECTED_MIN_ENTRIES=100

echo "Creating test image..."
create_test_image "$TEST_IMG" 256m || exit $FAIL
[ -x "$ADVFSIMG_POPULATE" ] || { echo "FAIL: advfsimg-populate not found"; exit $FAIL; }
"$ADVFSIMG_POPULATE" "$TEST_IMG" || { echo "FAIL: populate failed"; exit $FAIL; }

ADVFSDB_COUNT=$(advfsdb_count_entries "$TEST_IMG")
echo "advfsdb: $ADVFSDB_COUNT entries"

# Per review T5: FAIL if fixture doesn't have enough entries
if [ "$ADVFSDB_COUNT" -lt "$EXPECTED_MIN_ENTRIES" ]; then
	echo "FAIL: only $ADVFSDB_COUNT entries (need $EXPECTED_MIN_ENTRIES+)"
	echo "  advfsimg-populate must support --files N"
	exit $FAIL
fi

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

KERNEL_COUNT=$(ls -1 "$MOUNT_POINT" | wc -l)
echo "Kernel: $KERNEL_COUNT entries"

if [ "$KERNEL_COUNT" != "$ADVFSDB_COUNT" ]; then
	echo "FAIL: count mismatch — advfsdb=$ADVFSDB_COUNT kernel=$KERNEL_COUNT"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Name cross-validation
ADVFSDB_NAMES=$(advfsdb_list_names "$TEST_IMG")
KERNEL_NAMES=$(ls "$MOUNT_POINT" | sort)
DIFF=$(diff <(echo "$ADVFSDB_NAMES") <(echo "$KERNEL_NAMES") 2>&1) || true
if [ -n "$DIFF" ]; then
	echo "FAIL: names differ"
	echo "$DIFF"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_readdir_large ($KERNEL_COUNT entries)"
exit $PASS
