#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_concurrent_write.sh — Parallel writers for LOCKDEP coverage
# Phase 2 — concurrent write stress
# TDD: Written BEFORE write support exists. MUST fail now.
#
# Per review: Phase 1 has concurrent reads. Phase 2 needs concurrent writes
# to exercise alloc_lock serialization, seqcount reader/writer races, and
# lock_rename for cross-directory operations.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

PIDS=""
concurrent_write_cleanup() {
	for pid in $PIDS; do
		kill "$pid" 2>/dev/null || true
	done
	wait 2>/dev/null || true
	default_cleanup
}
trap concurrent_write_cleanup EXIT
save_dmesg_pos

WRITERS=4
ITERATIONS=50

setup_rw_test "$TEST_IMG" 256m no || exit $FAIL

echo "Launching $WRITERS parallel writers ($ITERATIONS iterations)..."
for w in $(seq 1 $WRITERS); do
	(
		for j in $(seq 1 $ITERATIONS); do
			# Create + write
			echo "thread-$w-iter-$j" > "$MOUNT_POINT/file_${w}_${j}.txt" 2>/dev/null || true
			# Mkdir
			mkdir -p "$MOUNT_POINT/dir_${w}_${j}" 2>/dev/null || true
			# Remove previous iteration's file
			rm -f "$MOUNT_POINT/file_${w}_$((j - 1)).txt" 2>/dev/null || true
			# Rename current dir
			[ -d "$MOUNT_POINT/dir_${w}_${j}" ] && \
				mv "$MOUNT_POINT/dir_${w}_${j}" "$MOUNT_POINT/renamed_${w}_${j}" 2>/dev/null || true
		done
	) &
	PIDS="$PIDS $!"
done

echo "Waiting for writers..."
WFAIL=0
for pid in $PIDS; do
	wait "$pid" || WFAIL=1
done
PIDS=""
# Writer failures are expected during concurrent ops (some renames/deletes
# may race). We care about kernel stability, not individual op success.
echo "Writers completed (wfail=$WFAIL)"

# The filesystem must still be usable
echo "Verifying filesystem usable after concurrent writes..."
ls "$MOUNT_POINT" > /dev/null \
	|| { echo "FAIL: ls failed after concurrent writes"; exit $FAIL; }
echo "post-stress" | sudo tee "$MOUNT_POINT/post_stress.txt" > /dev/null \
	|| { echo "FAIL: write failed after concurrent stress"; exit $FAIL; }

# advfsdb verify after clean umount
sync
sudo umount "$MOUNT_POINT" \
	|| { echo "FAIL: umount after concurrent writes"; exit $FAIL; }
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify after concurrent writes"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"

# LOCKDEP is the primary target
check_dmesg || exit $FAIL
check_kmemleak || exit $FAIL
echo "PASS: test_concurrent_write ($WRITERS writers x $ITERATIONS iterations)"
exit $PASS
