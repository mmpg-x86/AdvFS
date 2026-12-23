# Tests: Log Record Interleaving Fix + Concurrent FTX Validation

**Purpose:** Verify that the log interleaving fix works under concurrent
transaction commits. These tests specifically exercise multi-threaded
FTX workloads that would trigger the bug before the fix.

**Usage:** `Read planning/kernel_impl/41_fix_log_interleave_tests_prompt.md and follow the instructions.`

**IMPORTANT:** Do NOT modify kernel source code. Test scripts only.

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b tests/fix-log-interleave main
# Test scripts only.
```

## Context

Ext4 Reviewer found that concurrent `ftx_done` calls interleave log records
because `log_lock` was acquired per-record, not per-commit. The fix
holds `log_lock` across the entire commit (all records + commit marker
+ flush). These tests verify the fix works and doesn't regress.

## Tests to Write

All in `tests/linux-module/`. Standard template with helpers.

---

### 1. `test_concurrent_ftx_commits.sh` — Parallel writes don't corrupt log

The core test for this fix. Two (or more) background processes writing
to different files simultaneously. Each write triggers `ftx_done` for
write_inode. Under the old code, their records interleave. Under the
fix, each commit is atomic.

```bash
#!/usr/bin/env bash
# test_concurrent_ftx_commits.sh — Parallel FTX commits don't interleave
# Two background writers + crash simulate → recovery → verify consistency
# FAIL = advfsdb verify fails OR data corruption after recovery
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# Two parallel write streams (each triggers FTX commits)
(
    for i in $(seq 1 200); do
        echo "stream-A-$i" | sudo tee "$MOUNT_POINT/file_a.txt" > /dev/null 2>&1
    done
) &
PID_A=$!

(
    for i in $(seq 1 200); do
        echo "stream-B-$i" | sudo tee "$MOUNT_POINT/file_b.txt" > /dev/null 2>&1
    done
) &
PID_B=$!

wait $PID_A $PID_B
sync

# Both files should have their last value
CONTENT_A=$(cat "$MOUNT_POINT/file_a.txt")
CONTENT_B=$(cat "$MOUNT_POINT/file_b.txt")
echo "file_a: '$CONTENT_A'"
echo "file_b: '$CONTENT_B'"

[ "$CONTENT_A" = "stream-A-200" ] \
    || { echo "FAIL: file_a wrong content"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
[ "$CONTENT_B" = "stream-B-200" ] \
    || { echo "FAIL: file_b wrong content"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount verify
A_MD5=$(md5sum "$MOUNT_POINT/file_a.txt" | awk '{print $1}')
B_MD5=$(md5sum "$MOUNT_POINT/file_b.txt" | awk '{print $1}')
verify_after_remount "$LOOPDEV" "file_a.txt" "$A_MD5" || exit $FAIL

# Re-setup for file_b check (verify_after_remount leaves fs unmounted)
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount for file_b"; teardown_loop "$LOOPDEV"; exit $FAIL; }
B_MD5_REMOUNT=$(md5sum "$MOUNT_POINT/file_b.txt" | awk '{print $1}')
[ "$B_MD5_REMOUNT" = "$B_MD5" ] \
    || { echo "FAIL: file_b changed after remount"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
sudo umount "$MOUNT_POINT"

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after concurrent commits"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_ftx_commits — 2x200 parallel writes, data consistent"
exit $PASS
```

---

### 2. `test_concurrent_create_delete.sh` — Parallel create+delete don't corrupt

More complex: one stream creates files, another deletes them. Both go
through FTX (create = tag_alloc + mcell_alloc + dir_insert, delete =
dir_remove + tag_free). These are multi-record transactions that must
not interleave with each other.

```bash
#!/usr/bin/env bash
# test_concurrent_create_delete.sh — Parallel create+delete under FTX
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# Stream A: create files
(
    for i in $(seq 1 100); do
        sudo touch "$MOUNT_POINT/conc_$i.txt" 2>/dev/null
        echo "data-$i" | sudo tee "$MOUNT_POINT/conc_$i.txt" > /dev/null 2>&1
    done
) &
PID_CREATE=$!

# Stream B: delete files (with delay to let creates get ahead)
(
    sleep 1
    for i in $(seq 1 50); do
        sudo rm -f "$MOUNT_POINT/conc_$i.txt" 2>/dev/null
        sleep 0.05
    done
) &
PID_DELETE=$!

wait $PID_CREATE $PID_DELETE
sync

# Count surviving files
REMAINING=$(ls "$MOUNT_POINT"/conc_*.txt 2>/dev/null | wc -l)
echo "Files remaining: $REMAINING (expected ~50-100)"

sudo umount "$MOUNT_POINT"

# The key gate: advfsdb verify must pass
# If log records were interleaved, recovery would misassign redo/undo
# and leave inconsistent state
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after concurrent create+delete"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount verify
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
REMOUNT_COUNT=$(ls "$MOUNT_POINT"/conc_*.txt 2>/dev/null | wc -l)
echo "After remount: $REMOUNT_COUNT files (was $REMAINING)"

# Each surviving file should be fully intact (not partial)
PARTIAL=0
for f in "$MOUNT_POINT"/conc_*.txt; do
    [ -f "$f" ] || continue
    CONTENT=$(cat "$f" 2>/dev/null || echo "")
    if [ -z "$CONTENT" ]; then
        echo "PARTIAL: $(basename $f) exists but empty"
        PARTIAL=$((PARTIAL + 1))
    fi
done

if [ "$PARTIAL" -gt 0 ]; then
    echo "FAIL: $PARTIAL files in partial state"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_create_delete — $REMAINING files, 0 partial, verify clean"
exit $PASS
```

---

### 3. `test_concurrent_crash_recovery.sh` — Concurrent writes + crash + recovery

The ultimate test: two parallel write streams, crash mid-flight, recover,
verify consistency. This is what Phase 3.4 fsstress would do.

```bash
#!/usr/bin/env bash
# test_concurrent_crash_recovery.sh — Concurrent FTX + crash + recovery
# Two streams write in parallel. Crash (loop detach). Recover. Verify.
# FAIL = advfsdb verify fails, partial files, or KASAN
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 128m || exit $FAIL
build_and_load || exit $FAIL

# Phase 1: clean mount, establish baseline
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Write synced baseline
echo "baseline" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
sync

# Phase 2: two parallel streams + crash
(
    for i in $(seq 1 100); do
        sudo touch "$MOUNT_POINT/crash_a_$i.txt" 2>/dev/null
        echo "a-$i" | sudo tee "$MOUNT_POINT/crash_a_$i.txt" > /dev/null 2>&1
    done
) &
PID_A=$!

(
    for i in $(seq 1 100); do
        sudo touch "$MOUNT_POINT/crash_b_$i.txt" 2>/dev/null
        echo "b-$i" | sudo tee "$MOUNT_POINT/crash_b_$i.txt" > /dev/null 2>&1
    done
) &
PID_B=$!

# Let streams run for 2 seconds then crash
sleep 2
kill $PID_A $PID_B 2>/dev/null
wait $PID_A $PID_B 2>/dev/null

# Crash: lazy umount + loop detach
sudo umount -l "$MOUNT_POINT" 2>/dev/null
sudo losetup -d "$LOOPDEV" 2>/dev/null
sleep 1

# Phase 3: recover and verify
save_dmesg_pos
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
if ! sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
    sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
        || { echo "FAIL: mount after crash"; sudo losetup -d "$LOOPDEV"; exit $FAIL; }
fi

DMESG_NEW=$(get_new_dmesg)
echo "Recovery messages:"
echo "$DMESG_NEW" | grep -iE 'advfs.*recovery|advfs.*replay|advfs.*dirty' | head -5

# Baseline must survive
if [ -f "$MOUNT_POINT/hello.txt" ]; then
    CONTENT=$(cat "$MOUNT_POINT/hello.txt")
    echo "hello.txt: '$CONTENT'"
    [ "$CONTENT" = "baseline" ] \
        || { echo "FAIL: baseline corrupted"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }
else
    echo "FAIL: hello.txt missing (synced baseline)"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Concurrent files: some survive, some don't (both OK)
A_COUNT=$(ls "$MOUNT_POINT"/crash_a_*.txt 2>/dev/null | wc -l)
B_COUNT=$(ls "$MOUNT_POINT"/crash_b_*.txt 2>/dev/null | wc -l)
echo "Stream A survived: $A_COUNT, Stream B survived: $B_COUNT"

# Check for partial state (atomicity gate)
PARTIAL=0
for f in "$MOUNT_POINT"/crash_*.txt; do
    [ -f "$f" ] || continue
    CONTENT=$(cat "$f" 2>/dev/null || echo "")
    if [ -z "$CONTENT" ]; then
        PARTIAL=$((PARTIAL + 1))
    fi
done
echo "Partial files: $PARTIAL"

if [ "$PARTIAL" -gt 0 ]; then
    echo "FAIL: $PARTIAL files in partial state after concurrent crash recovery"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"

# advfsdb verify: THE KEY GATE
# If records were interleaved, recovery would misassign them →
# wrong redo/undo → corruption here
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after concurrent crash recovery"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "advfsdb verify: CLEAN"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_crash_recovery"
exit $PASS
```

---

### 4. `test_concurrent_4thread.sh` — 4-thread write stress (Phase 3.4 preview)

Preview of the Phase 3.4 fsstress gate. Four parallel streams of
mixed operations:

```bash
#!/usr/bin/env bash
# test_concurrent_4thread.sh — 4-thread mixed workload (fsstress preview)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 256m no || exit $FAIL

# 4 parallel streams, each doing create+write+delete
for stream in A B C D; do
    (
        for i in $(seq 1 100); do
            sudo touch "$MOUNT_POINT/${stream}_$i.txt" 2>/dev/null
            echo "${stream}-data-$i" | sudo tee "$MOUNT_POINT/${stream}_$i.txt" > /dev/null 2>&1
            # Delete every other file
            [ $((i % 2)) -eq 0 ] && sudo rm -f "$MOUNT_POINT/${stream}_$((i-1)).txt" 2>/dev/null
        done
    ) &
done
wait
sync

# Count results
TOTAL=$(ls "$MOUNT_POINT"/*.txt 2>/dev/null | wc -l)
echo "Total files after 4-thread stress: $TOTAL"

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after 4-thread stress"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount verify
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
REMOUNT_TOTAL=$(ls "$MOUNT_POINT"/*.txt 2>/dev/null | wc -l)
echo "After remount: $REMOUNT_TOTAL files (was $TOTAL)"

# Spot check content
SPOT_OK=0
for stream in A B C D; do
    f="$MOUNT_POINT/${stream}_100.txt"
    if [ -f "$f" ]; then
        CONTENT=$(cat "$f")
        [ "$CONTENT" = "${stream}-data-100" ] && SPOT_OK=$((SPOT_OK + 1))
    fi
done
echo "Spot check: $SPOT_OK/4 streams have correct last file"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_concurrent_4thread — $TOTAL files, verify clean"
exit $PASS
```

---

### 5. `test_lockdep_concurrent_commits.sh` — LOCKDEP under concurrent load

The fix holds `log_lock` for longer (entire commit vs per-record).
Verify no LOCKDEP violations under concurrent workload:

```bash
#!/usr/bin/env bash
# test_lockdep_concurrent_commits.sh — LOCKDEP clean under concurrent FTX
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# 4 parallel write streams
for stream in 1 2 3 4; do
    (
        for i in $(seq 1 100); do
            echo "s${stream}-$i" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null 2>&1
            sudo touch "$MOUNT_POINT/lock_${stream}_$i.txt" 2>/dev/null
            sudo rm -f "$MOUNT_POINT/lock_${stream}_$((i > 20 ? i-20 : 0)).txt" 2>/dev/null
        done
    ) &
done
wait
sync

sudo umount "$MOUNT_POINT"

DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE 'possible.*circular.*locking|inconsistent.*lock.*state'; then
    echo "FAIL: LOCKDEP violation under concurrent FTX"
    echo "$DMESG_NEW" | grep -iE 'possible|inconsistent' -B2 -A20 | head -80
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_lockdep_concurrent_commits — 4 streams, zero LOCKDEP"
exit $PASS
```

---

## Commit

```
tests: add concurrent FTX commit tests for log interleaving fix

New tests:
- test_concurrent_ftx_commits.sh: 2x200 parallel writes, data consistent
- test_concurrent_create_delete.sh: parallel create+delete, no partial state
- test_concurrent_crash_recovery.sh: concurrent writes + crash + recovery
- test_concurrent_4thread.sh: 4-thread mixed workload (Phase 3.4 preview)
- test_lockdep_concurrent_commits.sh: LOCKDEP under 4-stream concurrent FTX

These exercise the log interleaving fix (Ext4 Reviewer R2 finding). Before the fix,
concurrent ftx_done calls interleaved records on disk, causing recovery to
misassign records to wrong transactions.

```

Branch: `tests/fix-log-interleave`
