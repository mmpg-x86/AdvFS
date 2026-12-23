#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_rename_overwrite.sh — Rename where dest exists + RENAME_EXCHANGE
# Phase 2 Step 2.4 — atomic rename overwrite and exchange
# TDD: Written BEFORE write support exists. MUST fail now.
#
# Per review: rename-overwrite must be atomic (unlink old + relink new in
# one FTX transaction). RENAME_EXCHANGE (swap two paths) is required for
# overlay2 containers. Both exercise the hardest FTX transaction path.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# --- Rename overwrite: dest already exists ---
echo "Testing rename-overwrite..."
echo "content-A" | sudo tee "$MOUNT_POINT/fileA.txt" > /dev/null
echo "content-B" | sudo tee "$MOUNT_POINT/fileB.txt" > /dev/null

INO_A=$(stat -c '%i' "$MOUNT_POINT/fileA.txt")
sudo mv "$MOUNT_POINT/fileA.txt" "$MOUNT_POINT/fileB.txt" \
	|| { echo "FAIL: rename-overwrite failed"; exit $FAIL; }

# fileA gone
[ ! -e "$MOUNT_POINT/fileA.txt" ] \
	|| { echo "FAIL: fileA still exists after rename-overwrite"; exit $FAIL; }

# fileB now has content-A (not content-B)
CONTENT=$(cat "$MOUNT_POINT/fileB.txt")
[ "$CONTENT" = "content-A" ] \
	|| { echo "FAIL: fileB has '$CONTENT' (expected content-A)"; exit $FAIL; }

# fileB should have fileA's inode
INO_B=$(stat -c '%i' "$MOUNT_POINT/fileB.txt")
[ "$INO_B" = "$INO_A" ] \
	|| { echo "FAIL: inode changed ($INO_A -> $INO_B) during rename-overwrite"; exit $FAIL; }
echo "  Rename-overwrite: OK (dest replaced atomically)"

# --- Rename overwrite: directory over directory ---
echo "Testing rename dir-over-dir..."
sudo mkdir "$MOUNT_POINT/dirA"
sudo touch "$MOUNT_POINT/dirA/inside.txt"
sudo mkdir "$MOUNT_POINT/dirB"
# dirB must be empty for rename to succeed
sudo mv "$MOUNT_POINT/dirA" "$MOUNT_POINT/dirB" \
	|| { echo "FAIL: dir rename-overwrite failed"; exit $FAIL; }
[ -f "$MOUNT_POINT/dirB/inside.txt" ] \
	|| { echo "FAIL: dirB doesn't contain inside.txt after dir rename-overwrite"; exit $FAIL; }
echo "  Dir rename-overwrite: OK"

# --- RENAME_EXCHANGE (renameat2 with RENAME_EXCHANGE flag) ---
echo "Testing RENAME_EXCHANGE..."
echo "exchange-X" | sudo tee "$MOUNT_POINT/exX.txt" > /dev/null
echo "exchange-Y" | sudo tee "$MOUNT_POINT/exY.txt" > /dev/null
INO_X=$(stat -c '%i' "$MOUNT_POINT/exX.txt")
INO_Y=$(stat -c '%i' "$MOUNT_POINT/exY.txt")

# renameat2 RENAME_EXCHANGE requires a C helper or python3
if command -v python3 >/dev/null; then
	python3 -c "
import os, ctypes, ctypes.util
RENAME_EXCHANGE = 2
libc = ctypes.CDLL(ctypes.util.find_library('c'), use_errno=True)
# renameat2(olddirfd, oldpath, newdirfd, newpath, flags)
ret = libc.syscall(316,  # __NR_renameat2 on x86_64
    -100, b'$MOUNT_POINT/exX.txt',
    -100, b'$MOUNT_POINT/exY.txt',
    RENAME_EXCHANGE)
if ret != 0:
    errno = ctypes.get_errno()
    raise OSError(errno, os.strerror(errno))
print('RENAME_EXCHANGE succeeded')
" 2>&1 || { echo "FAIL: RENAME_EXCHANGE failed"; exit $FAIL; }

	# After exchange: exX should have Y's content and vice versa
	CX=$(cat "$MOUNT_POINT/exX.txt")
	CY=$(cat "$MOUNT_POINT/exY.txt")
	[ "$CX" = "exchange-Y" ] || { echo "FAIL: exX='$CX' (expected exchange-Y)"; exit $FAIL; }
	[ "$CY" = "exchange-X" ] || { echo "FAIL: exY='$CY' (expected exchange-X)"; exit $FAIL; }

	# Inodes should have swapped
	INO_X2=$(stat -c '%i' "$MOUNT_POINT/exX.txt")
	INO_Y2=$(stat -c '%i' "$MOUNT_POINT/exY.txt")
	[ "$INO_X2" = "$INO_Y" ] || { echo "FAIL: exX inode not swapped"; exit $FAIL; }
	[ "$INO_Y2" = "$INO_X" ] || { echo "FAIL: exY inode not swapped"; exit $FAIL; }
	echo "  RENAME_EXCHANGE: OK (paths swapped atomically)"
else
	echo "  RENAME_EXCHANGE: SKIP (python3 required for renameat2 syscall)"
fi

# Verify persistence
sync; sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify after renames"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_rename_overwrite"
exit $PASS
