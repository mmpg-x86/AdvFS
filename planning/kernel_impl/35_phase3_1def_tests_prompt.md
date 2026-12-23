# Phase 3.1d-f Tests — FTX Agent Undo Correctness + RC1 Regression

**Purpose:** TDD tests for BMT, SBM, and extent FTX agents. These validate
the correctness of the agent migration from Phase 2 journal to FTX.

**IMPORTANT:** Do NOT modify kernel source code. Test scripts only.

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b tests/ftx-agents-batch2 main
# Test scripts only. No kernel code.
```

## Context

Phase 3.1a-c are merged: FTX core engine, Tru64 operational logger, and
first agent (FTA_FS_UPDATE_V1 for write_inode). The KASAN investigation
and corruption fix are also merged.

Phase 3.1d-f will migrate BMT mcell alloc, SBM alloc/free, and extent
updates from Phase 2 journal / bare io.write to FTX. These tests validate
that migration.

**Current callers still on Phase 2 journal (advfs_dir.c):**
- `advfs_tag_alloc` (line 245) — 3 journal calls
- `advfs_tag_free` (line 291) — 3 journal calls  
- `advfs_mcell_alloc` BMT write (line 435) — 3 journal calls
- `advfs_dir_add_entry` (line 533) — 3 journal calls
- `advfs_dir_remove_entry` (line 596) — 3 journal calls

**Callers on bare io.write (advfs_alloc.c):**
- `sbm_write_page` (line 124) — bare io.write, zero journal protection

3.1d-f migrates: mcell_alloc (BMT), extent_alloc/free (SBM), and extent
record updates. Directory and tag operations (last 2 groups) are 3.1g.

## Tests to Write

All tests go in `tests/linux-module/`. Use the standard template:
source `helpers.sh` + `helpers_rw.sh`, `trap default_cleanup EXIT`,
`save_dmesg_pos`, `check_dmesg` at end. Exit 0=PASS, 1=FAIL.

---

### 1. `test_ftx_rc1_regression.sh` — KASAN dual-path race eliminated

The most important test. Reproduces conditions that triggered the KASAN
use-after-free in `advfs_mcell_find_rec`. After 3.1d migrates
`advfs_mcell_alloc` to `ftx_pin_page`, the dual-path race is eliminated.

```bash
#!/usr/bin/env bash
# test_ftx_rc1_regression.sh — Verify RC1 KASAN dual-path race is fixed
# PASS = zero KASAN hits during 300 create+delete+overwrite cycles
# The original KASAN fired when write_inode (FTX pin_page) and
# mcell_alloc (io.read/io.write) raced on the same BMT page.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

# Small image + rapid cycles to trigger race conditions quickly
setup_rw_test "$TEST_IMG" 32m no || exit $FAIL

for i in $(seq 1 300); do
    sudo touch "$MOUNT_POINT/rc1_$i.txt" 2>/dev/null || break
    echo "data-$i" | sudo tee "$MOUNT_POINT/rc1_$i.txt" > /dev/null 2>&1
    # Delete old file (evict_inode + potential mcell free)
    if [ $i -gt 50 ]; then
        sudo rm -f "$MOUNT_POINT/rc1_$((i - 50)).txt" 2>/dev/null
    fi
    # Overwrite a surviving file (write_inode via FTX)
    if [ $((i % 10)) -eq 0 ] && [ -f "$MOUNT_POINT/rc1_$((i - 10)).txt" ] 2>/dev/null; then
        echo "updated-$i" | sudo tee "$MOUNT_POINT/rc1_$((i - 10)).txt" > /dev/null 2>&1
    fi
    # Periodic sync
    [ $((i % 50)) -eq 0 ] && sync
done
sync

sudo umount "$MOUNT_POINT" 2>/dev/null || true

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after RC1 stress"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Check for KASAN
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qE 'BUG: KASAN'; then
    echo "FAIL: KASAN use-after-free detected (RC1 not fixed)"
    echo "$DMESG_NEW" | grep -A50 'BUG: KASAN' | head -80
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_rc1_regression — zero KASAN in 300 cycles"
exit $PASS
```

---

### 2. `test_ftx_lockdep_sbm.sh` — SBM lock ordering under FTX

After 3.1e refactors SBM allocation, the rb-tree update happens under
`sbm_lock` (level 5), then the on-disk SBM write happens under FTX
(which acquires `log_lock` level 4). If ordering is wrong, LOCKDEP fires.

```bash
#!/usr/bin/env bash
# test_ftx_lockdep_sbm.sh — Verify sbm_lock(5) released before log_lock(4)
# Rapid extend: 200 appends, each triggers SBM alloc under FTX.
# LOCKDEP violation between sbm_lock and log_lock = FAIL.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

for i in $(seq 1 200); do
    dd if=/dev/urandom bs=8192 count=1 2>/dev/null | \
        sudo dd of="$MOUNT_POINT/hello.txt" conv=notrunc oflag=append bs=8192 2>/dev/null
done
sync

sudo umount "$MOUNT_POINT" 2>/dev/null || true

# Specific check for lock ordering violations
DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -iE 'possible.*circular.*locking|inconsistent.*lock.*state'; then
    echo "FAIL: LOCKDEP lock ordering violation"
    echo "$DMESG_NEW" | grep -iE 'possible|inconsistent' -B2 -A20 | head -80
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_lockdep_sbm — 200 allocs, zero LOCKDEP violations"
exit $PASS
```

---

### 3. `test_ftx_alloc_free_cycle.sh` — SBM alloc+free consistency

```bash
#!/usr/bin/env bash
# test_ftx_alloc_free_cycle.sh — SBM consistency after alloc + free cycles
# Create 50 files → delete 25 → create 25 more → advfsdb verify
# Tests: SBM bits freed correctly, no leaked blocks, no double-free
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

# Phase 1: create 50 files
for i in $(seq 1 50); do
    sudo touch "$MOUNT_POINT/cycle_$i.txt" 2>/dev/null || break
    echo "data-$i" | sudo tee "$MOUNT_POINT/cycle_$i.txt" > /dev/null 2>&1
done
sync
FREE_AFTER_CREATE=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free after 50 creates: $FREE_AFTER_CREATE"

# Phase 2: delete 25 odd files
for i in $(seq 1 2 50); do
    sudo rm -f "$MOUNT_POINT/cycle_$i.txt" 2>/dev/null
done
sync
FREE_AFTER_DELETE=$(stat -f -c '%f' "$MOUNT_POINT")
echo "Free after 25 deletes: $FREE_AFTER_DELETE"

# Free space should increase (SBM bits freed)
if [ "$FREE_AFTER_DELETE" -le "$FREE_AFTER_CREATE" ]; then
    echo "FAIL: free space didn't increase after deleting 25 files"
    echo "  after create: $FREE_AFTER_CREATE"
    echo "  after delete: $FREE_AFTER_DELETE"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

# Phase 3: create 25 more (reuse freed blocks)
for i in $(seq 51 75); do
    sudo touch "$MOUNT_POINT/cycle_$i.txt" 2>/dev/null || break
    echo "reuse-$i" | sudo tee "$MOUNT_POINT/cycle_$i.txt" > /dev/null 2>&1
done
sync

sudo umount "$MOUNT_POINT"

# advfsdb verify
"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after alloc+free cycle"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount: verify 50 files survive (25 even originals + 25 new)
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount after cycle"; teardown_loop "$LOOPDEV"; exit $FAIL; }
COUNT=$(ls "$MOUNT_POINT"/cycle_*.txt 2>/dev/null | wc -l)
echo "Files after remount: $COUNT (expected 50)"
if [ "$COUNT" -ne 50 ]; then
    echo "FAIL: expected 50 files, found $COUNT"
    sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_alloc_free_cycle"
exit $PASS
```

---

### 4. `test_ftx_mcell_persist.sh` — mcell via FTX survives remount

```bash
#!/usr/bin/env bash
# test_ftx_mcell_persist.sh — mcell alloc via FTX persists across remount
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

sudo touch "$MOUNT_POINT/ftx_mcell_test.txt" 2>/dev/null \
    || { echo "FAIL: touch failed"; teardown_loop "$LOOPDEV"; exit $FAIL; }
echo "mcell-via-ftx" | sudo tee "$MOUNT_POINT/ftx_mcell_test.txt" > /dev/null
sync

ORIG_MD5=$(md5sum "$MOUNT_POINT/ftx_mcell_test.txt" | awk '{print $1}')

verify_after_remount "$LOOPDEV" "ftx_mcell_test.txt" "$ORIG_MD5" \
    || { teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_mcell_persist"
exit $PASS
```

---

### 5. `test_ftx_extent_agent.sh` — extent update as separate agent

```bash
#!/usr/bin/env bash
# test_ftx_extent_agent.sh — extent agent 17 correctness after 5 extends
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

for i in $(seq 1 5); do
    dd if=/dev/urandom bs=8192 count=1 2>/dev/null | \
        sudo dd of="$MOUNT_POINT/hello.txt" conv=notrunc oflag=append bs=8192 2>/dev/null
done
sync

AFTER_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')

verify_after_remount "$LOOPDEV" "hello.txt" "$AFTER_MD5" \
    || { teardown_loop "$LOOPDEV"; exit $FAIL; }

# advfsdb extent check
sudo umount "$MOUNT_POINT" 2>/dev/null || true
TAG_OUT=$("$ADVFSDB" "$TEST_IMG" ls 2>&1)
FILE_TAG=$(echo "$TAG_OUT" | grep -oP 'tag=(\d+)\s+hello\.txt' | grep -oP '\d+' | head -1)
if [ -n "$FILE_TAG" ]; then
    echo "Extent info for tag $FILE_TAG:"
    "$ADVFSDB" "$TEST_IMG" tag "$FILE_TAG" 2>&1
fi

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_extent_agent"
exit $PASS
```

---

### 6. `test_ftx_mixed_dual_path.sh` — mixed FTX + Phase 2 stability

```bash
#!/usr/bin/env bash
# test_ftx_mixed_dual_path.sh — 200-file mixed workload
# create/delete → Phase 2 journal (dir ops, until 3.1g)
# write/extend → FTX (write_inode + SBM + extent agents)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 128m no || exit $FAIL

# Create 200 files with data
for i in $(seq 1 200); do
    sudo touch "$MOUNT_POINT/mix_$i.txt" 2>/dev/null || break
    echo "data-$i" | sudo tee "$MOUNT_POINT/mix_$i.txt" > /dev/null 2>&1
done

# Delete odd files
for i in $(seq 1 2 200); do
    sudo rm -f "$MOUNT_POINT/mix_$i.txt" 2>/dev/null
done

# Update even files
for i in $(seq 2 2 200); do
    echo "updated-$i" | sudo tee "$MOUNT_POINT/mix_$i.txt" > /dev/null 2>&1
done
sync

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after mixed workload"; teardown_loop "$LOOPDEV"; exit $FAIL; }

# Remount RO, spot-check
sudo mount -t advfs -o ro "$LOOPDEV" "$MOUNT_POINT" \
    || { echo "FAIL: remount"; teardown_loop "$LOOPDEV"; exit $FAIL; }

COUNT=$(ls "$MOUNT_POINT"/mix_*.txt 2>/dev/null | wc -l)
echo "Files surviving: $COUNT (expected ~100)"

SPOT_OK=0
for i in 2 50 100 200; do
    if [ -f "$MOUNT_POINT/mix_$i.txt" ]; then
        CONTENT=$(cat "$MOUNT_POINT/mix_$i.txt")
        if [ "$CONTENT" = "updated-$i" ]; then
            SPOT_OK=$((SPOT_OK + 1))
        else
            echo "FAIL: mix_$i.txt content wrong: '$CONTENT'"
            sudo umount "$MOUNT_POINT"; teardown_loop "$LOOPDEV"; exit $FAIL
        fi
    fi
done
echo "Spot check: $SPOT_OK pass"

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_mixed_dual_path"
exit $PASS
```

---

### 7. `test_ftx_enospc_undo.sh` — ENOSPC undo under FTX

```bash
#!/usr/bin/env bash
# test_ftx_enospc_undo.sh — ENOSPC leaves fs consistent under FTX
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 8m no || exit $FAIL

FILL_I=0
while sudo touch "$MOUNT_POINT/fill_$FILL_I.txt" 2>/dev/null && \
      echo "fill-$FILL_I" | sudo tee "$MOUNT_POINT/fill_$FILL_I.txt" > /dev/null 2>&1; do
    FILL_I=$((FILL_I + 1))
    [ "$FILL_I" -lt 500 ] || break
done
echo "Filled after $FILL_I files"
sync

sudo umount "$MOUNT_POINT"

"$ADVFSDB" "$TEST_IMG" verify 2>&1 \
    || { echo "FAIL: advfsdb verify after ENOSPC"; teardown_loop "$LOOPDEV"; exit $FAIL; }

teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_enospc_undo"
exit $PASS
```

---

### 8. `test_ftx_log_efficiency.sh` — operational log handles 500 ops

```bash
#!/usr/bin/env bash
# test_ftx_log_efficiency.sh — 500 ops without log-full
# Phase 2: ~128 ops fill 4MB log (8K per op)
# Phase 3: ~5000+ ops fit (50-100 bytes per op)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"
source "$SCRIPT_DIR/helpers_rw.sh"

trap default_cleanup EXIT
save_dmesg_pos

setup_rw_test "$TEST_IMG" 64m no || exit $FAIL

for i in $(seq 1 500); do
    echo "op-$i" | sudo tee "$MOUNT_POINT/hello.txt" > /dev/null 2>&1
done
sync

DMESG_NEW=$(get_new_dmesg)
if echo "$DMESG_NEW" | grep -qiE 'log.full\|checkpoint.forced\|journal.full'; then
    echo "FAIL: log-full during 500 operations"
    teardown_loop "$LOOPDEV"; exit $FAIL
fi

sudo umount "$MOUNT_POINT"
teardown_loop "$LOOPDEV"
check_dmesg || exit $FAIL
echo "PASS: test_ftx_log_efficiency — 500 ops, no log-full"
exit $PASS
```

---

## Commit

```
tests: add FTX agent batch 2 tests — BMT, SBM, extent, RC1 regression (TDD red)

New tests:
- test_ftx_rc1_regression.sh: KASAN dual-path race reproducer (300 cycles)
- test_ftx_lockdep_sbm.sh: sbm_lock vs log_lock ordering (200 allocs)
- test_ftx_alloc_free_cycle.sh: 50 create + 25 delete + 25 reuse
- test_ftx_mcell_persist.sh: mcell via FTX survives remount
- test_ftx_extent_agent.sh: extent agent 17 after 5 extends
- test_ftx_mixed_dual_path.sh: 200-file mixed FTX + Phase 2 workload
- test_ftx_enospc_undo.sh: ENOSPC leaves fs consistent
- test_ftx_log_efficiency.sh: 500 ops without log-full

```

Branch: `tests/ftx-agents-batch2`
