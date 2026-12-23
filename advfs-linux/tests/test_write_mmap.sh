#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_write_mmap.sh — mmap PROT_WRITE, write via pointer, msync, verify persist
# Phase 2 Step 2.1 — iomap write (mmap path)
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

command -v python3 >/dev/null || { echo "SKIP: python3 required for mmap test"; exit $SKIP; }

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Create a file to mmap
dd if=/dev/zero of="$MOUNT_POINT/mmap_test.dat" bs=4096 count=2 2>/dev/null \
	|| { echo "FAIL: create mmap target failed"; exit $FAIL; }

# Write via mmap using python3
echo "Writing via mmap..."
python3 -c "
import mmap, os, hashlib

fd = os.open('$MOUNT_POINT/mmap_test.dat', os.O_RDWR)
m = mmap.mmap(fd, 0)
data = b'MMAP-WRITE-TEST-DATA-' * 100  # ~2100 bytes
m[:len(data)] = data
m.flush()
m.close()
os.close(fd)

# Compute expected md5 of the full file (data + trailing zeros)
fd2 = os.open('$MOUNT_POINT/mmap_test.dat', os.O_RDONLY)
content = os.read(fd2, 8192)
os.close(fd2)
print(hashlib.md5(content).hexdigest())
" > /tmp/advfs-mmap-md5-$$.txt 2>&1 \
	|| { echo "FAIL: mmap write failed"; exit $FAIL; }

EXPECTED_MD5=$(cat /tmp/advfs-mmap-md5-$$.txt)
rm -f /tmp/advfs-mmap-md5-$$.txt
echo "mmap write md5: $EXPECTED_MD5"

verify_after_remount "$LOOPDEV" "mmap_test.dat" "$EXPECTED_MD5" || exit $FAIL

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_write_mmap"
exit $PASS
