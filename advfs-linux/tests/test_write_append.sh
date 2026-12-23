#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_write_append.sh — Append to existing file, verify growth + content
# Phase 2 Step 2.1 — iomap write (append path)
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

[ -f "$MOUNT_POINT/hello.txt" ] || { echo "FAIL: hello.txt missing"; exit $FAIL; }

ORIG_SIZE=$(stat -c '%s' "$MOUNT_POINT/hello.txt")
ORIG_CONTENT=$(cat "$MOUNT_POINT/hello.txt")

APPENDED="APPEND-$$"
echo "$APPENDED" | sudo tee -a "$MOUNT_POINT/hello.txt" > /dev/null \
	|| { echo "FAIL: append failed"; exit $FAIL; }

NEW_SIZE=$(stat -c '%s' "$MOUNT_POINT/hello.txt")
[ "$NEW_SIZE" -gt "$ORIG_SIZE" ] \
	|| { echo "FAIL: size didn't grow ($ORIG_SIZE -> $NEW_SIZE)"; exit $FAIL; }

AFTER=$(cat "$MOUNT_POINT/hello.txt")
echo "$AFTER" | head -1 | grep -qF "$ORIG_CONTENT" \
	|| { echo "FAIL: original content corrupted"; exit $FAIL; }
echo "$AFTER" | tail -1 | grep -qF "$APPENDED" \
	|| { echo "FAIL: appended content missing"; exit $FAIL; }

NEW_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')
verify_after_remount "$LOOPDEV" "hello.txt" "$NEW_MD5" || exit $FAIL

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_write_append"
exit $PASS
