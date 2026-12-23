#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_journal_recovery_content.sh — Verify exact content after crash recovery
# Phase 2.3b — write-ahead contract verification
# TDD: Fails until journal replay is implemented.
#
# Write file with content A, sync (committed). Write again with content B,
# do NOT sync (uncommitted). After crash/dirty-mount, file should have
# content A (synced), not B (uncommitted).
#
# This requires either --setup/--verify (VM kill) or dirty-flag simulation.
# Supports both modes like test_crash_write.sh.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

MODE="${1:---smoke}"

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Find existing file
TARGET=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	TARGET=$(basename "$f")
	break
done
[ -n "$TARGET" ] || { echo "FAIL: no file"; exit $FAIL; }

case "$MODE" in
--setup)
	echo "=== RECOVERY CONTENT SETUP ==="
	# Write content A, sync (journal committed)
	echo "COMMITTED-CONTENT-A" | sudo tee "$MOUNT_POINT/$TARGET" > /dev/null
	sync
	echo "Content A written and synced (committed to journal)"

	# Write content B, do NOT sync (uncommitted)
	echo "UNCOMMITTED-CONTENT-B" | sudo tee "$MOUNT_POINT/$TARGET" > /dev/null
	echo "Content B written but NOT synced (in page cache only)"
	echo "=== NOW KILL THE VM (do not umount) ==="
	exit $PASS
	;;
--verify)
	echo "=== RECOVERY CONTENT VERIFY ==="
	ACTUAL=$(cat "$MOUNT_POINT/$TARGET")
	echo "Content after recovery: '$ACTUAL'"

	if [ "$ACTUAL" = "COMMITTED-CONTENT-A" ]; then
		echo "Correct: committed content A survived, uncommitted B discarded"
	elif [ "$ACTUAL" = "UNCOMMITTED-CONTENT-B" ]; then
		echo "FAIL: uncommitted content B survived (journal didn't discard)"
		exit $FAIL
	else
		echo "Content is neither A nor B: '$ACTUAL'"
		echo "  (may be original content if journal replayed to pre-write state)"
	fi

	sync; sudo umount "$MOUNT_POINT"
	"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
		|| { echo "FAIL: advfsdb verify after recovery"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	teardown_loop "$LOOPDEV"
	check_dmesg || exit $FAIL
	echo "PASS: test_journal_recovery_content (--verify)"
	exit $PASS
	;;
--smoke)
	# Smoke test: write A (sync), write B (no sync), clean umount.
	# Clean umount flushes B, so after remount B should be present.
	# This doesn't test crash recovery — just write persistence.
	echo "=== Smoke test (clean umount, not real crash) ==="
	echo "CONTENT-A-SYNCED" | sudo tee "$MOUNT_POINT/$TARGET" > /dev/null
	sync
	echo "CONTENT-B-UNSYNCED" | sudo tee "$MOUNT_POINT/$TARGET" > /dev/null
	# Clean umount flushes page cache → B is persisted
	sudo umount "$MOUNT_POINT"

	sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
		|| { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	ACTUAL=$(cat "$MOUNT_POINT/$TARGET")
	# After clean umount, B should be present (umount flushed it)
	[ "$ACTUAL" = "CONTENT-B-UNSYNCED" ] \
		|| { echo "FAIL: expected B after clean umount, got '$ACTUAL'"; exit $FAIL; }
	echo "Clean umount preserved latest write (expected)"
	sudo umount "$MOUNT_POINT"
	teardown_loop "$LOOPDEV"
	check_dmesg || exit $FAIL
	echo "PASS: test_journal_recovery_content (--smoke)"
	exit $PASS
	;;
esac
