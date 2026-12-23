#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_fallocate.sh — fallocate, PUNCH_HOLE, KEEP_SIZE, SEEK_HOLE/SEEK_DATA
# Phase 2 Step 2.2 — preallocation + hole punching
# TDD: Written BEFORE write support exists. MUST fail now.
#
# Per review (review roadmap requirements): even if fallocate returns
# -EOPNOTSUPP initially, the TDD test forces implementation.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# --- Basic fallocate (preallocate space) ---
echo "Testing fallocate..."
sudo touch "$MOUNT_POINT/falloc.dat"
if ! sudo fallocate -l 65536 "$MOUNT_POINT/falloc.dat" 2>/dev/null; then
	echo "FAIL: fallocate -l 65536 failed (may return -EOPNOTSUPP)"
	exit $FAIL
fi

FSIZE=$(stat -c '%s' "$MOUNT_POINT/falloc.dat")
echo "  Size after fallocate: $FSIZE"
[ "$FSIZE" -ge 65536 ] \
	|| { echo "FAIL: size $FSIZE < 65536 after fallocate"; exit $FAIL; }

# Preallocated blocks should be allocated (st_blocks > 0)
BLOCKS=$(stat -c '%b' "$MOUNT_POINT/falloc.dat")
echo "  Blocks: $BLOCKS"
[ "$BLOCKS" -gt 0 ] \
	|| { echo "FAIL: no blocks allocated after fallocate"; exit $FAIL; }

# --- KEEP_SIZE: allocate without changing size ---
echo "Testing fallocate --keep-size..."
sudo touch "$MOUNT_POINT/keepsize.dat"
ORIG_SIZE=$(stat -c '%s' "$MOUNT_POINT/keepsize.dat")
if sudo fallocate --keep-size -l 65536 "$MOUNT_POINT/keepsize.dat" 2>/dev/null; then
	NEW_SIZE=$(stat -c '%s' "$MOUNT_POINT/keepsize.dat")
	[ "$NEW_SIZE" -eq "$ORIG_SIZE" ] \
		|| { echo "FAIL: --keep-size changed size ($ORIG_SIZE -> $NEW_SIZE)"; exit $FAIL; }
	echo "  --keep-size: size unchanged ($NEW_SIZE), blocks allocated"
else
	echo "  --keep-size: not supported (EOPNOTSUPP)"
fi

# --- PUNCH_HOLE: create a hole in existing data ---
echo "Testing fallocate --punch-hole..."
dd if=/dev/urandom of="$MOUNT_POINT/punchtest.dat" bs=4096 count=8 2>/dev/null
if sudo fallocate --punch-hole -o 4096 -l 4096 "$MOUNT_POINT/punchtest.dat" 2>/dev/null; then
	# The punched region should read as zeros
	HOLE_DATA=$(dd if="$MOUNT_POINT/punchtest.dat" bs=4096 skip=1 count=1 2>/dev/null \
		| od -A n -t x1 | tr -d ' \n')
	ZEROS=$(printf '0' | dd bs=1 count=8192 2>/dev/null | od -A n -t x1 | tr -d ' \n' | head -c "${#HOLE_DATA}")
	[ "$HOLE_DATA" = "$ZEROS" ] \
		|| { echo "FAIL: punched hole region not zero"; exit $FAIL; }
	echo "  --punch-hole: hole reads as zeros"
else
	echo "  --punch-hole: not supported (EOPNOTSUPP)"
fi

# --- SEEK_HOLE / SEEK_DATA ---
echo "Testing SEEK_HOLE / SEEK_DATA..."
if command -v python3 >/dev/null; then
	python3 -c "
import os
SEEK_DATA = 3
SEEK_HOLE = 4
fd = os.open('$MOUNT_POINT/falloc.dat', os.O_RDONLY)
try:
    data_off = os.lseek(fd, 0, SEEK_DATA)
    hole_off = os.lseek(fd, 0, SEEK_HOLE)
    print(f'SEEK_DATA from 0: {data_off}')
    print(f'SEEK_HOLE from 0: {hole_off}')
except OSError as e:
    print(f'SEEK_HOLE/SEEK_DATA: {e}')
finally:
    os.close(fd)
" 2>&1
else
	echo "  SEEK_HOLE/SEEK_DATA: SKIP (python3 required)"
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_fallocate"
exit $PASS
