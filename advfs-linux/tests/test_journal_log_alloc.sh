#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_journal_log_alloc.sh — Verify journal log pages allocated from SBM
# Phase 2.3b — journal allocation
# TDD: Fails until journal log allocation is implemented.
#
# After first RW mount: ~4MB less free (512 pages * 8K).
# Second RW mount: same free (no double-allocation).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

# Measure free space on fresh image (RO mount, no journal alloc)
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RO mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
FREE_FRESH=$(stat -f -c '%f' "$MOUNT_POINT" 2>/dev/null || echo "0")
sudo umount "$MOUNT_POINT"
echo "Free on fresh image (RO): $FREE_FRESH blocks"

# First RW mount — should allocate journal log pages (~512 pages = ~4MB)
echo "First RW mount (triggers journal log allocation)..."
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: first RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
FREE_AFTER_FIRST=$(stat -f -c '%f' "$MOUNT_POINT" 2>/dev/null || echo "0")
sudo umount "$MOUNT_POINT"
echo "Free after first RW mount: $FREE_AFTER_FIRST blocks"

# Should have consumed ~512 blocks (4MB at 8K block size)
# Allow some tolerance for other metadata
CONSUMED=$((FREE_FRESH - FREE_AFTER_FIRST))
echo "Blocks consumed by journal: $CONSUMED"

if [ "$CONSUMED" -lt 400 ]; then
	echo "FAIL: only $CONSUMED blocks consumed (expected ~512 for 4MB journal)"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
if [ "$CONSUMED" -gt 700 ]; then
	echo "FAIL: $CONSUMED blocks consumed (too many — double allocation?)"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Second RW mount — should NOT allocate again
echo "Second RW mount (should reuse existing log)..."
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: second RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
FREE_AFTER_SECOND=$(stat -f -c '%f' "$MOUNT_POINT" 2>/dev/null || echo "0")
sudo umount "$MOUNT_POINT"
echo "Free after second RW mount: $FREE_AFTER_SECOND blocks"

if [ "$FREE_AFTER_SECOND" -ne "$FREE_AFTER_FIRST" ]; then
	echo "FAIL: free space changed on second mount ($FREE_AFTER_FIRST -> $FREE_AFTER_SECOND)"
	echo "  Double-allocation bug?"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "No double-allocation (free space stable across mounts)"

# Verify advfsdb sees log extent in RBMT
echo "Checking RBMT for journal extent..."
DOMAIN_OUT=$("$ADVFSDB" "$TEST_IMG" domain 2>&1)
echo "$DOMAIN_OUT" | grep -iE "ftxLog|log|journal" || true

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_journal_log_alloc (consumed $CONSUMED blocks)"
exit $PASS
