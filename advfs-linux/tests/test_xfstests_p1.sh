#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_xfstests_p1.sh — xfstests generic/001-200 with RW mount
# Phase 2 Gate — xfstests
# TDD: Written BEFORE write support exists. MUST fail now.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

XFSTESTS_DIR="/opt/xfstests"
[ -d "$XFSTESTS_DIR" ] || { echo "SKIP: xfstests not at $XFSTESTS_DIR"; exit $SKIP; }
[ -x "$XFSTESTS_DIR/check" ] || { echo "SKIP: check not executable"; exit $SKIP; }
command -v mkfs.advfs >/dev/null || { echo "SKIP: mkfs.advfs not in PATH"; exit $SKIP; }

create_test_image "$TEST_IMG" 256m || exit $FAIL
SCRATCH_IMG="/tmp/advfs-scratch-$$.img"
create_test_image "$SCRATCH_IMG" 256m || exit $FAIL

build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
SCRATCH_LOOPDEV=$(setup_loop "$SCRATCH_IMG") || exit $FAIL

TEST_DIR="$MOUNT_POINT"
SCRATCH_MNT="/mnt/advfs-scratch"
sudo mkdir -p "$TEST_DIR" "$SCRATCH_MNT"

# Per review: xfstests needs HOST_OPTIONS to point to config file
XFSTESTS_CONFIG="/tmp/advfs-xfstests-p1-$$.config"
cat > "$XFSTESTS_CONFIG" <<EOF
export FSTYP=advfs
export TEST_DEV=$LOOPDEV
export TEST_DIR=$TEST_DIR
export SCRATCH_DEV=$SCRATCH_LOOPDEV
export SCRATCH_MNT=$SCRATCH_MNT
EOF
export HOST_OPTIONS="$XFSTESTS_CONFIG"

KNOWN_FAILURES="$SCRIPT_DIR/xfstests_known_failures_p1.txt"
EXCLUDE_ARGS=""
[ -f "$KNOWN_FAILURES" ] && {
	EXCLUDE_FILE="/tmp/advfs-exclude-p1-$$.txt"
	grep -v '^#' "$KNOWN_FAILURES" | grep -v '^$' > "$EXCLUDE_FILE"
	EXCLUDE_ARGS="-E $EXCLUDE_FILE"
}

RESULTS_DIR="/tmp/advfs-xfstests-p1-$$"
mkdir -p "$RESULTS_DIR"

cd "$XFSTESTS_DIR"
XEXIT=0
# Per review: -s advfs is wrong (section name, not fstype). Use individual
# test names via seq, not the invalid range syntax generic/001-generic/200.
# shellcheck disable=SC2086
sudo -E RESULT_BASE="$RESULTS_DIR" \
	./check $(seq -f 'generic/%03g' 1 200) $EXCLUDE_ARGS \
	2>&1 | tee "$RESULTS_DIR/output.log" || XEXIT=$?
cd "$SCRIPT_DIR"

echo "=== Results ==="
[ -f "$RESULTS_DIR/output.log" ] && grep -E "^(Ran|Passed|Failed|Not run)" "$RESULTS_DIR/output.log" || true

sudo umount "$TEST_DIR" 2>/dev/null || true
sudo umount "$SCRATCH_MNT" 2>/dev/null || true
teardown_loop "$LOOPDEV"; teardown_loop "$SCRATCH_LOOPDEV"
rm -f "$SCRATCH_IMG" "${EXCLUDE_FILE:-/dev/null}" "/tmp/advfs-xfstests-p1-$$.config"
rm -rf "$RESULTS_DIR"

check_dmesg || exit $FAIL
[ "$XEXIT" -eq 0 ] || { echo "FAIL: xfstests exit $XEXIT"; exit $FAIL; }
echo "PASS: test_xfstests_p1"
exit $PASS
