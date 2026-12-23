#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_truncate.sh — Create file, truncate smaller, verify size + content
# Phase 2 Step 2.4 — truncate
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Write 8K of known pattern
dd if=/dev/urandom of="/tmp/advfs-trunc-ref-$$.dat" bs=8192 count=1 2>/dev/null
sudo cp "/tmp/advfs-trunc-ref-$$.dat" "$MOUNT_POINT/trunc.dat"
ORIG_SIZE=$(stat -c '%s' "$MOUNT_POINT/trunc.dat")
echo "Original size: $ORIG_SIZE"

# Truncate to 4K
sudo truncate -s 4096 "$MOUNT_POINT/trunc.dat" \
	|| { echo "FAIL: truncate failed"; rm -f /tmp/advfs-trunc-ref-$$.dat; exit $FAIL; }

NEW_SIZE=$(stat -c '%s' "$MOUNT_POINT/trunc.dat")
[ "$NEW_SIZE" -eq 4096 ] || { echo "FAIL: size=$NEW_SIZE (expected 4096)"; rm -f /tmp/advfs-trunc-ref-$$.dat; exit $FAIL; }

# First 4K should match original first 4K
REF_HEAD_MD5=$(dd if="/tmp/advfs-trunc-ref-$$.dat" bs=4096 count=1 2>/dev/null | md5sum | awk '{print $1}')
TRUNC_MD5=$(md5sum "$MOUNT_POINT/trunc.dat" | awk '{print $1}')
[ "$TRUNC_MD5" = "$REF_HEAD_MD5" ] \
	|| { echo "FAIL: truncated content doesn't match first 4K of original"; rm -f /tmp/advfs-trunc-ref-$$.dat; exit $FAIL; }

# Truncate to 0
sudo truncate -s 0 "$MOUNT_POINT/trunc.dat"
ZERO_SIZE=$(stat -c '%s' "$MOUNT_POINT/trunc.dat")
[ "$ZERO_SIZE" -eq 0 ] || { echo "FAIL: truncate to 0 gave size=$ZERO_SIZE"; rm -f /tmp/advfs-trunc-ref-$$.dat; exit $FAIL; }

rm -f /tmp/advfs-trunc-ref-$$.dat
sync; sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_truncate"
exit $PASS
