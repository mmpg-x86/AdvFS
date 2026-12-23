#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_mount_corrupt_magic.sh — Corrupt magic, attempt mount, expect graceful failure
# Phase 1 Step 1.2 — corrupt image rejection
# TDD: Written BEFORE kernel implementation exists.
#
# Per review: fill_super reads the domain root at byte 0 of the
# fake superblock page (offset 16*8192=131072), NOT the legacy sentinel at
# byte 1372 (offset 132444). Must corrupt the domain root magic.
# Per review T8: cross-validate with advfsdb verify.
# Per review M2: verify module unloads cleanly after failed mount.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Domain root magic is at offset 0 of the fake superblock page (block 16).
# fill_super reads: dr = (advfs_domain_root_t *)bh->b_data; /* offset 0 */
# Absolute offset = 16 * 8192 = 131072.
# The legacy sentinel at offset 1372 (absolute 132444) is for legacy tools only.
MAGIC_DOMAIN_ROOT=$((16 * 8192))        # byte 131072 — what the kernel reads
MAGIC_LEGACY=$((16 * 8192 + 1372))      # byte 132444 — legacy sentinel
MSFS_MAGIC_LE="53190811"                 # 0x11081953 little-endian

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL

echo "Verifying image valid before corruption..."
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: fresh image doesn't pass advfsdb verify"; exit $FAIL; }

# Verify domain root magic at offset 0 of fake sb page (hard-fail if wrong)
DR_MAGIC=$(dd if="$TEST_IMG" bs=1 skip="$MAGIC_DOMAIN_ROOT" count=4 2>/dev/null \
	| od -A n -t x1 | tr -d ' \n')
echo "Domain root magic at offset $MAGIC_DOMAIN_ROOT: 0x$DR_MAGIC"
if [ "$DR_MAGIC" != "$MSFS_MAGIC_LE" ]; then
	echo "FAIL: expected MSFS_MAGIC ($MSFS_MAGIC_LE) at domain root offset, got $DR_MAGIC"
	exit $FAIL
fi

# Also verify legacy sentinel is present
LEGACY_MAGIC=$(dd if="$TEST_IMG" bs=1 skip="$MAGIC_LEGACY" count=4 2>/dev/null \
	| od -A n -t x1 | tr -d ' \n')
echo "Legacy sentinel at offset $MAGIC_LEGACY: 0x$LEGACY_MAGIC"

echo "Corrupting both magic locations..."
# Corrupt domain root magic (what the kernel reads)
printf '\xDE\xAD\xBE\xEF' | dd of="$TEST_IMG" bs=1 \
	seek="$MAGIC_DOMAIN_ROOT" count=4 conv=notrunc 2>/dev/null
# Also corrupt legacy sentinel (what legacy tools read)
printf '\xDE\xAD\xBE\xEF' | dd of="$TEST_IMG" bs=1 \
	seek="$MAGIC_LEGACY" count=4 conv=notrunc 2>/dev/null

# Cross-validate: advfsdb should also reject (per review T8)
if "$ADVFSDB" "$TEST_IMG" verify 2>/dev/null; then
	echo "FAIL: advfsdb didn't detect corruption"
	exit $FAIL
fi
echo "advfsdb correctly rejects corrupt image"

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"

echo "Attempting mount of corrupt image (should fail)..."
if sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
	echo "FAIL: mount succeeded on corrupt image"
	sudo umount "$MOUNT_POINT" 2>/dev/null || true
	teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "Mount correctly rejected"
teardown_loop "$LOOPDEV"

# No panic check
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|general.protection"; then
	echo "FAIL: kernel panic on corrupt image!"
	exit $FAIL
fi

# Per review M2: verify clean unload + reload after failed mount
echo "Verifying clean module state after failed mount..."
unload_module || { echo "FAIL: rmmod stuck after failed mount"; exit $FAIL; }
sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" \
	|| { echo "FAIL: re-insmod failed"; exit $FAIL; }
sudo rmmod "$MODULE_NAME" \
	|| { echo "FAIL: re-rmmod failed"; exit $FAIL; }

if grep -q advfs /proc/slabinfo 2>/dev/null; then
	echo "FAIL: slab leak after failed mount"
	grep advfs /proc/slabinfo; exit $FAIL
fi

check_dmesg || exit $FAIL
echo "PASS: test_mount_corrupt_magic"
exit $PASS
