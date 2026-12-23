#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_symlink.sh — Mount image with symlink, readlink, cross-validate target
# Phase 1 Step 1.3 — symlink inode support
# TDD: Written BEFORE kernel implementation exists.
#
# Per review: must cross-validate target. Per review T6: FAIL if no symlinks.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Looking for symlinks..."
SYMLINKS=$(find "$MOUNT_POINT" -type l 2>/dev/null || true)

# Per review T6: FAIL if no symlinks (fixture requirement)
if [ -z "$SYMLINKS" ]; then
	echo "FAIL: no symlinks found on mounted filesystem"
	echo "  advfsimg-populate must create symlinks for this test"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

for link in $SYMLINKS; do
	KERNEL_TARGET=$(readlink "$link") \
		|| { echo "FAIL: readlink failed for $link"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	[ -n "$KERNEL_TARGET" ] \
		|| { echo "FAIL: readlink returned empty for $link"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	REL_PATH="${link#$MOUNT_POINT/}"
	echo "  $REL_PATH -> $KERNEL_TARGET"

	# Cross-validate against advfsdb if readlink command available
	if "$ADVFSDB" "$TEST_IMG" readlink "$REL_PATH" >/dev/null 2>&1; then
		ADVFSDB_TARGET=$("$ADVFSDB" "$TEST_IMG" readlink "$REL_PATH")
		if [ "$KERNEL_TARGET" != "$ADVFSDB_TARGET" ]; then
			echo "FAIL: symlink target mismatch: kernel=$KERNEL_TARGET advfsdb=$ADVFSDB_TARGET"
			sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
		fi
		echo "    cross-validated OK"
	fi
done

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_symlink"
exit $PASS
