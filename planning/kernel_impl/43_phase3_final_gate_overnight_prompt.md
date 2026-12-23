# Phase 3 Final Gate — Overnight Aggressive Testing

**Purpose:** Comprehensive, long-running, aggressive test suite covering
ALL Phase 3 functionality: FTX operational transactions, 15 agents,
crash recovery, concurrent commits, log lifecycle, and full Phase 2
regression. This is the Phase 3.4 gate from the roadmap.

Designed to run unattended for 2-3 hours. The agent should run every
test, capture every result, and produce a comprehensive gate report.

**Usage:** `Read planning/kernel_impl/43_phase3_final_gate_overnight_prompt.md and follow the instructions.`

**IMPORTANT:** No code changes. Report only. Save report to
`tests/linux-module/results/phase3-final-gate-report.md`.

---

## Branch and Environment

```bash
cd ~/fs_research
git checkout main
git log --oneline -3   # record HEAD
uname -r               # should be 6.12.76-advfs-debug
```

Kernel: `6.12.76-advfs-debug` (KASAN + LOCKDEP + UBSAN)

Clear dmesg at the start of the entire run:
```bash
sudo dmesg -C
```

---

## SECTION 1: Build Verification

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules 2>&1 | tee /tmp/gate_build.log
ERRORS=$(grep -c 'error:' /tmp/gate_build.log)
WARNINGS=$(grep -c 'warning:' /tmp/gate_build.log)
echo "Build: $ERRORS errors, $WARNINGS warnings"
```

**STOP if errors > 0.**

---

## SECTION 2: Full Automated Suite

Run the entire test suite. Record every result.

```bash
cd ~/fs_research/tests/linux-module
sudo rmmod advfs 2>/dev/null

./run_all.sh 2>&1 | tee /tmp/gate_run_all.log
```

If `test_xfstests_p0` poisons subsequent tests (stale module), rerun
ALL Phase 2+ tests individually:

```bash
echo "=== Isolated P2+ test run ==="
sudo rmmod advfs 2>/dev/null
for t in $(ls test_*.sh | sort); do
    echo "--- $t ---"
    sudo rmmod advfs 2>/dev/null
    timeout 120 bash ./$t 2>&1 || echo "RESULT: FAIL or TIMEOUT"
    echo ""
done 2>&1 | tee /tmp/gate_isolated.log
```

Count: total pass, total fail, total skip, total timeout.

---

## SECTION 3: Mount Cycle Stress (the hundred-mount test)

The bug that crashed the kernel at cycle ~85 is now fixed. Prove it
with 200 cycles (2x the failure point):

```bash
echo "=== 200x mount cycle stress ==="
sudo dmesg -C
mkfs_advfs -s 64m -d cycletest -f default /tmp/gate_cycle.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_cycle.img)
sudo rmmod advfs 2>/dev/null
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

FAILURES=0
for i in $(seq 1 200); do
    sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); echo "FAIL mount $i"; continue; }
    echo "cycle-$i" | sudo tee /mnt/advfs-test/hello.txt > /dev/null 2>&1
    sudo touch /mnt/advfs-test/file_$((i % 20)).txt 2>/dev/null
    sync
    sudo umount /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); echo "FAIL umount $i"; }
    [ $((i % 50)) -eq 0 ] && echo "  Cycle $i/$200 OK (failures so far: $FAILURES)"
done

echo "200 mount cycles: $FAILURES failures" | tee /tmp/gate_200cycles.log

# Verify image integrity after 200 cycles
advfsdb /tmp/gate_cycle.img verify 2>&1 | tee -a /tmp/gate_200cycles.log

# Final remount — does the last cycle's data survive?
sudo mount -t advfs -o ro "$LOOPDEV" /mnt/advfs-test 2>/dev/null
LAST_CONTENT=$(cat /mnt/advfs-test/hello.txt 2>/dev/null)
echo "Last write: '$LAST_CONTENT' (expected 'cycle-200')" | tee -a /tmp/gate_200cycles.log
sudo umount /mnt/advfs-test 2>/dev/null

sudo losetup -d "$LOOPDEV"
rm -f /tmp/gate_cycle.img
```

---

## SECTION 4: Concurrent FTX Stress

Run all 5 concurrent tests individually with generous timeout:

```bash
echo "=== Concurrent FTX tests ==="
sudo rmmod advfs 2>/dev/null
for t in test_concurrent_ftx_commits test_concurrent_create_delete \
         test_concurrent_crash_recovery test_concurrent_4thread \
         test_lockdep_concurrent_commits; do
    if [ -f ./${t}.sh ]; then
        echo "--- $t ---"
        sudo rmmod advfs 2>/dev/null
        timeout 300 bash ./${t}.sh 2>&1 | tee /tmp/gate_${t}.log
        echo "Exit: $?"
        echo ""
    else
        echo "SKIP: ${t}.sh not found"
    fi
done 2>&1 | tee /tmp/gate_concurrent.log
```

---

## SECTION 5: Recovery Tests

Run all 7 recovery tests:

```bash
echo "=== Recovery tests ==="
sudo rmmod advfs 2>/dev/null
for t in test_recovery_clean_mount test_recovery_dirty_detect \
         test_recovery_synced_survives test_recovery_undo_incomplete \
         test_recovery_stress test_recovery_readonly_dirty \
         test_recovery_multiple_cycles; do
    if [ -f ./${t}.sh ]; then
        echo "--- $t ---"
        sudo rmmod advfs 2>/dev/null
        timeout 300 bash ./${t}.sh 2>&1 | tee /tmp/gate_${t}.log
        echo "Exit: $?"
        echo ""
    else
        echo "SKIP: ${t}.sh not found"
    fi
done 2>&1 | tee /tmp/gate_recovery.log
```

---

## SECTION 6: FTX Agent Tests (Batch 2)

```bash
echo "=== FTX agent batch 2 tests ==="
sudo rmmod advfs 2>/dev/null
for t in test_ftx_rc1_regression test_ftx_lockdep_sbm \
         test_ftx_alloc_free_cycle test_ftx_mcell_persist \
         test_ftx_extent_agent test_ftx_mixed_dual_path \
         test_ftx_enospc_undo test_ftx_log_efficiency; do
    if [ -f ./${t}.sh ]; then
        echo "--- $t ---"
        sudo rmmod advfs 2>/dev/null
        timeout 300 bash ./${t}.sh 2>&1 | tee /tmp/gate_${t}.log
        echo "Exit: $?"
        echo ""
    else
        echo "SKIP: ${t}.sh not found"
    fi
done 2>&1 | tee /tmp/gate_ftx_agents.log
```

---

## SECTION 7: Heavy Mixed Workload (30 minutes)

The big one. Create, write, delete, overwrite, extend, rename, link —
all operations, running for 30 minutes straight. This is the closest
we get to fsstress without the actual tool.

```bash
echo "=== 30-minute heavy mixed workload ==="
sudo dmesg -C

mkfs_advfs -s 256m -d heavytest -f default /tmp/gate_heavy.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_heavy.img)
sudo rmmod advfs 2>/dev/null
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
sudo mkdir -p /mnt/advfs-heavy
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-heavy

START_TIME=$(date +%s)
END_TIME=$((START_TIME + 1800))  # 30 minutes
ITERATION=0
ERRORS=0

echo "Running until $(date -d @$END_TIME '+%H:%M:%S')..."

while [ $(date +%s) -lt $END_TIME ]; do
    ITERATION=$((ITERATION + 1))
    OP=$((ITERATION % 7))

    case $OP in
    0)  # Create file
        sudo touch /mnt/advfs-heavy/heavy_$((ITERATION % 500)).txt 2>/dev/null
        ;;
    1)  # Write data
        echo "data-$ITERATION" | sudo tee /mnt/advfs-heavy/heavy_$((ITERATION % 500)).txt > /dev/null 2>&1
        ;;
    2)  # Extend file
        dd if=/dev/urandom bs=4096 count=1 2>/dev/null | \
            sudo dd of=/mnt/advfs-heavy/heavy_$((ITERATION % 100)).txt \
            conv=notrunc oflag=append bs=4096 2>/dev/null
        ;;
    3)  # Delete file
        sudo rm -f /mnt/advfs-heavy/heavy_$((ITERATION % 500)).txt 2>/dev/null
        ;;
    4)  # Rename
        sudo mv /mnt/advfs-heavy/heavy_$((ITERATION % 500)).txt \
            /mnt/advfs-heavy/renamed_$((ITERATION % 500)).txt 2>/dev/null
        ;;
    5)  # Overwrite
        echo "overwrite-$ITERATION" | sudo tee /mnt/advfs-heavy/heavy_$((ITERATION % 200)).txt > /dev/null 2>&1
        ;;
    6)  # Link
        sudo ln /mnt/advfs-heavy/heavy_$((ITERATION % 200)).txt \
            /mnt/advfs-heavy/link_$((ITERATION % 200)).txt 2>/dev/null
        ;;
    esac

    # Periodic sync every 100 ops
    if [ $((ITERATION % 100)) -eq 0 ]; then
        sync
    fi

    # Periodic status every 500 ops
    if [ $((ITERATION % 500)) -eq 0 ]; then
        ELAPSED=$(( $(date +%s) - START_TIME ))
        FILES=$(ls /mnt/advfs-heavy/ 2>/dev/null | wc -l)
        FREE=$(stat -f -c '%f' /mnt/advfs-heavy 2>/dev/null || echo "?")
        echo "  ${ELAPSED}s: $ITERATION ops, $FILES files, $FREE free blocks"

        # Check for KASAN/panic mid-run
        KASAN=$(sudo dmesg | grep -c 'BUG: KASAN' 2>/dev/null || echo 0)
        if [ "$KASAN" -gt 0 ]; then
            echo "  KASAN DETECTED at iteration $ITERATION!"
            ERRORS=$((ERRORS + 1))
            break
        fi
    fi
done

TOTAL_TIME=$(( $(date +%s) - START_TIME ))
echo ""
echo "Heavy workload complete: $ITERATION ops in ${TOTAL_TIME}s ($((ITERATION / (TOTAL_TIME + 1)))/sec)"
echo "Errors during run: $ERRORS"

sync
FILES_END=$(ls /mnt/advfs-heavy/ 2>/dev/null | wc -l)
echo "Files at end: $FILES_END"

sudo umount /mnt/advfs-heavy

# advfsdb verify after 30 minutes of abuse
echo "advfsdb verify after heavy workload:"
advfsdb /tmp/gate_heavy.img verify 2>&1 | tee /tmp/gate_heavy_verify.log
VERIFY_RC=$?
echo "advfsdb exit: $VERIFY_RC"

# Remount RO and spot check
sudo mount -t advfs -o ro "$LOOPDEV" /mnt/advfs-heavy 2>/dev/null
REMOUNT_FILES=$(ls /mnt/advfs-heavy/ 2>/dev/null | wc -l)
echo "Files after remount: $REMOUNT_FILES (was $FILES_END)"
sudo umount /mnt/advfs-heavy 2>/dev/null

sudo losetup -d "$LOOPDEV"
rm -f /tmp/gate_heavy.img

echo "Heavy workload: $ITERATION ops, verify=$VERIFY_RC, KASAN=$ERRORS" | tee /tmp/gate_heavy_summary.log
```

---

## SECTION 8: Concurrent Heavy Workload (15 minutes, 4 threads)

Four parallel streams of mixed operations. This is the Phase 3.4
fsstress equivalent:

```bash
echo "=== 15-minute concurrent workload (4 threads) ==="
sudo dmesg -C

mkfs_advfs -s 256m -d conctest -f default /tmp/gate_conc.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_conc.img)
sudo rmmod advfs 2>/dev/null
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
sudo mkdir -p /mnt/advfs-conc
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-conc

END_TIME=$(($(date +%s) + 900))  # 15 minutes

# 4 worker threads
for STREAM in A B C D; do
    (
        I=0
        while [ $(date +%s) -lt $END_TIME ]; do
            I=$((I + 1))
            sudo touch "/mnt/advfs-conc/${STREAM}_$((I % 200)).txt" 2>/dev/null
            echo "${STREAM}-$I" | sudo tee "/mnt/advfs-conc/${STREAM}_$((I % 200)).txt" > /dev/null 2>&1
            [ $((I % 3)) -eq 0 ] && sudo rm -f "/mnt/advfs-conc/${STREAM}_$((I % 200 - 100)).txt" 2>/dev/null
            [ $((I % 50)) -eq 0 ] && sync
        done
        echo "Stream $STREAM: $I iterations"
    ) &
done

wait
sync
echo "All 4 streams complete"

FILES=$(ls /mnt/advfs-conc/ 2>/dev/null | wc -l)
echo "Total files: $FILES"

KASAN=$(sudo dmesg | grep -c 'BUG: KASAN' 2>/dev/null || echo 0)
LOCKDEP=$(sudo dmesg | grep -ciE 'possible.*circular.*locking|inconsistent.*lock' 2>/dev/null || echo 0)
echo "KASAN: $KASAN, LOCKDEP: $LOCKDEP"

sudo umount /mnt/advfs-conc

advfsdb /tmp/gate_conc.img verify 2>&1 | tee /tmp/gate_conc_verify.log
echo "advfsdb exit: $?"

sudo losetup -d "$LOOPDEV"
rm -f /tmp/gate_conc.img
```

---

## SECTION 9: Crash + Recovery Cycles (5x)

Five cycles of: write data → crash (loop detach) → remount → verify →
write more → crash → remount → verify. The ultimate recovery stress:

```bash
echo "=== 5x crash+recovery cycles ==="
sudo dmesg -C

mkfs_advfs -s 64m -d crashcycle -f default /tmp/gate_crash.img
sudo rmmod advfs 2>/dev/null
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

for CYCLE in $(seq 1 5); do
    echo "--- Crash cycle $CYCLE ---"

    LOOPDEV=$(sudo losetup --find --show /tmp/gate_crash.img)
    sudo mkdir -p /mnt/advfs-crash

    # Mount and write
    if sudo mount -t advfs "$LOOPDEV" /mnt/advfs-crash 2>/dev/null; then
        # Synced data (must survive)
        echo "synced-cycle-$CYCLE" | sudo tee /mnt/advfs-crash/hello.txt > /dev/null
        for i in $(seq 1 20); do
            sudo touch "/mnt/advfs-crash/crash_${CYCLE}_$i.txt" 2>/dev/null
            echo "c${CYCLE}-$i" | sudo tee "/mnt/advfs-crash/crash_${CYCLE}_$i.txt" > /dev/null 2>&1
        done
        sync

        # Dirty data (may be lost)
        for i in $(seq 21 40); do
            echo "dirty-${CYCLE}-$i" | sudo tee "/mnt/advfs-crash/dirty_${CYCLE}_$i.txt" > /dev/null 2>&1
        done
        # NO sync

        # Crash: lazy umount + detach
        sudo umount -l /mnt/advfs-crash 2>/dev/null
    fi
    sudo losetup -d "$LOOPDEV" 2>/dev/null
    sleep 1

    # Recovery mount
    LOOPDEV=$(sudo losetup --find --show /tmp/gate_crash.img)
    if sudo mount -t advfs "$LOOPDEV" /mnt/advfs-crash 2>/dev/null; then
        # Check synced data
        if [ -f /mnt/advfs-crash/hello.txt ]; then
            CONTENT=$(cat /mnt/advfs-crash/hello.txt)
            echo "  hello.txt: '$CONTENT'"
        else
            echo "  FAIL: hello.txt missing after crash $CYCLE"
        fi

        # Check dmesg for recovery
        sudo dmesg | grep -iE 'advfs.*recovery|advfs.*replay|advfs.*dirty' | tail -2

        sudo umount /mnt/advfs-crash 2>/dev/null
    else
        echo "  Mount failed after crash $CYCLE — trying RO"
        sudo mount -t advfs -o ro "$LOOPDEV" /mnt/advfs-crash 2>/dev/null && \
            sudo umount /mnt/advfs-crash 2>/dev/null
    fi
    sudo losetup -d "$LOOPDEV" 2>/dev/null
done

# Final verification
LOOPDEV=$(sudo losetup --find --show /tmp/gate_crash.img)
advfsdb /tmp/gate_crash.img verify 2>&1 | tee /tmp/gate_crash_verify.log
echo "advfsdb after 5 crash cycles: exit $?"
sudo losetup -d "$LOOPDEV"
rm -f /tmp/gate_crash.img
```

---

## SECTION 10: Performance Sanity

Quick performance numbers (not a gate, just data):

```bash
echo "=== Performance sanity ==="
mkfs_advfs -s 256m -d perftest -f default /tmp/gate_perf.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_perf.img)
sudo rmmod advfs 2>/dev/null
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
sudo mkdir -p /mnt/advfs-perf
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-perf

# Sequential write
echo "Sequential write (50MB):"
sudo dd if=/dev/zero of=/mnt/advfs-perf/hello.txt bs=1M count=50 conv=notrunc 2>&1 | grep -i copied

# Small file creates
echo "Small file creates (1000):"
START=$(date +%s%N)
for i in $(seq 1 1000); do
    sudo touch /mnt/advfs-perf/perf_$i.txt 2>/dev/null
done
sync
END=$(date +%s%N)
MS=$(( (END - START) / 1000000 ))
echo "  1000 creates: ${MS}ms ($(( 1000000 / (MS + 1) )) files/sec)"

# Small file deletes
echo "Small file deletes (1000):"
START=$(date +%s%N)
for i in $(seq 1 1000); do
    sudo rm -f /mnt/advfs-perf/perf_$i.txt 2>/dev/null
done
sync
END=$(date +%s%N)
MS=$(( (END - START) / 1000000 ))
echo "  1000 deletes: ${MS}ms ($(( 1000000 / (MS + 1) )) files/sec)"

# Overwrite throughput (50x sync'd writes)
echo "Sync'd overwrites (50x):"
START=$(date +%s%N)
for i in $(seq 1 50); do
    echo "perf-$i" | sudo tee /mnt/advfs-perf/hello.txt > /dev/null
    sync
done
END=$(date +%s%N)
MS=$(( (END - START) / 1000000 ))
echo "  50 sync'd overwrites: ${MS}ms ($(( 50000 / (MS + 1) ))/sec)"

sudo umount /mnt/advfs-perf
sudo losetup -d "$LOOPDEV"
rm -f /tmp/gate_perf.img
```

---

## SECTION 11: Final Sanitizer Sweep

Capture ALL sanitizer output from the entire test run:

```bash
echo "=== Final sanitizer sweep ==="
echo ""
echo "KASAN:   $(sudo dmesg | grep -c 'BUG: KASAN' 2>/dev/null || echo 0)"
echo "UBSAN:   $(sudo dmesg | grep -c 'UBSAN' 2>/dev/null || echo 0)"
echo "LOCKDEP: $(sudo dmesg | grep -ciE 'possible.*circular.*locking|inconsistent.*lock' 2>/dev/null || echo 0)"
echo "BUG:     $(sudo dmesg | grep -c 'BUG:' 2>/dev/null || echo 0)"
echo "WARNING: $(sudo dmesg | grep -c 'WARNING:' 2>/dev/null || echo 0)"
echo "OOPS:    $(sudo dmesg | grep -c 'Oops:' 2>/dev/null || echo 0)"
echo "PANIC:   $(sudo dmesg | grep -c 'Kernel panic' 2>/dev/null || echo 0)"

# Dump any hits
for pat in 'BUG: KASAN' 'UBSAN' 'possible.*circular' 'inconsistent.*lock' 'Oops:' 'Kernel panic'; do
    COUNT=$(sudo dmesg | grep -ciE "$pat" 2>/dev/null || echo 0)
    if [ "$COUNT" -gt 0 ]; then
        echo ""
        echo "=== $pat ($COUNT hits) ==="
        sudo dmesg | grep -iE "$pat" -B3 -A15 | head -100
    fi
done

# Save full dmesg for offline analysis
sudo dmesg > /tmp/gate_full_dmesg.txt
echo "Full dmesg saved: $(wc -l < /tmp/gate_full_dmesg.txt) lines"
```

---

## Report Format

Write report to `tests/linux-module/results/phase3-final-gate-report.md`:

```
════════════════════════════════════════════════════════════════
  ADVFS Phase 3 Final Gate Report
════════════════════════════════════════════════════════════════

Branch: main at <commit>
Kernel: 6.12.76-advfs-debug (KASAN + LOCKDEP + UBSAN)
Date: <date>
Module: ~5,900 lines, 15 FTX agents
Tests: 88 scripts
Total test runtime: <hours:minutes>

BUILD:        <errors> errors, <warnings> warnings

AUTOMATED SUITE:
  P1 (RO):          <N>/27  (baseline: 17/27)
  P2 (write):       <N>/N
  P3 (FTX):         <N>/N
  Total:            <N> pass / <N> fail / <N> skip / <N> timeout

200x MOUNT CYCLES:
  Failures:         <N>  (was: panic at ~85 before fix)
  advfsdb verify:   PASS/FAIL
  Last data:        <content>

CONCURRENT FTX:
  ┌────────────────────────────────────────┬────────┐
  │ Test                                   │ Result │
  ├────────────────────────────────────────┼────────┤
  │ test_concurrent_ftx_commits            │        │
  │ test_concurrent_create_delete          │        │
  │ test_concurrent_crash_recovery         │        │
  │ test_concurrent_4thread                │        │
  │ test_lockdep_concurrent_commits        │        │
  └────────────────────────────────────────┴────────┘

RECOVERY:
  ┌────────────────────────────────────────┬────────┐
  │ Test                                   │ Result │
  ├────────────────────────────────────────┼────────┤
  │ test_recovery_clean_mount              │        │
  │ test_recovery_dirty_detect             │        │
  │ test_recovery_synced_survives          │        │
  │ test_recovery_undo_incomplete          │        │
  │ test_recovery_stress                   │        │
  │ test_recovery_readonly_dirty           │        │
  │ test_recovery_multiple_cycles          │        │
  └────────────────────────────────────────┴────────┘

30-MIN HEAVY WORKLOAD:
  Operations:       <N>
  Rate:             <N>/sec
  Files at end:     <N>
  advfsdb verify:   PASS/FAIL
  KASAN during:     <N>

15-MIN CONCURRENT (4 threads):
  Operations:       <N> total across 4 streams
  Files at end:     <N>
  advfsdb verify:   PASS/FAIL
  KASAN:            <N>
  LOCKDEP:          <N>

5x CRASH+RECOVERY:
  Synced data survived all 5:  YES/NO
  advfsdb verify after 5:     PASS/FAIL

PERFORMANCE:
  Sequential write:      <MB/s>
  Small file creates:    <files/sec>
  Small file deletes:    <files/sec>
  Sync'd overwrites:     <ops/sec>

SANITIZERS (entire run):
  KASAN:       <N>
  UBSAN:       <N>
  LOCKDEP:     <N>
  BUG:         <N>
  WARNING:     <N>
  OOPS:        <N>
  PANIC:       <N>

════════════════════════════════════════════════════════════════
  VERDICT: PASS / FAIL / PARTIAL
════════════════════════════════════════════════════════════════

PASS criteria (ALL must be met for Phase 3 sign-off):
  [ ] Build: 0 errors
  [ ] P1 regression: >= 17/27
  [ ] 200x mount cycles: 0 failures, 0 panics
  [ ] Concurrent FTX: all 5 PASS
  [ ] Recovery: all 7 PASS (or SKIP if test not found)
  [ ] 30-min heavy workload: advfsdb verify clean, 0 KASAN
  [ ] 15-min concurrent: advfsdb verify clean, 0 KASAN, 0 LOCKDEP
  [ ] 5x crash+recovery: synced data survives, verify clean
  [ ] ALL sanitizers: zero across entire run

BLOCKING ISSUES:
  <full diagnostic for any failure>

NON-BLOCKING OBSERVATIONS:
  <list>
```

If any hard gate FAILS: include full diagnostic. Do NOT fix.

---

## Estimated Runtime

| Section | Duration |
|---------|----------|
| Build | 1 min |
| Automated suite | 15 min |
| 200x mount cycles | 10 min |
| Concurrent FTX tests | 10 min |
| Recovery tests | 10 min |
| FTX agent tests | 10 min |
| 30-min heavy workload | 30 min |
| 15-min concurrent | 15 min |
| 5x crash+recovery | 10 min |
| Performance | 5 min |
| Sanitizer sweep | 1 min |
| **Total** | **~2 hours** |
