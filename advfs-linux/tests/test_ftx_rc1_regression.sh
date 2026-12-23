#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_rc1_regression.sh — Verify RC1 KASAN dual-path race is fixed
# PASS = zero KASAN hits during 300 create+delete+overwrite cycles
# The original KASAN fired when write_inode (FTX pin_page) and
# mcell_alloc (io.read/io.write) raced on the same BMT page.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Small image + rapid cycles to trigger race conditions quickly
setup_rw_test "$TEST_IMG" 32m no || exit $FAIL

for i in $(seq 1 300); do
    sudo touch "$MOUNT_POINT/rc1_$i.txt" 2>/dev/null || break
    echo "data-$i" | sudo tee "$MOUNT_POINT/rc1_$i.txt" > /dev/null 2>&1
    # Delete old file (evict_inode + potential mcell free)
    if [ $i -gt 50 ]; then
        sudo rm -f "$MOUNT_POINT/rc1_$((i - 50)).txt" 2>/dev/null
    fi
    # Overwrite a surviving file (write_inode via FTX)
    if [ $((i % 10)) -eq 0 ] && [ -f "$MOUNT_POINT/rc1_$((i - 10)).txt" ] 2>/dev/null; then
        echo "updated-$i" | sudo tee "$MOUNT_POINT/rc1_$((i - 10)).txt" > /dev/null 2>&1
    fi
    # Periodic sync
    [ $((i % 50)) -eq 0 ] && sync
done
sync

sudo umount "$MOUNT_POINT" 2>/dev/null || true

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after RC1 stress"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Check for KASAN
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qE 'BUG: KASAN'; then
    echo "FAIL: KASAN use-after-free detected (RC1 not fixed)"
    echo "$DMESG_NEW" | grep -A50 'BUG: KASAN' | head -80
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_rc1_regression — zero KASAN in 300 cycles"
exit $PASS
