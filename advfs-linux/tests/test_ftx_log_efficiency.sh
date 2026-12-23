#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_ftx_log_efficiency.sh — 500 ops without log-full
# Phase 2: ~128 ops fill 4MB log (8K per op)
# Phase 3: ~5000+ ops fit (50-100 bytes per op)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Per review: use populated image so hello.txt exists for overwrite
setup_rw_test "$TEST_IMG" 64m yes || exit $FAIL

for i in $(seq 1 500); do
    echo "op-$i" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null 2>&1
done
sync

DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE 'log.full|checkpoint.forced|journal.full'; then
    echo "FAIL: log-full during 500 operations"
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Per review: verify final content survives remount (catches silent record drops)
FINAL_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')
verify_after_remount "$LOOPDEV" "hello.txt" "$FINAL_MD5" \
    || { teardown_loop "$LOOPDEV"; exit $FAIL; }

# Verify actual content is the last write
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: final remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
FINAL_CONTENT=$(cat "$MOUNT_POINT/hello.txt")
[ "$FINAL_CONTENT" = "op-500" ] \
    || { echo "FAIL: final content '$FINAL_CONTENT' (expected 'op-500')"; \
         sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_log_efficiency — 500 ops, no log-full, content verified"
exit $PASS
