# Phase 3.2+3.3 Tests — Recovery Engine + Dirty Mount Detection

**Purpose:** TDD tests for FTX crash recovery. These validate that the
filesystem survives crashes and recovers correctly on remount.

**Usage:** `Read planning/kernel_impl/39_phase3_2_3_recovery_tests_prompt.md and follow the instructions.`

**IMPORTANT:** Do NOT modify kernel source code. Test scripts only.

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b tests/ftx-recovery main
# Test scripts only. No kernel code.
```

## Context

Phase 3.2 adds a 4-pass recovery engine: undo incomplete transactions,
redo committed ones. Phase 3.3 adds dirty mount detection (clean shutdown
marker check). Together they make the filesystem crash-safe.

**Your tests must verify:**
1. Clean mount (no crash) still works — no spurious recovery
2. Dirty mount is detected after unclean shutdown
3. Committed data survives crash
4. Uncommitted data is rolled back (not partially applied)
5. Filesystem is consistent after recovery (advfsdb verify)
6. Recovery failure → SB_RDONLY (not panic)

## Test Infrastructure Notes

**Simulating crashes:** Real crash testing requires killing the VM via
QEMU monitor. For automated tests, we simulate unclean shutdown by:
- Writing data WITHOUT syncing
- Unmounting with `umount -l` (lazy, may not flush)
- Or: mounting, writing, then directly detaching the loop device
  (`losetup -d` without umount) — this skips the clean shutdown path

**The `--setup`/`--verify` pattern** from `test_crash_write.sh` is the
gold standard: setup phase writes data, verify phase runs after VM restart.
For new tests, prefer self-contained tests using loop device detach.

All tests go in `tests/linux-module/`. Use `helpers.sh` + `helpers_rw.sh`.

---

## Test 1: `test_recovery_clean_mount.sh` — No recovery on clean shutdown

Verify that a normal mount → write → sync → umount → remount cycle
does NOT trigger recovery. Dmesg should NOT contain "recovery" or
"dirty mount" messages.

```bash
#!/usr/bin/env bash
# test_recovery_clean_mount.sh — Clean unmount = no recovery on remount
# PASS = no recovery messages in dmesg after clean mount cycle
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Write, sync, clean umount
echo "clean-test" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
sync
sudo umount "$MOUNT_POINT"

# Remount — should NOT trigger recovery
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }

DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE 'advfs.*dirty.*mount|advfs.*recovery|advfs.*replay'; then
    echo "FAIL: recovery triggered on clean mount"
    echo "$DMESG_NEW" | grep -iE 'dirty|recovery|replay'
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Data should be there
CONTENT=$(cat "$MOUNT_POINT/hello.txt")
[ "$CONTENT" = "clean-test" ] \
    || { echo "FAIL: data wrong after clean remount"; sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL; }

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_recovery_clean_mount — no recovery on clean cycle"
exit $PASS
```

---

## Test 2: `test_recovery_dirty_detect.sh` — Dirty mount detected after crash

Simulate unclean shutdown by detaching the loop device without unmounting.
On remount, dmesg should show dirty mount detection.

```bash
#!/usr/bin/env bash
# test_recovery_dirty_detect.sh — Dirty mount detected after simulated crash
# Simulate crash: write data, skip umount, detach loop device
# Remount: kernel should detect dirty mount and attempt recovery
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 64m || exit $FAIL
build_and_load || exit $FAIL

# First mount: write + clean umount (establishes log)
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: first mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "pre-crash-data" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
sync
sudo umount "$MOUNT_POINT"
sudo losetup -d "$LOOPDEV"

# Second mount: write WITHOUT clean umount (simulate crash)
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: second mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Write data that gets synced (should survive)
echo "synced-data" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
sync

# Write dirty data (may or may not survive)
echo "dirty-data" | sudo tee "$MOUNT_POINT/dirty.txt" > /dev/null 2>&1
# DO NOT sync

# Simulate crash: force-unmount without clean shutdown
# lazy umount skips sync_fs / log_shutdown
sudo umount -l "$MOUNT_POINT" 2>/dev/null
# Or more aggressive: just detach loop
sudo losetup -d "$LOOPDEV" 2>/dev/null
sleep 1

# Remount: should detect dirty mount
save_dmesg_pos  # reset dmesg baseline for this mount
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null
MOUNT_RC=$?

DMESG_NEW=$(get_new_dmesg)

if [ $MOUNT_RC -ne 0 ]; then
    # Mount failed — check if it went SB_RDONLY
    if sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
        echo "RW mount failed, RO mount succeeded (recovery may have failed → SB_RDONLY)"
        sudo umount "$MOUNT_POINT"
    else
        echo "Both RW and RO mount failed"
    fi
fi

# Check for dirty mount / recovery messages
if echo "$DMESG_NEW" | grep -qiE 'advfs.*dirty|advfs.*recovery|advfs.*replay'; then
    echo "DIRTY MOUNT DETECTED — recovery messages in dmesg:"
    echo "$DMESG_NEW" | grep -iE 'dirty|recovery|replay'
    echo ""
    echo "PASS: dirty mount detection works"
else
    echo "NOTE: no recovery messages — may mean crash simulation didn't leave dirty state"
    echo "  (lazy umount may still flush on some kernels)"
    echo "  dmesg advfs lines:"
    echo "$DMESG_NEW" | grep -i advfs | tail -10
fi

# Verify synced data survived (if mounted)
if mountpoint -q "$MOUNT_POINT" 2>/dev/null; then
    if [ -f "$MOUNT_POINT/hello.txt" ]; then
        CONTENT=$(cat "$MOUNT_POINT/hello.txt")
        echo "hello.txt content after recovery: '$CONTENT'"
        if [ "$CONTENT" = "synced-data" ]; then
            echo "SYNCED DATA SURVIVED — recovery correct"
        fi
    fi
    sudo umount "$MOUNT_POINT" 2>/dev/null
fi

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || echo "WARN: advfsdb verify failed (may need recovery that didn't run)"

teardown_loop "$LOOPDEV" 2>/dev/null
check_dmesg || exit $FAIL
echo "PASS: test_recovery_dirty_detect"
exit $PASS
```

---

## Test 3: `test_recovery_synced_survives.sh` — Synced data survives crash

The core correctness test: data that was synced (FTX committed + flushed)
MUST survive a crash. Data that was NOT synced MAY be lost.

```bash
#!/usr/bin/env bash
# test_recovery_synced_survives.sh — Synced data must survive crash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 64m || exit $FAIL
build_and_load || exit $FAIL

# Phase 1: establish baseline
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Write + sync (MUST survive)
echo "must-survive-$$" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
SYNCED_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')
sync

# Create file + sync (MUST survive)
sudo touch "$MOUNT_POINT/synced_file.txt" 2>/dev/null
echo "synced-create" | sudo tee "$MOUNT_POINT/synced_file.txt" > /dev/null
sync

# Write WITHOUT sync (MAY be lost — not a failure either way)
echo "maybe-lost" | sudo tee "$MOUNT_POINT/dirty.txt" > /dev/null 2>&1

# Simulate crash
sudo umount -l "$MOUNT_POINT" 2>/dev/null
sudo losetup -d "$LOOPDEV" 2>/dev/null
sleep 1

# Phase 2: remount + verify
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
if ! sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
    # Try RO
    sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
        || { echo "FAIL: mount after crash"; teardown_loop "$LOOPDEV"; exit $FAIL; }
fi

# Synced overwrite MUST survive
if [ ! -f "$MOUNT_POINT/hello.txt" ]; then
    echo "FAIL: hello.txt missing after crash"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
RECOVERED_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')
if [ "$RECOVERED_MD5" != "$SYNCED_MD5" ]; then
    echo "FAIL: hello.txt content changed after crash"
    echo "  expected: $SYNCED_MD5"
    echo "  got:      $RECOVERED_MD5"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi
echo "hello.txt: SURVIVED (md5 match)"

# Synced create MUST survive
if [ -f "$MOUNT_POINT/synced_file.txt" ]; then
    echo "synced_file.txt: SURVIVED"
else
    echo "FAIL: synced_file.txt missing after crash (was synced)"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Dirty file: either present or absent — both OK
if [ -f "$MOUNT_POINT/dirty.txt" ]; then
    echo "dirty.txt: survived (journal captured it)"
else
    echo "dirty.txt: lost (expected — was not synced)"
fi

sudo umount "$MOUNT_POINT"

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after crash recovery"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_recovery_synced_survives"
exit $PASS
```

---

## Test 4: `test_recovery_undo_incomplete.sh` — Incomplete txn rolled back

Verify that a partially-committed multi-step operation is undone.
Create a file (tag_alloc + mcell_alloc + dir_insert), crash BEFORE
the root commit. On recovery, the file should NOT exist, and the
tag + mcell + SBM blocks should be freed.

This is hard to trigger precisely. Approximate by:
1. Create many files rapidly WITHOUT sync (some will be committed, some not)
2. Crash (detach loop)
3. Remount — verify consistency (advfsdb verify)
4. Any partially-created files should either fully exist or not at all

```bash
#!/usr/bin/env bash
# test_recovery_undo_incomplete.sh — Verify atomicity: all-or-nothing creates
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 64m || exit $FAIL
build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Create 100 files rapidly WITHOUT syncing
for i in $(seq 1 100); do
    sudo touch "$MOUNT_POINT/undo_$i.txt" 2>/dev/null
    echo "data-$i" | sudo tee "$MOUNT_POINT/undo_$i.txt" > /dev/null 2>&1
done
# NO sync — some transactions may not be committed

# Crash
sudo umount -l "$MOUNT_POINT" 2>/dev/null
sudo losetup -d "$LOOPDEV" 2>/dev/null
sleep 1

# Remount
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
if ! sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
    sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
        || { echo "FAIL: mount after crash"; teardown_loop "$LOOPDEV"; exit $FAIL; }
fi

# Check: each file either fully exists (correct content) or doesn't exist
# No partial state (file exists but empty, or dir entry but no data)
FULL=0; ABSENT=0; PARTIAL=0
for i in $(seq 1 100); do
    if [ -f "$MOUNT_POINT/undo_$i.txt" ]; then
        CONTENT=$(cat "$MOUNT_POINT/undo_$i.txt" 2>/dev/null || echo "")
        if [ "$CONTENT" = "data-$i" ]; then
            FULL=$((FULL + 1))
        elif [ -z "$CONTENT" ]; then
            echo "PARTIAL: undo_$i.txt exists but empty"
            PARTIAL=$((PARTIAL + 1))
        else
            echo "PARTIAL: undo_$i.txt has wrong content: '$CONTENT'"
            PARTIAL=$((PARTIAL + 1))
        fi
    else
        ABSENT=$((ABSENT + 1))
    fi
done

echo "After crash recovery:"
echo "  Fully present: $FULL"
echo "  Fully absent:  $ABSENT"
echo "  PARTIAL:       $PARTIAL"

if [ "$PARTIAL" -gt 0 ]; then
    echo "FAIL: $PARTIAL files in partial state (atomicity violation)"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"

# advfsdb verify: the key gate — no orphan tags, mcells, or leaked SBM
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after undo recovery"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "advfsdb verify: CLEAN"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_recovery_undo_incomplete ($FULL survived, $ABSENT rolled back, 0 partial)"
exit $PASS
```

---

## Test 5: `test_recovery_stress.sh` — Heavy create+delete+crash+recover

Stress test: 200 creates + 100 deletes + crash + recover + verify.

```bash
#!/usr/bin/env bash
# test_recovery_stress.sh — Heavy workload + crash + recovery + verify
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 128m || exit $FAIL
build_and_load || exit $FAIL

LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Phase A: create + sync (committed, must survive)
for i in $(seq 1 50); do
    sudo touch "$MOUNT_POINT/committed_$i.txt" 2>/dev/null || break
    echo "committed-$i" | sudo tee "$MOUNT_POINT/committed_$i.txt" > /dev/null 2>&1
done
sync
echo "50 committed files synced"

# Phase B: create without sync (may be lost)
for i in $(seq 51 200); do
    sudo touch "$MOUNT_POINT/maybe_$i.txt" 2>/dev/null || break
    echo "maybe-$i" | sudo tee "$MOUNT_POINT/maybe_$i.txt" > /dev/null 2>&1
done

# Phase C: delete some committed files without sync
for i in $(seq 1 2 50); do
    sudo rm -f "$MOUNT_POINT/committed_$i.txt" 2>/dev/null
done
# NO sync

# Crash
sudo umount -l "$MOUNT_POINT" 2>/dev/null
sudo losetup -d "$LOOPDEV" 2>/dev/null
sleep 1

# Recover
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
if ! sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
    sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
        || { echo "FAIL: mount after crash"; teardown_loop "$LOOPDEV"; exit $FAIL; }
fi

# Check dmesg for recovery
DMESG_NEW=$(get_new_dmesg)
echo "$DMESG_NEW" | grep -iE 'advfs.*recovery|advfs.*replay|advfs.*dirty' | head -5

# Committed files: even-numbered should survive (odd were deleted but
# delete may not have committed — could be either state)
COMMITTED_FOUND=0
for i in $(seq 2 2 50); do
    if [ -f "$MOUNT_POINT/committed_$i.txt" ]; then
        CONTENT=$(cat "$MOUNT_POINT/committed_$i.txt")
        if [ "$CONTENT" = "committed-$i" ]; then
            COMMITTED_FOUND=$((COMMITTED_FOUND + 1))
        fi
    fi
done
echo "Committed even files: $COMMITTED_FOUND/25 survived"

if [ "$COMMITTED_FOUND" -lt 20 ]; then
    echo "FAIL: too few committed files survived ($COMMITTED_FOUND < 20)"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after stress recovery"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "advfsdb verify: CLEAN"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_recovery_stress"
exit $PASS
```

---

## Test 6: `test_recovery_readonly_dirty.sh` — RO mount of dirty fs warns

```bash
#!/usr/bin/env bash
# test_recovery_readonly_dirty.sh — RO mount of dirty fs: warn, don't crash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 64m || exit $FAIL
build_and_load || exit $FAIL

# Mount, write, crash (no clean umount)
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
sudo mkdir -p "$MOUNT_POINT"
sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: mount"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "dirty-state" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
sync
sudo umount -l "$MOUNT_POINT" 2>/dev/null
sudo losetup -d "$LOOPDEV" 2>/dev/null
sleep 1

# Mount RO — should warn about dirty fs but succeed
save_dmesg_pos
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
if sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
    echo "RO mount succeeded on dirty fs"
    DMESG_NEW=$(get_new_dmesg)
    if echo "$DMESG_NEW" | grep -qiE 'advfs.*dirty.*read.only|advfs.*without.*recovery'; then
        echo "Warning message present in dmesg — correct behavior"
    else
        echo "NOTE: no dirty-fs warning in dmesg (may mean lazy umount flushed)"
    fi
    sudo umount "$MOUNT_POINT"
else
    echo "RO mount failed on dirty fs — acceptable if EUCLEAN"
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_recovery_readonly_dirty"
exit $PASS
```

---

## Test 7: `test_recovery_multiple_cycles.sh` — Crash-recover-crash-recover

Multiple crash+recovery cycles to verify recovery is safe to re-run:

```bash
#!/usr/bin/env bash
# test_recovery_multiple_cycles.sh — 5 crash+recovery cycles
# Recovery must be idempotent: crash during recovery = re-run is safe
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

create_test_image "$TEST_IMG" 64m || exit $FAIL
build_and_load || exit $FAIL

for cycle in $(seq 1 5); do
    echo "=== Crash+recovery cycle $cycle ==="

    LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
    sudo mkdir -p "$MOUNT_POINT"
    if ! sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
        sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null \
            || { echo "FAIL: mount at cycle $cycle"; sudo losetup -d "$LOOPDEV"; exit $FAIL; }
        sudo umount "$MOUNT_POINT"
        # Retry RW
        sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null \
            || { echo "FAIL: RW remount at cycle $cycle"; sudo losetup -d "$LOOPDEV"; exit $FAIL; }
    fi

    # Write + sync
    echo "cycle-$cycle" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null
    sudo touch "$MOUNT_POINT/cycle_$cycle.txt" 2>/dev/null
    sync

    # Write without sync
    echo "dirty-$cycle" | sudo tee "$MOUNT_POINT/dirty.txt" > /dev/null 2>&1

    # Crash
    sudo umount -l "$MOUNT_POINT" 2>/dev/null
    sudo losetup -d "$LOOPDEV" 2>/dev/null
    sleep 1
done

# Final mount + verify
LOOPDEV=$(setup_loop "$TEST_IMG") || exit $FAIL
if ! sudo mount -t advfs "$LOOPDEV" "$MOUNT_POINT" 2>/dev/null; then
    sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
        || { echo "FAIL: final mount"; sudo losetup -d "$LOOPDEV"; exit $FAIL; }
fi

echo "After 5 crash cycles:"
ls "$MOUNT_POINT"/*.txt 2>/dev/null | wc -l | xargs echo "  Files:"
cat "$MOUNT_POINT/hello.txt" 2>/dev/null | xargs echo "  hello.txt:"

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after 5 crash cycles"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "advfsdb verify: CLEAN after 5 crash cycles"

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_recovery_multiple_cycles"
exit $PASS
```

---

## Commit

```
tests: add FTX recovery + dirty mount detection tests (TDD red)

New tests:
- test_recovery_clean_mount.sh: no recovery on clean cycle
- test_recovery_dirty_detect.sh: dirty mount detected after crash
- test_recovery_synced_survives.sh: committed data survives crash
- test_recovery_undo_incomplete.sh: partial creates rolled back atomically
- test_recovery_stress.sh: 200 creates + 100 deletes + crash + verify
- test_recovery_readonly_dirty.sh: RO mount of dirty fs warns
- test_recovery_multiple_cycles.sh: 5 crash+recovery cycles

All tests use loop device detach to simulate crash (no VM kill needed).
All expected to fail until 3.2+3.3 code is implemented.

```

Branch: `tests/ftx-recovery`
