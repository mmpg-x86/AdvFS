#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_crash_write.sh — Crash consistency test (requires VM kill orchestration)
# Phase 2 Step 2.3 — journal recovery after unclean shutdown
# TDD: Written BEFORE journal support exists. MUST fail now.
#
# NOTE: This test CANNOT kill the VM itself — that would kill this script.
# It supports two modes:
#
#   --setup   Write synced + dirty data, then EXIT. The test-runner agent
#             must then kill the VM (QEMU monitor: quit) WITHOUT clean umount.
#
#   --verify  After VM restart and remount, verify:
#             - synced data survived
#             - filesystem is consistent (advfsdb verify)
#             - kernel didn't panic on recovery mount
#
#   --smoke  (default) Clean umount + remount. NOT a real crash — tests write
#             persistence only. See note in code for real crash testing.
#
# REAL CRASH TEST PROCEDURE (for test-runner agent or CI):
#   1. ./test_crash_write.sh --setup
#   2. From host: echo quit | nc localhost 4445   (QEMU monitor kill)
#   3. Restart VM
#   4. ./test_crash_write.sh --verify
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

MODE="${1:---smoke}"

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

case "$MODE" in
--setup)
	echo "=== CRASH SETUP ==="
	echo "synced-data-$$" | sudo tee "$MOUNT_POINT/synced.txt" > /dev/null
	sync
	echo "Synced file written."
	for i in $(seq 1 5); do
		echo "dirty-$i-$$" | sudo tee "$MOUNT_POINT/dirty_$i.txt" > /dev/null
	done
	echo "5 dirty files written (NOT synced)."
	echo "=== NOW KILL THE VM (do not umount) ==="
	exit $PASS
	;;
--verify)
	echo "=== CRASH VERIFY ==="
	[ -f "$MOUNT_POINT/synced.txt" ] \
		|| { echo "FAIL: synced.txt missing after crash"; exit $FAIL; }
	CONTENT=$(cat "$MOUNT_POINT/synced.txt")
	echo "$CONTENT" | grep -qF "synced-data" \
		|| { echo "FAIL: synced.txt content wrong: '$CONTENT'"; exit $FAIL; }
	echo "synced.txt recovered"

	SURVIVED=0
	for i in $(seq 1 5); do
		[ -f "$MOUNT_POINT/dirty_$i.txt" ] && SURVIVED=$((SURVIVED + 1))
	done
	echo "$SURVIVED/5 dirty files survived (journal may or may not have captured)"

	sync; sudo umount "$MOUNT_POINT"
	"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
		|| { echo "FAIL: advfsdb verify after crash recovery"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	echo "Filesystem consistent after recovery"
	teardown_loop "$LOOPDEV"
	check_dmesg || exit $FAIL
	echo "PASS: test_crash_write (--verify)"
	exit $PASS
	;;
--smoke|full)
	# NOTE: This is a CLEAN umount, not a real crash. It tests write
	# persistence across umount/remount, not journal replay. For real
	# crash testing use --setup + VM kill + --verify, or test_dmlogwrites.sh.
	echo "=== Smoke test (clean umount, not real crash) ==="
	echo "baseline-$$" | sudo tee "$MOUNT_POINT/baseline.txt" > /dev/null
	sync
	for i in $(seq 1 5); do
		echo "dirty-$i-$$" | sudo tee "$MOUNT_POINT/dirty_$i.txt" > /dev/null
	done
	sudo umount "$MOUNT_POINT"

	sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
		|| { echo "FAIL: remount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	[ -f "$MOUNT_POINT/baseline.txt" ] \
		|| { echo "FAIL: baseline.txt missing"; exit $FAIL; }
	SURVIVED=0
	for i in $(seq 1 5); do
		[ -f "$MOUNT_POINT/dirty_$i.txt" ] && SURVIVED=$((SURVIVED + 1))
	done
	echo "$SURVIVED/5 dirty files survived remount"
	sudo umount "$MOUNT_POINT"

	"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
		|| { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }
	teardown_loop "$LOOPDEV"
	check_dmesg || exit $FAIL
	echo "PASS: test_crash_write (--smoke)"
	exit $PASS
	;;
esac
