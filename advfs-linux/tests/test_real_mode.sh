#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_real_mode.sh — Verify real mode bits from BMTR_FS_STAT (not hardcoded)
# Phase 1 — BMTR_FS_STAT pipeline: mode/uid/gid from on-disk record
# TDD: Written BEFORE BMTR_FS_STAT support exists in kernel.
#
# Currently FAILS: kernel synthesizes mode=0555 for dirs, 0444 for files.
# After BMTR_FS_STAT is implemented, root dir should show S_IFDIR|0755,
# uid=0, gid=0 — matching what mkfs wrote.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# --- Root directory mode: must be S_IFDIR|0755 (not hardcoded 0555) ---
echo "Checking root directory mode..."
ROOT_MODE=$(stat -c '%a' "$MOUNT_POINT")
ROOT_TYPE=$(stat -c '%F' "$MOUNT_POINT")
echo "  Root: type='$ROOT_TYPE' mode=$ROOT_MODE"

if [ "$ROOT_TYPE" != "directory" ]; then
	echo "FAIL: root is not a directory (type='$ROOT_TYPE')"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# mkfs creates root dir with mode 0755
if [ "$ROOT_MODE" != "755" ]; then
	echo "FAIL: root mode=$ROOT_MODE, expected 755 (from BMTR_FS_STAT)"
	echo "  If mode is 555, the kernel is still using hardcoded attrs"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# --- Root directory uid/gid: must be 0/0 ---
ROOT_UID=$(stat -c '%u' "$MOUNT_POINT")
ROOT_GID=$(stat -c '%g' "$MOUNT_POINT")
echo "  Root: uid=$ROOT_UID gid=$ROOT_GID"

if [ "$ROOT_UID" != "0" ]; then
	echo "FAIL: root uid=$ROOT_UID, expected 0"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
if [ "$ROOT_GID" != "0" ]; then
	echo "FAIL: root gid=$ROOT_GID, expected 0"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# --- If populated, check file modes too ---
if [ -x "$ADVFSIMG_POPULATE" ]; then
	echo "Checking populated image files..."
	# Create a separate populated image
	POPIMG="/tmp/advfs-test-pop-$$.img"
	create_populated_image "$POPIMG" 64m || { rm -f "$POPIMG"; echo "WARN: populate failed"; }

	if [ -f "$POPIMG" ]; then
		sudo umount "$MOUNT_POINT"
		teardown_loop "$LOOPDEV"
		LOOPDEV=$(setup_loop "$POPIMG") || exit $FAIL
		sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
			|| { echo "FAIL: mount populated failed"; teardown_loop "$LOOPDEV"; rm -f "$POPIMG"; exit $FAIL; }

		# Files should have 0644 (not hardcoded 0444)
		for f in "$MOUNT_POINT"/*; do
			[ -f "$f" ] || continue
			FMODE=$(stat -c '%a' "$(readlink -f "$f")")
			FNAME=$(basename "$f")
			echo "  $FNAME: mode=$FMODE"
			if [ "$FMODE" = "444" ] || [ "$FMODE" = "0" ]; then
				echo "FAIL: $FNAME mode=$FMODE (hardcoded, not from BMTR_FS_STAT)"
				sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; rm -f "$POPIMG"; exit $FAIL
			fi
		done
		rm -f "$POPIMG"
	fi
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_real_mode"
exit $PASS
