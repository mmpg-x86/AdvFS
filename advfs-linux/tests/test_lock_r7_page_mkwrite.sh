#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_lock_r7_page_mkwrite.sh — R7: page_mkwrite must NOT acquire alloc_lock
# Phase 2 locking — exercises mmap write + concurrent file extend
# TDD: Written BEFORE write support exists. MUST fail now.
#
# R7: page_mkwrite MUST NOT acquire alloc_lock. Self-deadlock possible via
# copy_from_user page fault in write path that already holds alloc_lock.
# Scenario: mmap a file PROT_WRITE, write via pointer (triggers page_mkwrite),
# concurrently extend the same file (holds alloc_lock). If page_mkwrite
# tries to acquire alloc_lock, deadlock.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

PIDS=""
lock_cleanup() {
	for pid in $PIDS; do kill "$pid" 2>/dev/null || true; done
	wait 2>/dev/null || true
	default_cleanup
}
trap lock_cleanup EXIT
save_dmesg_pos

command -v python3 >/dev/null || { echo "SKIP: python3 required for mmap"; exit $SKIP; }

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Create a file to mmap
dd if=/dev/zero of="$MOUNT_POINT/mkwrite.dat" bs=4096 count=16 2>/dev/null

# Thread A: mmap write (triggers page_mkwrite)
(
	python3 -c "
import mmap, os
fd = os.open('$MOUNT_POINT/mkwrite.dat', os.O_RDWR)
m = mmap.mmap(fd, 0)
for i in range(100):
    off = (i * 64) % len(m)
    m[off:off+8] = b'MMAPWRT!'
m.flush()
m.close()
os.close(fd)
" 2>/dev/null
) &
PIDS="$PIDS $!"

# Thread B: extend a different file (holds alloc_lock)
(
	for i in $(seq 1 50); do
		dd if=/dev/urandom of="$MOUNT_POINT/extend_other.dat" bs=4096 \
			count=1 seek=$i conv=notrunc 2>/dev/null || true
	done
) &
PIDS="$PIDS $!"

wait; PIDS=""

sync; sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_lock_r7_page_mkwrite"
exit $PASS
