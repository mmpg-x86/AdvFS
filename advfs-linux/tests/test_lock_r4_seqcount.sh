#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_lock_r4_seqcount.sh — R4: concurrent read + extend (seqcount stress)
# Phase 2 locking — exercises seqcount reader/writer race on extent map
# TDD: Written BEFORE write support exists. MUST fail now.
#
# R4: ai_extent_seq writer MUST hold alloc_lock. Readers are lockless.
# Scenario: one thread reads a file (lockless seqcount read of extent map),
# another thread extends it (writes to extent map under alloc_lock).
# If the seqcount protocol is wrong, the reader sees a torn extent map
# → KASAN hit, wrong data, or crash.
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

# Seed a file with some initial data
dd if=/dev/urandom of="$MOUNT_POINT/seqcount.dat" bs=4096 count=4 2>/dev/null

# Reader: repeatedly read the file (lockless seqcount path)
(
	for i in $(seq 1 200); do
		cat "$MOUNT_POINT/seqcount.dat" > /dev/null 2>&1 || true
	done
) &
PIDS="$PIDS $!"

# Writer: extend the file (seqcount write under alloc_lock)
(
	for i in $(seq 1 50); do
		dd if=/dev/urandom of="$MOUNT_POINT/seqcount.dat" bs=4096 count=1 \
			seek=$((4 + i)) conv=notrunc 2>/dev/null || true
	done
) &
PIDS="$PIDS $!"

wait; PIDS=""

# If seqcount was torn, KASAN would fire. Check.
sync; sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_lock_r4_seqcount"
exit $PASS
