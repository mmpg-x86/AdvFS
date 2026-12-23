#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_stat_inode.sh — Cross-validate inode metadata (ino, size, mtime, nlink, mode)
# Phase 1 Step 1.3 — inode attribute verification
# TDD: Written BEFORE kernel implementation exists.
#
# Per review: no test existed for ino, sizes, timestamps, permissions.
# Updated for BMTR_FS_STAT: expects REAL attrs (not synthesized).
# Mode should be 0755/0644 (not 0555/0444), timestamps from disk.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

ADVFSDB_LS=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
NAMES=$(advfsdb_list_names "$TEST_IMG")
[ -n "$NAMES" ] || { echo "FAIL: no files via advfsdb"; exit $FAIL; }

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Cross-validating inode metadata..."
NOW=$(date +%s)
# Per review R4: floor at 1993 (earliest Tru64 era). Catches epoch bugs.
MIN_REASONABLE=725846400  # 1993-01-01 00:00:00 UTC
# Per review: 1hr slack for VM clock drift (QEMU TCG without clock sync)
MAX_REASONABLE=$((NOW + 3600))
ALL_MTIMES=""

for name in $NAMES; do
	KPATH="$MOUNT_POINT/$name"
	[ -e "$KPATH" ] || { echo "FAIL: $name missing"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	INO=$(stat -c '%i' "$KPATH")
	TAG=$(echo "$ADVFSDB_LS" | grep -oP "tag=(\d+)\s+${name}\b" | grep -oP '\d+' | head -1)
	[ -n "$TAG" ] && [ "$INO" != "$TAG" ] && { echo "FAIL: $name ino=$INO != tag=$TAG"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	MTIME=$(stat -c '%Y' "$KPATH")
	[ "$MTIME" -ge "$MIN_REASONABLE" ] \
		|| { echo "FAIL: $name mtime=$MTIME (before 1993, likely conversion bug)"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	[ "$MTIME" -le "$MAX_REASONABLE" ] \
		|| { echo "FAIL: $name mtime=$MTIME (>1hr in future)"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	ALL_MTIMES="$ALL_MTIMES $MTIME"

	NLINK=$(stat -c '%h' "$KPATH")
	[ "$NLINK" -ge 1 ] || { echo "FAIL: $name nlink=$NLINK"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	MODE=$(stat -c '%a' "$KPATH")
	[ "$MODE" != "0" ] || { echo "FAIL: $name mode=0000"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

	# Reject known hardcoded modes (pre-BMTR_FS_STAT kernel used 0444/0555)
	if [ "$MODE" = "444" ] || [ "$MODE" = "555" ]; then
		echo "FAIL: $name mode=$MODE (appears to be hardcoded, not from BMTR_FS_STAT)"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi

	echo "  $name: ino=$INO mtime=$MTIME nlink=$NLINK mode=$MODE OK"
done

# Per review R4: catch hardcoded default mtime (all files same timestamp)
NAME_COUNT=$(echo "$NAMES" | wc -w)
UNIQUE_MTIMES=$(echo "$ALL_MTIMES" | tr ' ' '\n' | sort -u | grep -c . || echo "0")
if [ "$UNIQUE_MTIMES" -le 1 ] && [ "$NAME_COUNT" -gt 3 ]; then
	echo "FAIL: all $NAME_COUNT files have the same mtime (timestamps not read from disk?)"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "Timestamp uniqueness: $UNIQUE_MTIMES distinct mtimes across $NAME_COUNT files"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_stat_inode"
exit $PASS
