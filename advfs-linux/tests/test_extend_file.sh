#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_extend_file.sh — Write beyond file size (new extent alloc), verify df + content
# Phase 2 Step 2.2 — SBM allocation
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

FREE_BEFORE=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free blocks before extend: $FREE_BEFORE"

# Write 64K to a new file (forces extent allocation)
dd if=/dev/urandom of="$MOUNT_POINT/extended.dat" bs=65536 count=1 2>/dev/null \
	|| { echo "FAIL: extend write failed"; exit $FAIL; }

FREE_AFTER=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free blocks after extend: $FREE_AFTER"

[ "$FREE_AFTER" -lt "$FREE_BEFORE" ] \
	|| { echo "FAIL: free space didn't decrease ($FREE_BEFORE -> $FREE_AFTER)"; exit $FAIL; }

FSIZE=$(stat -c '%s' "$MOUNT_POINT/extended.dat")
[ "$FSIZE" -eq 65536 ] || { echo "FAIL: size $FSIZE != 65536"; exit $FAIL; }

EXT_MD5=$(md5sum "$MOUNT_POINT/extended.dat" | awk '{print $1}')
verify_after_remount "$LOOPDEV" "extended.dat" "$EXT_MD5" || exit $FAIL

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_extend_file"
exit $PASS
