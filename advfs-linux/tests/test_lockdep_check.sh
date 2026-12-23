#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# test_lockdep_check.sh — Verify LOCKDEP is enabled in the test kernel
# Phase 2 prerequisite — without CONFIG_LOCKDEP, lock ordering is unverified
# TDD: This test should PASS on the debug kernel, SKIP on production kernel.
#
# Per review: if the kernel doesn't have CONFIG_LOCKDEP=y, all the carefully
# designed lock ordering (R1-R8) is unverified at runtime. LOCKDEP can only
# catch violations it sees. This test goes first in Phase 2.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

trap default_cleanup EXIT
save_dmesg_pos

echo "Checking LOCKDEP enablement..."

# Method 1: /proc/lockdep exists only if CONFIG_LOCKDEP=y
if [ -f /proc/lockdep ]; then
	echo "  /proc/lockdep exists — LOCKDEP enabled"
	LOCKDEP_CHAINS=$(wc -l < /proc/lockdep)
	echo "  Lock dependency chains: $LOCKDEP_CHAINS"
else
	echo "FAIL: /proc/lockdep not found — CONFIG_LOCKDEP not enabled"
	echo "  Phase 2 lock ordering rules R1-R8 cannot be verified at runtime"
	echo "  Boot the 6.12.76-advfs-debug kernel (CONFIG_LOCKDEP=y)"
	exit $FAIL
fi

# Method 2: Check /proc/lockdep_stats for active tracking
if [ -f /proc/lockdep_stats ]; then
	echo "  LOCKDEP stats:"
	grep -E "lock-classes|direct dependencies|all direct" /proc/lockdep_stats \
		| sed 's/^/    /'
fi

# Method 3: Verify KASAN is also enabled (recommended for Phase 2)
if [ -f /sys/kernel/debug/kasan/report_enabled ]; then
	echo "  KASAN: enabled"
else
	echo "  KASAN: not detected (recommended for Phase 2)"
fi

check_dmesg || exit $FAIL
echo "PASS: test_lockdep_check (LOCKDEP enabled)"
exit $PASS
