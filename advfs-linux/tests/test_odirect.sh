#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_odirect.sh — O_DIRECT write bypassing page cache, verify content
# Phase 2 Step 2.1 — iomap_dio_rw path
# TDD: Written BEFORE write support exists. MUST fail now.
#
# Per review: O_DIRECT goes through iomap_dio_rw, a completely different
# path from buffered writes. Bugs in advfs_iomap_begin that are masked
# by page cache buffering surface here.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

REF="/tmp/advfs-odirect-ref-$$.dat"
# O_DIRECT requires page-aligned I/O (typically 4K or 512)
dd if=/dev/urandom of="$REF" bs=4096 count=8 2>/dev/null  # 32K
REF_MD5=$(md5sum "$REF" | awk '{print $1}')

echo "Writing 32K via O_DIRECT..."
sudo dd if="$REF" of="$MOUNT_POINT/odirect.dat" bs=4096 oflag=direct 2>/dev/null \
	|| { echo "FAIL: O_DIRECT write failed"; rm -f "$REF"; exit $FAIL; }

# Read back (buffered is fine for verification)
KERNEL_MD5=$(md5sum "$MOUNT_POINT/odirect.dat" | awk '{print $1}')
echo "  ref=$REF_MD5 kern=$KERNEL_MD5"
[ "$KERNEL_MD5" = "$REF_MD5" ] \
	|| { echo "FAIL: O_DIRECT content mismatch"; rm -f "$REF"; exit $FAIL; }

# O_DIRECT read
echo "Reading via O_DIRECT..."
DIRECT_MD5=$(sudo dd if="$MOUNT_POINT/odirect.dat" bs=4096 iflag=direct 2>/dev/null \
	| md5sum | awk '{print $1}')
[ "$DIRECT_MD5" = "$REF_MD5" ] \
	|| { echo "FAIL: O_DIRECT read mismatch ($DIRECT_MD5 != $REF_MD5)"; rm -f "$REF"; exit $FAIL; }

# Verify persistence (O_DIRECT should be on disk already, but check)
verify_after_remount "$LOOPDEV" "odirect.dat" "$REF_MD5" \
	|| { rm -f "$REF"; exit $FAIL; }

rm -f "$REF"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_odirect"
exit $PASS
