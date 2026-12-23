#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_inode_invalid_tag.sh — Access invalid inode paths, verify -EIO/-ENOENT (not panic)
# Phase 1 Step 1.6 — robustness: invalid inode lookup
# TDD: Written BEFORE kernel implementation exists.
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

# --- Test 1: access a non-existent file (should get ENOENT) ---
echo "Testing access to non-existent file..."
if stat "$MOUNT_POINT/this_file_does_not_exist_$$" 2>/dev/null; then
	echo "FAIL: stat succeeded on non-existent file"
	exit $FAIL
fi
echo "  Non-existent file correctly returns error"

# --- Test 2: access a non-existent deeply nested path ---
echo "Testing deeply nested non-existent path..."
if stat "$MOUNT_POINT/a/b/c/d/e/f/g/h/does_not_exist" 2>/dev/null; then
	echo "FAIL: stat succeeded on deeply nested non-existent path"
	exit $FAIL
fi
echo "  Deeply nested non-existent path correctly returns error"

# --- Test 3: access a file with a very long name (NAME_MAX = 255) ---
echo "Testing access with NAME_MAX filename..."
LONGNAME=$(printf 'x%.0s' $(seq 1 255))  # 255 chars = NAME_MAX
if stat "$MOUNT_POINT/$LONGNAME" 2>/dev/null; then
	echo "FAIL: stat succeeded on 255-char non-existent name"
	exit $FAIL
fi
echo "  255-char filename correctly returns error"

# --- Test 3b: NAME_MAX+1 (256 chars) — VFS should return ENAMETOOLONG ---
# Per review: the VFS catches this before it reaches the filesystem.
echo "Testing access with NAME_MAX+1 filename..."
TOOLONG=$(printf 'x%.0s' $(seq 1 256))  # 256 chars > NAME_MAX
if stat "$MOUNT_POINT/$TOOLONG" 2>/dev/null; then
	echo "FAIL: stat succeeded on 256-char name (should get ENAMETOOLONG)"
	exit $FAIL
fi
echo "  256-char filename correctly rejected (ENAMETOOLONG)"

# --- Test 4: readdir on a regular file (should fail) ---
echo "Testing readdir on regular file..."
FIRST_FILE=$(ls "$MOUNT_POINT" | head -1)
if [ -n "$FIRST_FILE" ] && [ -f "$MOUNT_POINT/$FIRST_FILE" ]; then
	if ls "$MOUNT_POINT/$FIRST_FILE/" 2>/dev/null; then
		echo "FAIL: ls succeeded on regular file (should fail ENOTDIR)"
		exit $FAIL
	fi
	echo "  readdir on regular file correctly rejected"
fi

# --- Test 5: open a directory as a regular file ---
echo "Testing read on a directory..."
FIRST_DIR=$(find "$MOUNT_POINT" -mindepth 1 -maxdepth 1 -type d | head -1)
if [ -n "$FIRST_DIR" ]; then
	if cat "$FIRST_DIR" 2>/dev/null; then
		echo "FAIL: cat succeeded on directory"
		exit $FAIL
	fi
	echo "  cat on directory correctly rejected"
fi

# --- Critical: none of the above caused a panic ---
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|general.protection|null.ptr"; then
	echo "FAIL: kernel panic during invalid inode operations!"
	echo "$DMESG_NEW" | grep -iE "kernel.panic|Oops:|general.protection|null.ptr"
	exit $FAIL
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_inode_invalid_tag"
exit $PASS
