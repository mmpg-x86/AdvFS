#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_lockdep_concurrent_commits.sh — LOCKDEP clean under concurrent FTX
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# 4 parallel write streams
for stream in 1 2 3 4; do
    (
        for i in $(seq 1 100); do
            echo "s${stream}-$i" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null 2>&1
            sudo touch "$MOUNT_POINT/lock_${stream}_$i.txt" 2>/dev/null
            sudo rm -f "$MOUNT_POINT/lock_${stream}_$((i > 20 ? i-20 : 0)).txt" 2>/dev/null
        done
    ) &
done
wait
sync

sudo umount "$MOUNT_POINT"

DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE 'possible.*circular.*locking|inconsistent.*lock.*state'; then
    echo "FAIL: LOCKDEP violation under concurrent FTX"
    echo "$DMESG_NEW" | grep -iE 'possible|inconsistent' -B2 -A20 | head -80
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_lockdep_concurrent_commits — 4 streams, zero LOCKDEP"
exit $PASS
