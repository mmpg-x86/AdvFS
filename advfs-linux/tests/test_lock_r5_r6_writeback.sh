#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_lock_r5_r6_writeback.sh — R5+R6: iomap_begin under i_rwsem + writeback without it
# Phase 2 locking — exercises write + concurrent writeback ordering
# TDD: Written BEFORE write support exists. MUST fail now.
#
# R5: iomap_begin runs under i_rwsem, may acquire alloc_lock inside.
# R6: writeback (iomap_writepages) runs WITHOUT i_rwsem, holds only folio lock.
# Scenario: one thread does buffered writes (holds i_rwsem → iomap_begin →
# alloc_lock), kernel writeback runs concurrently (folio lock only).
# If writeback acquires alloc_lock or i_rwsem, LOCKDEP fires.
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

# Writer: generate lots of dirty pages (triggers writeback)
(
	for i in $(seq 1 50); do
		dd if=/dev/urandom of="$MOUNT_POINT/writeback_$((i % 5)).dat" \
			bs=65536 count=1 conv=notrunc 2>/dev/null || true
	done
) &
PIDS="$PIDS $!"

# Force writeback concurrently
(
	for i in $(seq 1 20); do
		sync 2>/dev/null
		echo 1 | sudo tee /proc/sys/vm/drop_caches > /dev/null 2>&1 || true
		sleep 0.1
	done
) &
PIDS="$PIDS $!"

# Reader: concurrent reads during writeback (exercises folio lock contention)
(
	for i in $(seq 1 100); do
		cat "$MOUNT_POINT"/writeback_*.dat > /dev/null 2>&1 || true
	done
) &
PIDS="$PIDS $!"

wait; PIDS=""

sync; sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 || { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_lock_r5_r6_writeback"
exit $PASS
