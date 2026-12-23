#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_enospc_consistency.sh — ENOSPC leaves fs consistent
# Per review: renamed from enospc_undo. The test validates FS consistency
# after ENOSPC, not FTX undo specifically (undo requires FTX-wrapped
# allocation, which is Phase 3.1e+ scope).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 8m no || exit $FAIL

FILL_I=0
while sudo touch "$MOUNT_POINT/fill_$FILL_I.txt" 2>/dev/null && \
      echo "fill-$FILL_I" | sudo tee "$MOUNT_POINT/fill_$FILL_I.txt" > /dev/null 2>&1; do
    FILL_I=$((FILL_I + 1))
    [ "$FILL_I" -lt 500 ] || break
done
echo "Filled after $FILL_I files"
sync

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after ENOSPC"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_enospc_consistency"
exit $PASS
