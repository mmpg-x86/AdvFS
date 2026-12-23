#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_lockdep_sbm.sh — Verify sbm_lock(5) released before log_lock(4)
# Rapid extend: 200 appends, each triggers SBM alloc under FTX.
# LOCKDEP violation between sbm_lock and log_lock = FAIL.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Per review: use populated image so hello.txt exists for append
setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

for i in $(seq 1 200); do
    dd if=/dev/urandom bs=8192 count=1 2>/dev/null | \
        sudo dd of="$MOUNT_POINT/hello.txt" conv=notrunc oflag=append bs=8192 2>/dev/null
done
sync

sudo umount "$MOUNT_POINT" 2>/dev/null || true

# Specific check for lock ordering violations
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -iE 'possible.*circular.*locking|inconsistent.*lock.*state'; then
    echo "FAIL: LOCKDEP lock ordering violation"
    echo "$DMESG_NEW" | grep -iE 'possible|inconsistent' -B2 -A20 | head -80
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_lockdep_sbm — 200 allocs, zero LOCKDEP violations"
exit $PASS
