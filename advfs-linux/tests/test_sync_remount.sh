#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_sync_remount.sh — Overwrite existing files, sync, remount RO, verify
# Phase 2 Step 2.5 — sync + data persistence
# TDD: Fails until write + sync support exists.
#
# Fixed: uses populated image and overwrites existing files instead of
# creating new ones (file creation is Phase 2.3c).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Use populated image with existing files
setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

# Collect existing file names
NAMES=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	NAMES="$NAMES $(basename "$f")"
done

FILE_COUNT=$(echo "$NAMES" | wc -w)
[ "$FILE_COUNT" -gt 0 ] || { echo "FAIL: no files on populated image"; exit $FAIL; }
echo "Found $FILE_COUNT existing files to overwrite"

# Overwrite each with deterministic content, record md5
declare -A MD5S
for name in $NAMES; do
	CONTENT="sync-test-$$-$name-$(date +%N)"
	echo "$CONTENT" | sudo tee "$MOUNT_POINT/$name" > /dev/null \
		|| { echo "FAIL: overwrite $name failed"; exit $FAIL; }
	MD5S[$name]=$(md5sum "$MOUNT_POINT/$name" | awk '{print $1}')
done

sync || { echo "FAIL: sync returned error"; exit $FAIL; }

# Remount RO and verify all files have the new content
sudo umount "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RO remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

VERIFIED=0
for name in $NAMES; do
	[ -f "$MOUNT_POINT/$name" ] || { echo "FAIL: $name missing"; exit $FAIL; }
	ACTUAL=$(md5sum "$MOUNT_POINT/$name" | awk '{print $1}')
	[ "$ACTUAL" = "${MD5S[$name]}" ] \
		|| { echo "FAIL: $name md5 mismatch (write not persisted)"; exit $FAIL; }
	VERIFIED=$((VERIFIED + 1))
done
echo "Verified $VERIFIED/$FILE_COUNT files after sync + remount"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_sync_remount ($VERIFIED files)"
exit $PASS
