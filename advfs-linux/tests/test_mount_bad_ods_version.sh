#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mount_bad_ods_version.sh — Corrupt ODS version to 99, verify mount rejects
# Phase 1 Step 1.6 — robustness: bad ODS version
# TDD: Written BEFORE kernel implementation exists.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

# ODS version field is at offset 4 within the domain root (fake superblock
# page at block 16). Absolute offset = 16 * 8192 + 4 = 131076.
ODS_VERSION_OFFSET=$((16 * 8192 + 4))

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL

echo "Verifying image valid before corruption..."
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: fresh image doesn't pass advfsdb verify"; exit $FAIL; }

# Read current ODS version to verify offset is correct
ODS_BYTES=$(dd if="$TEST_IMG" bs=1 skip="$ODS_VERSION_OFFSET" count=4 2>/dev/null \
	| od -A n -t u4 | tr -d ' ')
echo "ODS version at offset $ODS_VERSION_OFFSET: $ODS_BYTES"

# Valid ODS versions are 3 and 4; corrupt to 99
# 99 as uint32_t little-endian: 0x63 0x00 0x00 0x00 (x86_64 assumption)
echo "Corrupting ODS version to 99..."
printf '\x63\x00\x00\x00' | dd of="$TEST_IMG" bs=1 seek="$ODS_VERSION_OFFSET" count=4 conv=notrunc 2>/dev/null

# Verify corruption took effect
ODS_AFTER=$(dd if="$TEST_IMG" bs=1 skip="$ODS_VERSION_OFFSET" count=4 2>/dev/null \
	| od -A n -t u4 | tr -d ' ')
echo "ODS version after corruption: $ODS_AFTER"
if [ "$ODS_AFTER" != "99" ]; then
	echo "FAIL: corruption did not take effect (got $ODS_AFTER, expected 99)"
	exit $FAIL
fi

# advfsdb should also reject
if "$ADVFSDB" "$TEST_IMG" verify 2>/dev/null; then
	echo "FAIL: advfsdb didn't detect bad ODS version"
	exit $FAIL
fi
echo "advfsdb correctly rejects bad ODS version"

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"

echo "Attempting mount with ODS version 99 (should fail)..."
if sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
	echo "FAIL: mount succeeded with invalid ODS version 99"
	sudo umount "$MOUNT_POINT" 2>/dev/null || true
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "Mount correctly rejected bad ODS version"

teardown_loop "$LOOPDEV"

# No panic
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|general.protection|null.ptr"; then
	echo "FAIL: kernel panic on bad ODS version!"
	exit $FAIL
fi

# Check for expected error in dmesg
if echo "$DMESG_NEW" | grep -qi "advfs.*version\|advfs.*unsupported\|advfs.*invalid"; then
	echo "Good: dmesg reports version error"
fi

# Verify clean module state after failed mount
unload_module || { echo "FAIL: rmmod stuck"; exit $FAIL; }
sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" || { echo "FAIL: re-insmod failed"; exit $FAIL; }
sudo rmmod "$MODULE_NAME" || { echo "FAIL: re-rmmod failed"; exit $FAIL; }

grep -q advfs /proc/slabinfo 2>/dev/null \
	&& { echo "FAIL: slab leak after failed mount"; grep advfs /proc/slabinfo; exit $FAIL; }

check_dmesg || exit $FAIL
echo "PASS: test_mount_bad_ods_version"
exit $PASS
