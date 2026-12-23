#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_file_type_from_attr.sh — Verify file type comes from BMTR_FS_STAT mode bits
# Phase 1 — BMTR_FS_STAT pipeline: type detection from on-disk record
# TDD: Written BEFORE BMTR_FS_STAT support exists in kernel.
#
# Currently FAILS: kernel probes data content to guess file type.
# After BMTR_FS_STAT, type bits in st_mode determine S_IFDIR/S_IFREG/S_IFLNK.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

# Get type info from advfsdb for cross-validation
echo "Getting advfsdb listing..."
ADVFSDB_LS=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
echo "$ADVFSDB_LS"

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# --- Verify root directory shows S_IFDIR ---
echo "Checking file types..."
ROOT_TYPEFLAG=$(stat -c '%F' "$MOUNT_POINT")
echo "  /: type='$ROOT_TYPEFLAG'"
if [ "$ROOT_TYPEFLAG" != "directory" ]; then
	echo "FAIL: root not detected as directory (got '$ROOT_TYPEFLAG')"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# --- Verify regular files show S_IFREG ---
FILE_CHECKED=0
while read -r f; do
	[ -e "$f" ] || continue
	FNAME=$(basename "$f")
	FTYPE=$(stat -c '%F' "$f")
	FMODE_RAW=$(stat -c '%f' "$f")  # hex mode including type bits
	echo "  $FNAME: type='$FTYPE' raw_mode=0x$FMODE_RAW"

	if [ "$FTYPE" = "regular file" ] || [ "$FTYPE" = "regular empty file" ]; then
		# Verify S_IFREG bit (0x8000) is set in raw mode
		RAW_DEC=$((16#$FMODE_RAW))
		TYPE_BITS=$((RAW_DEC & 0xF000))
		if [ "$TYPE_BITS" -ne $((0x8000)) ]; then
			echo "FAIL: $FNAME type bits 0x$(printf '%x' $TYPE_BITS) != 0x8000 (S_IFREG)"
			sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
		fi
		FILE_CHECKED=$((FILE_CHECKED + 1))
	fi
done < <(find "$MOUNT_POINT" -maxdepth 1 -not -path "$MOUNT_POINT" 2>/dev/null)

echo "  Verified $FILE_CHECKED regular files have S_IFREG type bits"

# --- Verify directories show S_IFDIR ---
while read -r d; do
	[ -d "$d" ] || continue
	[ "$d" = "$MOUNT_POINT" ] && continue
	DNAME=$(basename "$d")
	DTYPE=$(stat -c '%F' "$d")
	echo "  $DNAME: type='$DTYPE'"
	if [ "$DTYPE" != "directory" ]; then
		echo "FAIL: $DNAME should be directory, got '$DTYPE'"
		sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
	fi
done < <(find "$MOUNT_POINT" -maxdepth 1 -type d -not -path "$MOUNT_POINT" 2>/dev/null)

# --- Verify symlinks show S_IFLNK (if any exist) ---
SYMLINKS=$(find "$MOUNT_POINT" -type l 2>/dev/null || true)
if [ -n "$SYMLINKS" ]; then
	while read -r link; do
		LNAME=$(basename "$link")
		LTYPE=$(stat -c '%F' "$link")
		echo "  $LNAME: type='$LTYPE'"
		if [ "$LTYPE" != "symbolic link" ]; then
			echo "FAIL: $LNAME should be symlink, got '$LTYPE'"
			sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
		fi
	done <<< "$SYMLINKS"
	echo "  Symlinks verified"
else
	echo "  No symlinks on image (OK)"
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_file_type_from_attr"
exit $PASS
