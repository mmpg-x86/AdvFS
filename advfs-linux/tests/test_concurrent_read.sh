#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_concurrent_read.sh — Parallel readers for LOCKDEP coverage
# Phase 1 Step 1.6 — concurrency testing
# TDD: Written BEFORE kernel implementation exists.
#
# Per review M5 / review m4: exercise iget5_locked, read_folio, readdir races.
# Per review N3: kill background processes in cleanup to avoid stuck umount.
# Per review R2: post-concurrent content verification.
# Per review R6: removed redundant LOCKDEP grep (check_dmesg covers it).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

PIDS=""

# Per review N3: kill background readers in cleanup to prevent stuck umount
concurrent_cleanup() {
	for pid in $PIDS; do
		kill "$pid" 2>/dev/null || true
	done
	wait 2>/dev/null || true
	default_cleanup
}

trap concurrent_cleanup EXIT
save_dmesg_pos

READERS=4
ITERATIONS=50

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "Launching $READERS parallel readers ($ITERATIONS iterations)..."
for r in $(seq 1 $READERS); do
	(
		for j in $(seq 1 $ITERATIONS); do
			ls "$MOUNT_POINT" >/dev/null 2>&1
			cat "$MOUNT_POINT"/* >/dev/null 2>&1 || true
			find "$MOUNT_POINT" -exec stat {} + >/dev/null 2>&1
		done
	) &
	PIDS="$PIDS $!"
done

echo "Waiting..."
RFAIL=0
for pid in $PIDS; do
	wait "$pid" || RFAIL=1
done
PIDS=""  # Clear so cleanup doesn't try to kill finished processes
[ "$RFAIL" -eq 0 ] || { echo "FAIL: reader process failed"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

echo "All readers completed"

# Per review R2: verify content not corrupted by concurrent access
echo "Post-concurrency content verification..."
NAMES=$(advfsdb_list_names "$TEST_IMG")
for name in $NAMES; do
	[ -f "$MOUNT_POINT/$name" ] || continue
	KERNEL_MD5=$(md5sum "$MOUNT_POINT/$name" | awk '{print $1}')
	if "$ADVFSDB" "$TEST_IMG" cat "$name" >/dev/null 2>&1; then
		ADVFSDB_MD5=$("$ADVFSDB" "$TEST_IMG" cat "$name" | md5sum | awk '{print $1}')
		if [ "$KERNEL_MD5" != "$ADVFSDB_MD5" ]; then
			echo "FAIL: $name corrupted after concurrent reads"
			echo "  kernel=$KERNEL_MD5 advfsdb=$ADVFSDB_MD5"
			sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
		fi
	fi
done
echo "Content integrity verified"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"

# check_dmesg covers LOCKDEP via SANITIZER_PATTERN (per review R6)
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_read ($READERS x $ITERATIONS)"
exit $PASS
