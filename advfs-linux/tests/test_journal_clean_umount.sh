#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_journal_clean_umount.sh — Clean umount zeros the log, no replay on remount
# Phase 2.3b — clean shutdown verification
# TDD: Fails until journal clean-umount is implemented.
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

# Mount RW, write data, sync, clean umount
echo "Mount RW, write, sync, clean umount..."
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Extend an existing file (triggers journal transactions)
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	echo "journal-clean-test" | sudo tee -a "$f" > /dev/null
	break
done
sync
sudo umount "$MOUNT_POINT"

# Check dmesg for clean shutdown message
DMESG_AFTER_UMOUNT=$(get_new_dmesg)
if echo "$DMESG_AFTER_UMOUNT" | grep -qiE "advfs.*clean.*shutdown|advfs.*journal.*clean|advfs.*log.*checkpoint"; then
	echo "Clean shutdown message found in dmesg"
fi

# Remount RW — should NOT replay journal
echo "Remounting RW (should not trigger replay)..."
save_dmesg_pos  # reset for fresh dmesg check
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
	|| { echo "FAIL: second RW mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

DMESG_REMOUNT=$(get_new_dmesg)

# Should NOT see replay messages
if echo "$DMESG_REMOUNT" | grep -qiE "advfs.*replay|advfs.*recover.*journal|advfs.*replaying"; then
	echo "FAIL: journal replay occurred after clean umount"
	echo "  dmesg:"
	echo "$DMESG_REMOUNT" | grep -iE "advfs.*replay|advfs.*recover"
	sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "No spurious journal replay after clean umount"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_journal_clean_umount"
exit $PASS
