#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_xfstests_p0.sh — Run xfstests -g quick against AdvFS
# Phase 3 gate test. Requires setup_xfstests.sh to have been run.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

XFSTESTS_DIR="/opt/xfstests"
IMAGES_DIR="/opt/advfs-test-images"
EXCLUDE_FILE="$SCRIPT_DIR/xfstests-exclude.txt"

# Cleanup
xfstests_cleanup() {
    sudo umount /mnt/advfs-test 2>/dev/null || true
    sudo umount /mnt/advfs-scratch 2>/dev/null || true
    [ -n "${TEST_LOOP:-}" ] && sudo losetup -d "$TEST_LOOP" 2>/dev/null || true
    [ -n "${SCRATCH_LOOP:-}" ] && sudo losetup -d "$SCRATCH_LOOP" 2>/dev/null || true
    sudo rmmod advfs 2>/dev/null || true
}
trap xfstests_cleanup EXIT

save_dmesg_pos

# ---- Prerequisites ----
[ -x "$XFSTESTS_DIR/check" ] || {
    echo "FAIL: xfstests not installed. Run: ./setup_xfstests.sh"
    exit $FAIL
}
[ -f "$IMAGES_DIR/test.img" ] || {
    echo "FAIL: test images not created. Run: ./setup_xfstests.sh"
    exit $FAIL
}

# ---- Build and load module ----
build_and_load || exit $FAIL

# ---- Set up loop devices ----
# Reset images to clean state
sudo dd if=/dev/zero of="$IMAGES_DIR/test.img" bs=1M count=256 status=none
sudo dd if=/dev/zero of="$IMAGES_DIR/scratch.img" bs=1M count=512 status=none

TEST_LOOP=$(sudo losetup --find --show "$IMAGES_DIR/test.img")
SCRATCH_LOOP=$(sudo losetup --find --show "$IMAGES_DIR/scratch.img")

echo "TEST_DEV=$TEST_LOOP  SCRATCH_DEV=$SCRATCH_LOOP"

# ---- Format both devices ----
sudo mkfs.advfs "$TEST_LOOP" 2>&1 || { echo "FAIL: mkfs TEST_DEV"; exit $FAIL; }
sudo mkfs.advfs "$SCRATCH_LOOP" 2>&1 || { echo "FAIL: mkfs SCRATCH_DEV"; exit $FAIL; }

# ---- Write config with actual loop devices ----
sudo tee "$XFSTESTS_DIR/local.config" > /dev/null << EOF
export FSTYP=advfs
export TEST_DEV=$TEST_LOOP
export TEST_DIR=/mnt/advfs-test
export SCRATCH_DEV=$SCRATCH_LOOP
export SCRATCH_MNT=/mnt/advfs-scratch
export MKFS_OPTIONS="-F"
export MOUNT_OPTIONS=""
export FSCK_OPTIONS=""
EOF

sudo mkdir -p /mnt/advfs-test /mnt/advfs-scratch

# ---- Build exclude list ----
EXCLUDE_ARGS=""
if [ -f "$EXCLUDE_FILE" ]; then
    # Filter comments and blanks
    RUNTIME_EXCLUDE="/tmp/advfs-xfstests-exclude-$$.txt"
    grep -v '^\s*#' "$EXCLUDE_FILE" | grep -v '^\s*$' > "$RUNTIME_EXCLUDE" || true
    if [ -s "$RUNTIME_EXCLUDE" ]; then
        EXCLUDE_ARGS="-X $RUNTIME_EXCLUDE"
        echo "Excluding $(wc -l < $RUNTIME_EXCLUDE) tests from $EXCLUDE_FILE"
    fi
fi

# ---- Run xfstests ----
RESULTS_DIR="/tmp/advfs-xfstests-results-$$"
mkdir -p "$RESULTS_DIR"

echo ""
echo "Running xfstests -g quick..."
echo "Results: $RESULTS_DIR"
echo ""

cd "$XFSTESTS_DIR"
XFSTESTS_RC=0
# shellcheck disable=SC2086
sudo -E RESULT_BASE="$RESULTS_DIR" \
    ./check -g quick $EXCLUDE_ARGS 2>&1 | \
    tee "$RESULTS_DIR/output.log" || XFSTESTS_RC=$?

cd "$SCRIPT_DIR"

# ---- Parse results ----
echo ""
echo "=== xfstests results ==="
PASSED=$(grep -c ' [0-9]*s$' "$RESULTS_DIR/output.log" 2>/dev/null || echo 0)
FAILED=$(grep -c '\[failed' "$RESULTS_DIR/output.log" 2>/dev/null || echo 0)
NOTRUN=$(grep -c '\[not run\]' "$RESULTS_DIR/output.log" 2>/dev/null || echo 0)
echo "Passed: $PASSED"
echo "Failed: $FAILED"
echo "Not run: $NOTRUN"

if [ "$FAILED" -gt 0 ]; then
    echo ""
    echo "Failed tests:"
    grep '\[failed' "$RESULTS_DIR/output.log" || true
fi

# Save results for report
cp "$RESULTS_DIR/output.log" "$SCRIPT_DIR/results/xfstests-latest.log" 2>/dev/null || true

# ---- Sanitizer check ----
check_dmesg || exit $FAIL

# ---- Verdict ----
if [ "$FAILED" -gt 0 ]; then
    echo ""
    echo "FAIL: $FAILED xfstests failures"
    echo "See: $RESULTS_DIR/output.log"
    exit $FAIL
fi

echo ""
echo "PASS: test_xfstests_p0 — $PASSED passed, $NOTRUN not run, 0 failed"
exit $PASS
