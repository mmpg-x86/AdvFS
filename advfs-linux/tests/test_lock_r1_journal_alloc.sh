#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_lock_r1_journal_alloc.sh — R1: journal_lock before alloc_lock
# Phase 2 locking — exercises journal reservation + allocation ordering
# TDD: Written BEFORE write support exists. MUST fail now.
#
# R1: Never acquire journal_lock while holding alloc_lock.
# Scenario: create a file (needs journal + tag allocation concurrently
# with another thread extending a file (needs journal + SBM allocation).
# If R1 is violated, LOCKDEP reports a lock ordering inversion.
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

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Thread A: rapid file creation (journal_lock → alloc_lock for tag alloc)
(
	for i in $(seq 1 100); do
		echo "data-$i" > "$MOUNT_POINT/create_$i.txt" 2>/dev/null || true
	done
) &
PIDS="$PIDS $!"

# Thread B: extending a file (journal_lock → alloc_lock for SBM alloc)
(
	for i in $(seq 1 100); do
		dd if=/dev/urandom of="$MOUNT_POINT/extend.dat" bs=4096 count=1 \
			seek=$i conv=notrunc 2>/dev/null || true
	done
) &
PIDS="$PIDS $!"

wait; PIDS=""

sync; sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 || { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_lock_r1_journal_alloc"
exit $PASS
