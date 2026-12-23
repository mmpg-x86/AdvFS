#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_write_large.sh — Write >8K (crosses AdvFS page), verify byte-for-byte
# Phase 2 Step 2.1 — iomap write (multi-page)
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

WRITE_SIZE=32768  # 32K = 4 AdvFS pages

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

REF="/tmp/advfs-large-ref-$$.dat"
dd if=/dev/urandom of="$REF" bs="$WRITE_SIZE" count=1 2>/dev/null
REF_MD5=$(md5sum "$REF" | awk '{print $1}')

sudo cp "$REF" "$MOUNT_POINT/largefile.dat" \
	|| { echo "FAIL: write failed"; rm -f "$REF"; exit $FAIL; }

KERNEL_MD5=$(md5sum "$MOUNT_POINT/largefile.dat" | awk '{print $1}')
[ "$KERNEL_MD5" = "$REF_MD5" ] \
	|| { echo "FAIL: read-back mismatch (ref=$REF_MD5 kern=$KERNEL_MD5)"; rm -f "$REF"; exit $FAIL; }

FSIZE=$(stat -c '%s' "$MOUNT_POINT/largefile.dat")
[ "$FSIZE" -eq "$WRITE_SIZE" ] \
	|| { echo "FAIL: size $FSIZE != $WRITE_SIZE"; rm -f "$REF"; exit $FAIL; }

verify_after_remount "$LOOPDEV" "largefile.dat" "$REF_MD5" || { rm -f "$REF"; exit $FAIL; }

rm -f "$REF"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_write_large"
exit $PASS
