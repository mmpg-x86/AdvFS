#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_journal_exists.sh — Mount RW, write, umount, verify journal bitfile via advfsdb
# Phase 2 Step 2.3 — journal existence
# TDD: Written BEFORE journal support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Write something to trigger journal activity
echo "test-data" | sudo tee "$MOUNT_POINT/journal_test.txt" > /dev/null \
	|| { echo "FAIL: write failed"; exit $FAIL; }
sync

sudo umount "$MOUNT_POINT"

# Check for journal bitfile via advfsdb
echo "Checking for journal bitfile..."
DOMAIN_OUTPUT=$("$ADVFSDB" "$TEST_IMG" domain 2>&1)
echo "$DOMAIN_OUTPUT"

# The domain mutable attrs should reference ftxLogTag
if echo "$DOMAIN_OUTPUT" | grep -qiE "ftxLog|journal|log.tag"; then
	echo "Journal bitfile referenced in domain attrs"
else
	echo "FAIL: no journal/ftxLog reference in domain attrs"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_journal_exists"
exit $PASS
