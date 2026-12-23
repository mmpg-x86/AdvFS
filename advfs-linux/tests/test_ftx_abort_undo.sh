#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_abort_undo.sh — Direct ftx_fail / undo callback verification
# Phase 3.1d-f — FTX abort path
# TDD: Fails until FTX undo callbacks are wired up.
#
# Per review: the ENOSPC test exercises undo indirectly, but we need a
# direct abort test before Phase 3.2 (recovery engine) since undo
# callbacks must be verified working before recovery relies on them.
#
# Strategy: trigger a failed allocation mid-transaction by filling the
# SBM near capacity, then attempting an operation that requires multiple
# allocations (e.g., extend + mcell alloc). The first alloc succeeds,
# the second fails, triggering ftx_fail which must undo the first.
# After the failed operation, the FS must be consistent (no leaked blocks).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Small image — easier to fill near capacity
setup_rw_test "$TEST_IMG" 8m yes || exit $FAIL

# Record initial free space
FREE_INITIAL=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Initial free: $FREE_INITIAL blocks"

# Fill most of the disk (leave ~2-3 blocks free)
echo "Filling disk to near capacity..."
FILL_I=0
while [ "$FILL_I" -lt 100 ]; do
    if ! dd if=/dev/urandom of="$MOUNT_POINT/pad_$FILL_I.dat" bs=8192 count=1 2>/dev/null; then
        break
    fi
    FILL_I=$((FILL_I + 1))
done
sync

FREE_AFTER_FILL=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free after fill: $FREE_AFTER_FILL blocks ($FILL_I files created)"

# Now attempt an operation that should fail mid-transaction.
# Writing a large chunk when only a few blocks remain should trigger
# partial allocation → ftx_fail → undo.
echo "Attempting large write on near-full disk (should trigger ftx_fail)..."
WRITE_RESULT=0
dd if=/dev/urandom of="$MOUNT_POINT/trigger_abort.dat" bs=65536 count=1 \
    2>/dev/null || WRITE_RESULT=$?

if [ "$WRITE_RESULT" -ne 0 ]; then
    echo "Write failed (expected — near ENOSPC)"
else
    echo "Write succeeded (had enough space)"
fi

# Critical: no panic, no corruption
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|null.ptr|general.protection"; then
    echo "FAIL: kernel panic during ftx_fail/undo"
    exit $FAIL
fi

# After failed operation, free space should not have decreased permanently
# (undo should have returned any partially-allocated blocks)
sync
FREE_AFTER_ABORT=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free after abort: $FREE_AFTER_ABORT blocks"

if [ "$FREE_AFTER_ABORT" -lt "$FREE_AFTER_FILL" ]; then
    echo "FAIL: free space leaked after failed operation ($FREE_AFTER_FILL -> $FREE_AFTER_ABORT)"
    echo "  FTX undo may not have returned partially-allocated blocks"
    exit $FAIL
fi

# Existing files must still be readable
echo "Verifying existing files intact..."
for f in "$MOUNT_POINT"/pad_*.dat; do
    [ -f "$f" ] || continue
    md5sum "$f" > /dev/null 2>&1 \
        || { echo "FAIL: $f corrupted after abort"; exit $FAIL; }
done
echo "Existing files intact"

# advfsdb verify — the FS must be consistent
sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after ftx_fail/undo"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_abort_undo"
exit $PASS
