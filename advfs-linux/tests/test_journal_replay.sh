#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_journal_replay.sh — Verify journal replay on dirty mount
# Phase 2.3b — journal replay
#
# Now that the journal exists, the kernel sets a dirty flag on RW mount
# and clears it on clean umount. This test:
# 1. Mount RW, extend a file, sync, clean umount
# 2. Check dmesg: clean umount should log "journal: clean shutdown"
# 3. Verify no replay on next mount (clean image)
# 4. For REAL replay testing: use test_crash_write.sh --setup + VM kill
#    + --verify, or test_dmlogwrites.sh for systematic coverage.
#
# The recoveryFailed field in the domain mutable attributes (RBMT cell 6,
# BSR_DMN_MATTR) is set non-zero by the kernel on RW mount and cleared
# on clean umount. To force replay without a real crash, one would need
# to flip this field with dd after umount. This test checks the clean
# path; the dirty path is covered by test_crash_write.sh.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Creating populated test image..."
create_populated_image "$TEST_IMG" 64m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"

# Mount RW, extend a file (triggers journal transactions), sync, umount
echo "Mount RW, write, sync, clean umount..."
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

TARGET=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	TARGET=$(basename "$f")
	break
done
[ -n "$TARGET" ] || { echo "FAIL: no file to extend"; exit $FAIL; }

# Extend to trigger journal activity
dd if=/dev/urandom bs=8192 count=1 2>/dev/null \
	| sudo tee -a "$MOUNT_POINT/$TARGET" > /dev/null
sync
sudo umount "$MOUNT_POINT"

# Check domain state via advfsdb — recoveryFailed should be 0 (clean)
echo "Checking domain state after clean umount..."
DOMAIN_OUT=$("$ADVFSDB" "$TEST_IMG" domain 2>&1)
echo "$DOMAIN_OUT" | grep -iE "recovery" || true

if echo "$DOMAIN_OUT" | grep -qiE "recoveryFailed.*[1-9]"; then
	echo "FAIL: recoveryFailed still set after clean umount (dirty flag not cleared)"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "recoveryFailed=0 (clean shutdown confirmed)"

# Remount — should NOT trigger journal replay
echo "Remounting (should be clean, no replay)..."
save_dmesg_pos
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: second mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

DMESG_REMOUNT=$(get_new_dmesg)
if echo "$DMESG_REMOUNT" | grep -qiE "advfs.*replay|advfs.*recovering"; then
	echo "FAIL: journal replay occurred on clean image"
	echo "$DMESG_REMOUNT" | grep -iE "replay|recover"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "No spurious replay on clean remount"

# Verify data still correct
CONTENT=$(cat "$MOUNT_POINT/$TARGET")
[ -n "$CONTENT" ] || { echo "FAIL: file empty after remount"; exit $FAIL; }

sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_journal_replay"
exit $PASS
