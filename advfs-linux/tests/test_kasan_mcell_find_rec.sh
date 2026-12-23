#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_kasan_mcell_find_rec.sh — Regression test for KASAN use-after-free
# in advfs_mcell_find_rec. Triggers via create+delete+write cycles.
# PASS = KASAN NOT triggered (bug is fixed)
# FAIL = KASAN triggered (bug still present)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

# The trigger pattern: create, write, delete in rapid succession
# This caused KASAN use-after-free when the metadata corruption
# bug was present (allocator returning reserved blocks).
for i in $(seq 1 200); do
	sudo touch "$MOUNT_POINT/kasan_$i.txt" 2>/dev/null || break
	echo "data-$i" | sudo tee "$MOUNT_POINT/kasan_$i.txt" > /dev/null 2>&1
	if [ $i -gt 50 ]; then
		sudo rm -f "$MOUNT_POINT/kasan_$((i - 50)).txt" 2>/dev/null
	fi
done
sync

# review: remount cycle to stress evict + re-read path
sudo umount "$MOUNT_POINT" 2>/dev/null || true
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null || true
sudo umount "$MOUNT_POINT" 2>/dev/null || true

# Check for KASAN (especially advfs_mcell_find_rec — review)
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qE 'BUG: KASAN'; then
	echo "FAIL: KASAN use-after-free detected"
	echo "$DMESG_NEW" | grep -A50 'BUG: KASAN' | head -80
	teardown_loop "$LOOPDEV"
	exit $FAIL
fi
if echo "$DMESG_NEW" | grep -qE 'advfs_mcell_find_rec.*use-after-free'; then
	echo "FAIL: specific advfs_mcell_find_rec use-after-free"
	teardown_loop "$LOOPDEV"
	exit $FAIL
fi

# review: verify filesystem consistency after stress
"$ADVFSDB" "$TEST_IMG" verify > /dev/null 2>&1 || \
	echo "WARN: advfsdb verify failed (non-fatal for KASAN test)"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: no KASAN hits in 200 create+delete cycles"
exit $PASS
