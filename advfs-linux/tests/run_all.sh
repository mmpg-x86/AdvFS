#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# run_all.sh — Execute all tests with tiered execution and timing
# Usage: ./run_all.sh [--phase1] [--phase2] [--all] [--skip-gate] [--verbose] [--fail-fast]
#
# Phases:
#   --phase1     Run Phase 1 (read-only) tests only (default if no phase flag)
#   --phase2     Run Phase 2 (read-write) tests only
#   --all        Run both phases
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SKIP_GATE=0; VERBOSE=0; FAIL_FAST=0
RUN_PHASE1=0; RUN_PHASE2=0

for arg in "$@"; do
	case "$arg" in
		--phase1)    RUN_PHASE1=1 ;;
		--phase2)    RUN_PHASE2=1 ;;
		--all)       RUN_PHASE1=1; RUN_PHASE2=1 ;;
		--skip-gate) SKIP_GATE=1 ;;
		--verbose)   VERBOSE=1 ;;
		--fail-fast) FAIL_FAST=1 ;;
		*) echo "Unknown: $arg"; exit 1 ;;
	esac
done

[ "$RUN_PHASE1" -eq 0 ] && [ "$RUN_PHASE2" -eq 0 ] && RUN_PHASE1=1

PASSED=0; FAILED=0; SKIPPED=0; TOTAL=0; FAILURES=""
if [ -d "/data-srv" ] && [ -w "/data-srv" ]; then
	mkdir -p "/data-srv/advfs-dev/results"
	RESULTS_DIR="/data-srv/advfs-dev/results/test-results-$$"
else
	RESULTS_DIR="/tmp/advfs-test-results-$$"
fi
mkdir -p "$RESULTS_DIR"

run_test() {
	local test="$1" test_path="$SCRIPT_DIR/$test"
	[ -f "$test_path" ] || { echo "  MISSING: $test"; return 0; }
	TOTAL=$((TOTAL + 1))
	echo -n "  $test ... "
	local start_ns exit_code=0
	start_ns=$(date +%s%N)
	if [ "$VERBOSE" -eq 1 ]; then
		echo ""; bash "$test_path" || exit_code=$?
	else
		bash "$test_path" > "$RESULTS_DIR/$test.log" 2>&1 || exit_code=$?
	fi
	local duration_ms=$(( ($(date +%s%N) - start_ns) / 1000000 ))
	case $exit_code in
		0)  echo "PASS (${duration_ms}ms)"; PASSED=$((PASSED + 1)) ;;
		77) echo "SKIP (${duration_ms}ms)"; SKIPPED=$((SKIPPED + 1)) ;;
		*)  echo "FAIL (${duration_ms}ms)"; FAILED=$((FAILED + 1)); FAILURES="$FAILURES $test"
			[ "$VERBOSE" -eq 0 ] && [ -f "$RESULTS_DIR/$test.log" ] && tail -3 "$RESULTS_DIR/$test.log" | sed 's/^/    /' ;;
	esac
	return $exit_code
}

run_tier() {
	local name="$1"; shift; local tier_fail=0
	echo "=== Tier: $name ==="
	for test in "$@"; do
		if [ "$SKIP_GATE" -eq 1 ]; then
			case "$test" in test_xfstests_*.sh|test_fsstress.sh)
				echo "  $test ... SKIPPED (--skip-gate)"; SKIPPED=$((SKIPPED+1)); continue ;; esac
		fi
		run_test "$test" || tier_fail=1
		[ "$tier_fail" -eq 1 ] && [ "$FAIL_FAST" -eq 1 ] && break
	done
	echo ""; return $tier_fail
}

echo "==============================="
echo "AdvFS Linux Module Test Suite"
echo "==============================="
echo ""

# Build tier always runs
T0_FAIL=0
run_tier "Build (fail -> skip all)" test_compat_build.sh test_insmod.sh || T0_FAIL=1

if [ "$T0_FAIL" -eq 1 ]; then
	echo "*** Build tier failed — skipping all ***"
else
	# ===== PHASE 1: Read-Only =====
	if [ "$RUN_PHASE1" -eq 1 ]; then
		echo "============ Phase 1: Read-Only ============"; echo ""
		run_tier "Module Lifecycle" test_reload_cycle.sh || true
		T2_FAIL=0
		run_tier "Mount (RO)" test_mount_ro.sh test_statfs.sh test_mount_corrupt_magic.sh test_mount_truncated.sh test_mount_bad_ods_version.sh test_mount_zero_image.sh || T2_FAIL=1
		if [ "$T2_FAIL" -eq 1 ]; then
			echo "*** Mount tier failed — skipping P1 content/stress ***"
		else
			run_tier "Content (RO)" test_stat_inode.sh test_symlink.sh test_ls_root.sh test_readdir_large.sh test_deep_directory.sh test_cat_file.sh test_cat_large.sh test_cat_sparse.sh || true
			run_tier "BMTR_FS_STAT" test_real_mode.sh test_real_timestamps.sh test_file_type_from_attr.sh test_nlink.sh test_no_data_probe.sh || true
			run_tier "Robustness" test_inode_invalid_tag.sh || true
			run_tier "Stress (RO)" test_evict_inode.sh test_mount_umount_cycle.sh test_concurrent_read.sh || true
			run_tier "Gate (P1)" test_xfstests_p0.sh || true
		fi
	fi

	# ===== PHASE 2: Read-Write =====
	if [ "$RUN_PHASE2" -eq 1 ]; then
		echo ""; echo "============ Phase 2: Read-Write ============"; echo ""

		# LOCKDEP enablement check (prerequisite for P2 locking verification)
		run_tier "LOCKDEP Check" test_lockdep_check.sh || true

		TW_FAIL=0
		run_tier "Write (2.1: iomap)" test_write_overwrite.sh test_write_append.sh test_write_large.sh test_write_mmap.sh test_odirect.sh || TW_FAIL=1

		if [ "$TW_FAIL" -eq 1 ]; then
			echo "*** Write tier failed — skipping P2 alloc/dir/sync ***"
		else
			run_tier "Allocation (2.2)" test_extend_file.sh test_fill_disk.sh test_new_extent.sh test_fallocate.sh || true
			run_tier "Journal (2.3)" test_journal_exists.sh test_crash_write.sh test_journal_replay.sh test_dmlogwrites.sh || true
			run_tier "Dir Mutation (2.4)" test_create_file.sh test_mkdir.sh test_unlink.sh test_rmdir.sh test_rename.sh test_rename_overwrite.sh test_link.sh test_symlink_create.sh test_create_many.sh test_truncate.sh test_truncate_grow.sh || true
			run_tier "Attributes (2.4)" test_chmod.sh test_chown.sh test_timestamps.sh || true
			run_tier "Sync (2.5)" test_fsync.sh test_sync_remount.sh || true
			run_tier "Locking (R1-R8)" test_lock_r1_journal_alloc.sh test_lock_r4_seqcount.sh test_lock_r5_r6_writeback.sh test_lock_r7_page_mkwrite.sh || true
			run_tier "Stress (P2)" test_concurrent_write.sh || true
			run_tier "Gate (P2)" test_fsstress.sh test_xfstests_p1.sh || true
		fi
	fi
fi

echo "==============================="
LABEL=""
[ "$RUN_PHASE1" -eq 1 ] && LABEL="P1"
[ "$RUN_PHASE2" -eq 1 ] && LABEL="${LABEL:+$LABEL+}P2"
echo "Results ($LABEL): $PASSED passed, $FAILED failed, $SKIPPED skipped, $TOTAL total"
[ $FAILED -gt 0 ] && { echo "Failures:$FAILURES"; exit 1; }
[ "$VERBOSE" -eq 0 ] && rm -rf "$RESULTS_DIR"
exit 0
