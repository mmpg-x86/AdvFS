#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_insmod.sh — Verify advfs module loads and unloads cleanly
# Phase 1 Step 1.0 — module load/unload
# TDD: This test is written BEFORE the module exists.
#
# Per review: now sources helpers.sh for consistent dmesg checks.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
# shellcheck source=helpers.sh
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT

echo "Building module..."
if [ ! -d "$MODULE_DIR" ]; then
	echo "FAIL: module source directory not found: $MODULE_DIR"
	exit $FAIL
fi

make -C "/lib/modules/$(uname -r)/build" M="$MODULE_DIR" modules 2>&1 \
	|| { echo "FAIL: module build failed"; exit $FAIL; }

if [ ! -f "$MODULE_DIR/${MODULE_NAME}.ko" ]; then
	echo "FAIL: ${MODULE_NAME}.ko not produced"
	exit $FAIL
fi

echo "Checking module metadata..."
if ! modinfo "$MODULE_DIR/${MODULE_NAME}.ko" | grep -q "license:.*GPL"; then
	echo "FAIL: module not GPL-licensed"
	exit $FAIL
fi

echo "Loading module..."
save_dmesg_pos

sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" \
	|| { echo "FAIL: insmod failed"; exit $FAIL; }

lsmod | grep "$MODULE_NAME" >/dev/null \
	|| { echo "FAIL: module not in lsmod"; exit $FAIL; }

check_dmesg || exit $FAIL

echo "Unloading module..."
sudo rmmod "$MODULE_NAME" \
	|| { echo "FAIL: rmmod failed"; exit $FAIL; }

check_dmesg || exit $FAIL

echo "PASS: test_insmod"
exit $PASS
