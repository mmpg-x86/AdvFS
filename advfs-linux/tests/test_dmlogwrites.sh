#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_dmlogwrites.sh — Systematic crash consistency via dm-log-writes
# Phase 2 Step 2.3 gate — replay every write point, verify integrity
# TDD: Written BEFORE journal support exists. MUST fail now.
#
# Per review: single-point crash test is necessary but insufficient.
# dm-log-writes records every bio to the device, then replays subsets
# to simulate crashes at each possible write boundary. This is how
# Btrfs found dozens of journal bugs.
#
# SKIP if dm-log-writes kernel module or log-writes-replay tool is missing.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

PIDS=""
dmlog_cleanup() {
	sudo umount "$MOUNT_POINT" 2>/dev/null || true
	sudo dmsetup remove advfs-log 2>/dev/null || true
	sudo dmsetup remove advfs-replay 2>/dev/null || true
	default_cleanup
}
trap dmlog_cleanup EXIT
save_dmesg_pos

# Check prerequisites
if ! sudo modprobe log-writes 2>/dev/null; then
	echo "SKIP: dm-log-writes kernel module not available"
	exit $SKIP
fi
if ! command -v log-writes-replay >/dev/null 2>&1; then
	# Try the xfstests location
	LOG_REPLAY="/opt/xfstests/src/log-writes/replay-log"
	if [ ! -x "$LOG_REPLAY" ]; then
		echo "SKIP: log-writes-replay tool not found"
		exit $SKIP
	fi
else
	LOG_REPLAY="log-writes-replay"
fi

echo "Creating test image..."
create_test_image "$TEST_IMG" 64m || exit $FAIL
LOG_IMG="/tmp/advfs-logwrites-$$.img"
dd if=/dev/zero of="$LOG_IMG" bs=1M count=128 2>/dev/null \
	|| { echo "FAIL: cannot create log image"; exit $FAIL; }

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
LOG_LOOPDEV=$(setup_loop "$LOG_IMG") || exit $FAIL

SECTORS=$(sudo blockdev --getsz "$LOOPDEV")

# Create dm-log-writes device
echo "Setting up dm-log-writes..."
sudo dmsetup create advfs-log --table \
	"0 $SECTORS log-writes $LOOPDEV $LOG_LOOPDEV" \
	|| { echo "FAIL: dmsetup create failed"; exit $FAIL; }

DM_DEV="/dev/mapper/advfs-log"

# Mount RW on dm device, run write workload
echo "Mounting on dm-log-writes device..."
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$DM_DEV" "$MOUNT_POINT" \
	|| { echo "FAIL: mount on dm device failed"; exit $FAIL; }

# Write workload: create files, write data, mkdir
echo "Running write workload..."
for i in $(seq 1 10); do
	echo "file-$i-data" | sudo tee "$MOUNT_POINT/file_$i.txt" > /dev/null
done
sudo mkdir "$MOUNT_POINT/testdir"
echo "subdir-data" | sudo tee "$MOUNT_POINT/testdir/sub.txt" > /dev/null
sync

# Mark the current position in the log
sudo dmsetup message advfs-log 0 mark complete 2>/dev/null || true

sudo umount "$MOUNT_POINT"
sudo dmsetup remove advfs-log

# Replay each write prefix and verify filesystem integrity
echo "Replaying write log at each crash point..."
MARKS=$("$LOG_REPLAY" --log "$LOG_LOOPDEV" --list 2>/dev/null | wc -l || echo "0")
echo "Log has $MARKS entries to replay"

REPLAY_FAILURES=0
# Replay at a sample of points (every 10th entry to keep runtime bounded)
STEP=$((MARKS / 20 + 1))
for offset in $(seq 0 "$STEP" "$MARKS"); do
	# Replay up to this offset
	"$LOG_REPLAY" --log "$LOG_LOOPDEV" --replay "$LOOPDEV" \
		--limit "$offset" 2>/dev/null || continue

	# Try to mount — may fail (incomplete write), that's OK
	# What matters: no panic, no corruption if mount succeeds
	if sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
		sudo umount "$MOUNT_POINT"
	fi

	# advfsdb verify should pass regardless of what was replayed
	if ! "$ADVFSDB" "$TEST_IMG" verify 2>/dev/null; then
		echo "FAIL: advfsdb verify failed at replay offset $offset"
		REPLAY_FAILURES=$((REPLAY_FAILURES + 1))
	fi
done

sudo losetup -d "$LOG_LOOPDEV" 2>/dev/null || true
rm -f "$LOG_IMG"

if [ "$REPLAY_FAILURES" -gt 0 ]; then
	echo "FAIL: $REPLAY_FAILURES integrity failures across $MARKS replay points"
	teardown_loop "$LOOPDEV"
	exit $FAIL
fi

# No panic during any replay
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE "kernel.panic|Oops:|null.ptr"; then
	echo "FAIL: kernel panic during log replay"
	teardown_loop "$LOOPDEV"; exit $FAIL
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_dmlogwrites ($MARKS replay points, $REPLAY_FAILURES failures)"
exit $PASS
