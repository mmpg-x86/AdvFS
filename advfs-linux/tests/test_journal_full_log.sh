#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_journal_full_log.sh — Fill journal log (200+ extends), verify wraparound
# Phase 2.3b — journal wraparound
# TDD: Fails until journal is implemented.
#
# 512 log pages, ~4 pages per extend transaction. 200 extends should fill
# and wrap the log. Catches: log wraparound bugs, head/tail pointer
# arithmetic, checkpoint not advancing, log full → hang.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

EXTENDS=200

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Find an existing file to extend
TARGET=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	TARGET=$(basename "$f")
	break
done
[ -n "$TARGET" ] || { echo "FAIL: no file to extend"; exit $FAIL; }

echo "Performing $EXTENDS appends to $TARGET (should wrap journal log)..."
for i in $(seq 1 $EXTENDS); do
	dd if=/dev/urandom bs=8192 count=1 2>/dev/null \
		| sudo tee -a "$MOUNT_POINT/$TARGET" > /dev/null \
		|| { echo "FAIL: append $i failed"; exit $FAIL; }
	[ $((i % 50)) -eq 0 ] && echo "  $i/$EXTENDS appends"
done

FINAL_SIZE=$(stat -c '%s' "$MOUNT_POINT/$TARGET")
echo "Final size: $FINAL_SIZE bytes after $EXTENDS appends"

FINAL_MD5=$(md5sum "$MOUNT_POINT/$TARGET" | awk '{print $1}')

# No errors in dmesg during heavy journal activity
DMESG_MID=$(get_new_dmesg)
if echo "$DMESG_MID" | grep -qiE "advfs.*journal.*full|advfs.*log.*full|advfs.*no.space.*log"; then
	echo "FAIL: journal full error during extends"
	echo "$DMESG_MID" | grep -iE "journal|log"
	exit $FAIL
fi

# Verify data survives remount
sync; sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RO remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

RO_SIZE=$(stat -c '%s' "$MOUNT_POINT/$TARGET")
RO_MD5=$(md5sum "$MOUNT_POINT/$TARGET" | awk '{print $1}')

[ "$RO_SIZE" -eq "$FINAL_SIZE" ] \
	|| { echo "FAIL: size $RO_SIZE != $FINAL_SIZE after remount"; exit $FAIL; }
[ "$RO_MD5" = "$FINAL_MD5" ] \
	|| { echo "FAIL: md5 mismatch after remount"; exit $FAIL; }
echo "Data verified after $EXTENDS journal transactions + remount"

sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify after log wraparound"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_journal_full_log ($EXTENDS extends)"
exit $PASS
