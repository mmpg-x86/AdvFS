#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_compat_build.sh — Verify lib/advfs/ + compat header + Kbuild all work
# Phase 1 Step 1.0 — kernel-compatible library build
# TDD: Written BEFORE kernel implementation exists.
#
# Per review: removed -D__KERNEL__ with host GCC.
# Split into: (1) userspace still compiles, (2) Kbuild works.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

LIB_DIR="$REPO_ROOT/lib/advfs"
INCLUDE_DIR="$REPO_ROOT/include"
COMPAT_HEADER="$INCLUDE_DIR/advfs/advfs_compat.h"

echo "Checking advfs_compat.h exists..."
if [ ! -f "$COMPAT_HEADER" ]; then
	echo "FAIL: advfs_compat.h not found at $COMPAT_HEADER"
	exit $FAIL
fi

echo "Verifying userspace compilation not broken by compat header..."
FAIL_COUNT=0
for src in "$LIB_DIR"/*.c; do
	[ -f "$src" ] || continue
	base=$(basename "$src")
	if ! gcc -I"$INCLUDE_DIR" -I"$LIB_DIR/include" \
		-Wall -Werror -fsyntax-only "$src" 2>&1; then
		echo "  FAIL: $base broken in userspace mode"
		FAIL_COUNT=$((FAIL_COUNT + 1))
	fi
done
if [ "$FAIL_COUNT" -gt 0 ]; then
	echo "FAIL: $FAIL_COUNT lib/advfs/ sources broken by compat header"
	exit $FAIL
fi

echo "Checking advfs_compat.h compiles standalone..."
if ! gcc -fsyntax-only -Wall -Werror -I"$INCLUDE_DIR" "$COMPAT_HEADER" 2>&1; then
	echo "FAIL: advfs_compat.h does not compile standalone"
	exit $FAIL
fi

echo "Building module under Kbuild (the real test)..."
if [ ! -d "$MODULE_DIR" ]; then
	echo "FAIL: module source directory not found: $MODULE_DIR"
	exit $FAIL
fi
make -C "/lib/modules/$(uname -r)/build" M="$MODULE_DIR" modules 2>&1 \
	|| { echo "FAIL: module Kbuild failed"; exit $FAIL; }
if [ ! -f "$MODULE_DIR/${MODULE_NAME}.ko" ]; then
	echo "FAIL: ${MODULE_NAME}.ko not produced"
	exit $FAIL
fi

echo "Checking module metadata..."
modinfo "$MODULE_DIR/${MODULE_NAME}.ko" | grep -q "license:.*GPL" \
	|| { echo "FAIL: module not GPL-licensed"; exit $FAIL; }

# Per review R5: verify vermagic matches running kernel (catches stale builds
# on dual-kernel VM with debug+clean kernels)
VERMAGIC=$(modinfo -F vermagic "$MODULE_DIR/${MODULE_NAME}.ko" | awk '{print $1}')
RUNNING=$(uname -r)
echo "Module vermagic: $VERMAGIC, running kernel: $RUNNING"
if [ "$VERMAGIC" != "$RUNNING" ]; then
	echo "FAIL: module built for $VERMAGIC but running $RUNNING"
	exit $FAIL
fi

check_dmesg || exit $FAIL
echo "PASS: test_compat_build"
exit $PASS
