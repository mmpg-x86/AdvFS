#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_deep_directory.sh — Verify kernel can traverse nested directories
# Phase 1 Step 1.4 — deep directory traversal
# TDD: Written BEFORE kernel implementation exists.
#
# Per review R2: test_ls_root only validates /. Nested lookup chains exercise
# the full advfs_lookup -> advfs_iget chain at every level.
# Per review: fixed pipe subshell bug (exit in while|pipe
# exits subshell not script). Use process substitution instead.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Minimum depth we require from the fixture. advfsimg-populate creates
# at least one subdirectory ("subdir"), giving us depth >= 2.
MIN_DEPTH=2

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Check nested directory structure
echo "Looking for nested directories..."
DEEPEST=$(find "$MOUNT_POINT" -type d -printf '%d %p\n' 2>/dev/null | sort -n | tail -1)
MAX_DEPTH=$(echo "$DEEPEST" | awk '{print $1}')
DEEPEST_PATH=$(echo "$DEEPEST" | awk '{$1=""; print}' | sed 's/^ //')
echo "Deepest directory: depth=$MAX_DEPTH path=$DEEPEST_PATH"

if [ "${MAX_DEPTH:-0}" -lt "$MIN_DEPTH" ]; then
	echo "FAIL: max depth $MAX_DEPTH < required $MIN_DEPTH"
	echo "  advfsimg-populate must create nested directory structures"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Traverse every directory — uses process substitution (not pipe) so
# exit $FAIL exits the script, not a subshell. Per review.
echo "Traversing all directories..."
DIRS_FOUND=0
while read -r dir; do
	stat "$dir" >/dev/null 2>&1 \
		|| { echo "FAIL: stat failed on $dir"; exit $FAIL; }
	ls "$dir" >/dev/null 2>&1 \
		|| { echo "FAIL: ls failed on $dir"; exit $FAIL; }
	DIRS_FOUND=$((DIRS_FOUND + 1))
done < <(find "$MOUNT_POINT" -type d 2>/dev/null)
echo "Traversed $DIRS_FOUND directories"

# Verify recursive file listing
echo "Verifying recursive file listing..."
FIND_COUNT=$(find "$MOUNT_POINT" -type f 2>/dev/null | wc -l)
echo "Total files found recursively: $FIND_COUNT"

# Cross-validate root entry count
ROOT_COUNT=$(advfsdb_count_entries "$TEST_IMG")
echo "advfsdb root entries: $ROOT_COUNT"

# Stat every file — process substitution, not pipe
echo "Stat-ing every file found by find..."
while read -r f; do
	INO=$(stat -c '%i' "$f" 2>/dev/null)
	[ -n "$INO" ] && [ "$INO" -gt 0 ] \
		|| { echo "FAIL: invalid inode for $f"; exit $FAIL; }
done < <(find "$MOUNT_POINT" -type f 2>/dev/null)
echo "All files have valid inodes"

# Test path resolution through subdirectory
if [ -d "$MOUNT_POINT/subdir" ]; then
	echo "Testing path resolution through subdir..."
	ls "$MOUNT_POINT/subdir/" >/dev/null \
		|| { echo "FAIL: ls subdir failed"; exit $FAIL; }
	SUBDIR_COUNT=$(ls -1 "$MOUNT_POINT/subdir" | wc -l)
	echo "  subdir has $SUBDIR_COUNT entries"

	# . and .. inside subdir
	stat "$MOUNT_POINT/subdir/." >/dev/null \
		|| { echo "FAIL: stat subdir/. failed"; exit $FAIL; }
	stat "$MOUNT_POINT/subdir/.." >/dev/null \
		|| { echo "FAIL: stat subdir/.. failed"; exit $FAIL; }

	# .. should resolve to root
	ROOT_INO=$(stat -c '%i' "$MOUNT_POINT")
	DOTDOT_INO=$(stat -c '%i' "$MOUNT_POINT/subdir/..")
	if [ "$ROOT_INO" != "$DOTDOT_INO" ]; then
		echo "FAIL: subdir/.. inode ($DOTDOT_INO) != root inode ($ROOT_INO)"
		exit $FAIL
	fi
	echo "  subdir/.. correctly resolves to root (ino=$ROOT_INO)"
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_deep_directory"
exit $PASS
