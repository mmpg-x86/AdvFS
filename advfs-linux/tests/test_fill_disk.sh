#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_fill_disk.sh — Write until ENOSPC, verify error (not panic), files intact
# Phase 2 Step 2.2 — ENOSPC handling
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Small image fills fast
setup_rw_test "$TEST_IMG" 8m yes || exit $FAIL

# Record existing files
PRE_MD5S=""
for f in "$MOUNT_POINT"/*; do
	[ -f "$f" ] || continue
	n=$(basename "$f")
	m=$(md5sum "$f" | awk '{print $1}')
	PRE_MD5S="$PRE_MD5S $n:$m"
done

# Fill disk
echo "Filling disk..."
FILL_I=0
while sudo dd if=/dev/zero of="$MOUNT_POINT/fill_$FILL_I" bs=1M count=1 2>/dev/null; do
	FILL_I=$((FILL_I + 1))
	[ "$FILL_I" -lt 20 ] || break
done
echo "Filled after $FILL_I chunks"

# One more write must fail (ENOSPC, not panic)
if sudo dd if=/dev/zero of="$MOUNT_POINT/should_fail" bs=1M count=1 2>/dev/null; then
	echo "FAIL: write succeeded on full disk"
	exit $FAIL
fi
echo "ENOSPC correctly returned"

# Journal operations must also work under ENOSPC. The journal uses
# reserved space, so metadata writes (like updating BMTR_FS_STAT after
# a failed data write) must succeed even when user data allocation fails.
# TODO: add explicit journal-under-ENOSPC test when journal is implemented.

# No panic
DMESG_NEW=$(get_new_dmesg)
echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|null.ptr" \
	&& { echo "FAIL: kernel panic on ENOSPC"; exit $FAIL; }

# sync on a full disk must not hang (use timeout as safety net)
timeout 30 sync || { echo "FAIL: sync hung on full disk (30s timeout)"; exit $FAIL; }

# Existing files must still be readable and intact
for entry in $PRE_MD5S; do
	n="${entry%%:*}"; expected="${entry#*:}"
	[ -f "$MOUNT_POINT/$n" ] || continue
	actual=$(md5sum "$MOUNT_POINT/$n" | awk '{print $1}')
	[ "$actual" = "$expected" ] \
		|| { echo "FAIL: $n corrupted by ENOSPC ($expected -> $actual)"; exit $FAIL; }
done
echo "Pre-existing files intact"

# advfsdb verify after umount
sync; sudo umount "$MOUNT_POINT"
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
	|| { echo "FAIL: advfsdb verify failed after ENOSPC"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_fill_disk"
exit $PASS
