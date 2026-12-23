#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_extent_persist_remount.sh — 5 cycles of extend + remount + verify
# Phase 2.3a — extent persistence across repeated remounts
# TDD: Written BEFORE extent persistence exists. MUST fail now.
#
# Catches: extent cache reload from mcell, cumulative extent growth,
# byte-swap round-trip (write LE, read back, write again).
#
# Per review: use tee -a (append via write(2) → iomap),
# NOT dd seek + truncate (bypasses normal write path, breaks on sub-page
# files). Verify md5 not just size after each remount.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

CYCLES=5
CHUNK=8192  # 1 AdvFS page per cycle

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL

# Find an existing file to extend (no file creation needed)
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: initial RO mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
TARGET=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	TARGET=$(basename "$f")
	break
done
sudo umount "$MOUNT_POINT"

[ -n "$TARGET" ] || { echo "FAIL: no file on image to extend"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "Using $TARGET for extend cycles"

# Get initial content
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
ORIG_SIZE=$(stat -c '%s' "$MOUNT_POINT/$TARGET")
echo "Initial size: $ORIG_SIZE"

# Run extend + remount cycles using tee -a (real append path)
for cycle in $(seq 1 $CYCLES); do
	echo "--- Cycle $cycle/$CYCLES ---"

	# Generate deterministic chunk and append via write(2) → iomap
	dd if=/dev/urandom bs=$CHUNK count=1 2>/dev/null \
		| sudo tee -a "$MOUNT_POINT/$TARGET" > /dev/null \
		|| { echo "FAIL: append write cycle $cycle"; exit $FAIL; }

	EXPECTED_SIZE=$((ORIG_SIZE + cycle * CHUNK))
	ACTUAL_SIZE=$(stat -c '%s' "$MOUNT_POINT/$TARGET")
	echo "  Size after append: $ACTUAL_SIZE (expected $EXPECTED_SIZE)"

	# Capture md5 of entire file (not just size)
	WRITE_MD5=$(md5sum "$MOUNT_POINT/$TARGET" | awk '{print $1}')
	echo "  md5: $WRITE_MD5"

	# Remount RO — forces writeback, reads from disk
	sync
	sudo umount "$MOUNT_POINT"
	sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
		|| { echo "FAIL: RO remount cycle $cycle"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	RO_SIZE=$(stat -c '%s' "$MOUNT_POINT/$TARGET")
	RO_MD5=$(md5sum "$MOUNT_POINT/$TARGET" | awk '{print $1}')

	if [ "$RO_SIZE" -ne "$EXPECTED_SIZE" ]; then
		echo "FAIL: size after remount $RO_SIZE != $EXPECTED_SIZE (cycle $cycle)"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
	if [ "$RO_MD5" != "$WRITE_MD5" ]; then
		echo "FAIL: md5 mismatch after remount (wrote=$WRITE_MD5 read=$RO_MD5, cycle $cycle)"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
	echo "  Verified: $RO_SIZE bytes, md5=$RO_MD5 after RO remount"

	# Remount RW for next cycle
	sudo umount "$MOUNT_POINT"
	if [ "$cycle" -lt "$CYCLES" ]; then
		sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
			|| { echo "FAIL: RW remount cycle $cycle"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	fi
done

echo "All $CYCLES extend+remount cycles passed"
echo "Final size: $((ORIG_SIZE + CYCLES * CHUNK)) ($CYCLES x $CHUNK appended to $ORIG_SIZE)"

# Final advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify after $CYCLES cycles"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_extent_persist_remount ($CYCLES cycles)"
exit $PASS
