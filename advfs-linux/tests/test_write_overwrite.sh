#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_write_overwrite.sh — Overwrite existing file, remount RO, verify content
# Phase 2 Step 2.1 — iomap write to existing file
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

[ -f "$MOUNT_POINT/hello.txt" ] \
	|| { echo "FAIL: hello.txt not on populated image"; exit $FAIL; }

CONTENT="overwrite-test-$$-$(date +%s)"
WRITTEN_MD5=$(write_test_content "$MOUNT_POINT/hello.txt" "$CONTENT") \
	|| exit $FAIL

echo "Written: '$CONTENT' md5=$WRITTEN_MD5"

# Verify via remount
verify_after_remount "$LOOPDEV" "hello.txt" "$WRITTEN_MD5" || exit $FAIL

# Cross-validate via advfsdb (image is unmounted after verify_after_remount)
ADVFS_MD5=$(cross_validate_file "$TEST_IMG" "hello.txt") || true
if [ -n "$ADVFS_MD5" ] && [ "$ADVFS_MD5" != "$WRITTEN_MD5" ]; then
	echo "FAIL: advfsdb cross-validation mismatch"
	echo "  kernel=$WRITTEN_MD5 advfsdb=$ADVFS_MD5"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_write_overwrite"
exit $PASS
