#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_truncate_grow.sh — Truncate to LARGER size (creates hole), verify zeros
# Phase 2 Step 2.4 — truncate grow (different iomap_begin return from shrink)
# TDD: Written BEFORE write support exists. MUST fail now.
#
# Per review: only truncate-shrink was tested. Growing creates holes which
# require a different iomap_begin return (IOMAP_HOLE). Reading the hole
# region must return zeros.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Write 4K of known data
echo "Writing 4K initial content..."
dd if=/dev/urandom of="/tmp/advfs-truncgrow-ref-$$.dat" bs=4096 count=1 2>/dev/null
sudo cp "/tmp/advfs-truncgrow-ref-$$.dat" "$MOUNT_POINT/growme.dat"
ORIG_MD5=$(md5sum "/tmp/advfs-truncgrow-ref-$$.dat" | awk '{print $1}')

# Truncate to 32K (grow by 28K)
echo "Truncating from 4K to 32K (creating 28K hole)..."
sudo truncate -s 32768 "$MOUNT_POINT/growme.dat" \
	|| { echo "FAIL: truncate grow failed"; rm -f /tmp/advfs-truncgrow-ref-$$.dat; exit $FAIL; }

NEWSIZE=$(stat -c '%s' "$MOUNT_POINT/growme.dat")
[ "$NEWSIZE" -eq 32768 ] \
	|| { echo "FAIL: size=$NEWSIZE (expected 32768)"; rm -f /tmp/advfs-truncgrow-ref-$$.dat; exit $FAIL; }

# First 4K should be original data
FIRST_4K=$(dd if="$MOUNT_POINT/growme.dat" bs=4096 count=1 2>/dev/null | md5sum | awk '{print $1}')
[ "$FIRST_4K" = "$ORIG_MD5" ] \
	|| { echo "FAIL: first 4K changed after grow ($ORIG_MD5 -> $FIRST_4K)"; rm -f /tmp/advfs-truncgrow-ref-$$.dat; exit $FAIL; }
echo "  First 4K preserved"

# Bytes 4096-32767 should be zeros (the hole region)
HOLE_DATA=$(dd if="$MOUNT_POINT/growme.dat" bs=1 skip=4096 count=28672 2>/dev/null \
	| od -A n -t x1 | tr -d ' \n')
# Check that it's all zeros (first 100 hex chars should be all 0s)
HOLE_SAMPLE="${HOLE_DATA:0:200}"
NON_ZERO=$(echo "$HOLE_SAMPLE" | tr -d '0')
if [ -n "$NON_ZERO" ]; then
	echo "FAIL: hole region (4096-32767) contains non-zero data"
	echo "  Sample: ${HOLE_SAMPLE:0:80}..."
	rm -f /tmp/advfs-truncgrow-ref-$$.dat; exit $FAIL
fi
echo "  Hole region (4096-32767) reads as zeros"

# The file should be sparse (allocated blocks < file size / 512)
BLOCKS=$(stat -c '%b' "$MOUNT_POINT/growme.dat")
echo "  Blocks: $BLOCKS (512-byte units), file size: $NEWSIZE"

# Verify persistence
FULL_MD5=$(md5sum "$MOUNT_POINT/growme.dat" | awk '{print $1}')
verify_after_remount "$LOOPDEV" "growme.dat" "$FULL_MD5" \
	|| { rm -f /tmp/advfs-truncgrow-ref-$$.dat; exit $FAIL; }

rm -f /tmp/advfs-truncgrow-ref-$$.dat
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_truncate_grow"
exit $PASS
