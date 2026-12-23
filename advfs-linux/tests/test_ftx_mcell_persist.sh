#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_mcell_persist.sh — mcell alloc via FTX persists across remount
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

sudo touch "$MOUNT_POINT/ftx_mcell_test.txt" 2>/dev/null \
    || { echo "FAIL: touch failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "mcell-via-ftx" | sudo tee "$MOUNT_POINT/ftx_mcell_test.txt" > /dev/null
sync

ORIG_MD5=$(md5sum "$MOUNT_POINT/ftx_mcell_test.txt" | awk '{print $1}')

verify_after_remount "$LOOPDEV" "ftx_mcell_test.txt" "$ORIG_MD5" \
    || { teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_mcell_persist"
exit $PASS
