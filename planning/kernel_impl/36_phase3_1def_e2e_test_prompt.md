# Phase 3.1d-f E2E Integration Test

**Purpose:** Full integration test after FTX agent batch 2 merge. Primary gates: RC1 KASAN eliminated, LOCKDEP clean, mixed workload stable.

**Usage:** `Read planning/kernel_impl/36_phase3_1def_e2e_test_prompt.md and follow the instructions.`

**IMPORTANT:** No code changes. Report only.

---

## Branch

```bash
cd ~/fs_research
git checkout main
git log --oneline -3
```

Kernel: `6.12.76-advfs-debug` (KASAN + LOCKDEP + UBSAN)

## Phase 0: Build

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules 2>&1 | tee /tmp/b2_build.log
echo "Errors: $(grep -c 'error:' /tmp/b2_build.log)"
echo "Warnings: $(grep -c 'warning:' /tmp/b2_build.log)"
```

STOP if errors > 0.

## Phase 1: Automated Suite

```bash
cd ~/fs_research/tests/linux-module
./run_all.sh 2>&1 | tee /tmp/b2_run_all.log
```

If xfstests poisons P2, rerun individually with `sudo rmmod advfs` between each.

## Phase 2: RC1 KASAN Regression (CRITICAL)

300 create+delete+overwrite cycles on 32M image. This is the pattern that triggered the original KASAN use-after-free in advfs_mcell_find_rec. After 3.1d, mcell_alloc uses ftx_pin_page — the dual-path race should be eliminated.

```bash
sudo dmesg -C
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
mkfs_advfs -s 32m -d rc1test -f default /tmp/b2_rc1.img
LOOPDEV=$(sudo losetup --find --show /tmp/b2_rc1.img)
sudo mkdir -p /mnt/advfs-test
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test

for i in $(seq 1 300); do
    sudo touch /mnt/advfs-test/rc1_$i.txt 2>/dev/null || break
    echo "data-$i" | sudo tee /mnt/advfs-test/rc1_$i.txt > /dev/null 2>&1
    [ $i -gt 50 ] && sudo rm -f /mnt/advfs-test/rc1_$((i-50)).txt 2>/dev/null
    [ $((i % 10)) -eq 0 ] && [ -f /mnt/advfs-test/rc1_$((i-10)).txt ] 2>/dev/null && \
        echo "upd-$i" | sudo tee /mnt/advfs-test/rc1_$((i-10)).txt > /dev/null 2>&1
    [ $((i % 50)) -eq 0 ] && sync
done
sync; sudo umount /mnt/advfs-test 2>/dev/null
advfsdb /tmp/b2_rc1.img verify 2>&1 | tee /tmp/b2_rc1_verify.log
KASAN_HITS=$(sudo dmesg | grep -c 'BUG: KASAN' || echo 0)
echo "KASAN hits: $KASAN_HITS"
[ "$KASAN_HITS" -gt 0 ] && sudo dmesg | grep -A50 'BUG: KASAN' | head -80
sudo losetup -d "$LOOPDEV"; rm -f /tmp/b2_rc1.img
```

## Phase 3: FTX Agent Tests

Run each batch 2 test if it exists:

```bash
for t in test_ftx_rc1_regression test_ftx_lockdep_sbm \
         test_ftx_alloc_free_cycle test_ftx_mcell_persist \
         test_ftx_extent_agent test_ftx_mixed_dual_path \
         test_ftx_enospc_undo test_ftx_log_efficiency; do
    if [ -f ./${t}.sh ]; then
        echo "=== $t ==="; sudo rmmod advfs 2>/dev/null
        ./${t}.sh 2>&1 | tee /tmp/b2_${t}.log; echo ""
    else
        echo "SKIP: ${t}.sh not found"
    fi
done 2>&1 | tee /tmp/b2_ftx_tests.log
```

## Phase 4: Mixed Workload Stress

300-file create+delete+overwrite+reuse cycle on 128M image:

```bash
sudo dmesg -C; sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
mkfs_advfs -s 128m -d stresstest -f default /tmp/b2_stress.img
LOOPDEV=$(sudo losetup --find --show /tmp/b2_stress.img)
sudo mkdir -p /mnt/advfs-test; sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test

for i in $(seq 1 200); do
    sudo touch /mnt/advfs-test/mix_$i.txt 2>/dev/null || break
    echo "data-$i" | sudo tee /mnt/advfs-test/mix_$i.txt > /dev/null 2>&1
done; sync

for i in $(seq 1 2 200); do sudo rm -f /mnt/advfs-test/mix_$i.txt 2>/dev/null; done
for i in $(seq 2 2 200); do echo "updated-$i" | sudo tee /mnt/advfs-test/mix_$i.txt > /dev/null 2>&1; done; sync

for i in $(seq 201 300); do
    sudo touch /mnt/advfs-test/mix_$i.txt 2>/dev/null || break
    echo "new-$i" | sudo tee /mnt/advfs-test/mix_$i.txt > /dev/null 2>&1
done; sync

REMAINING=$(ls /mnt/advfs-test/mix_*.txt 2>/dev/null | wc -l)
echo "Files: $REMAINING (expect ~200)"
sudo umount /mnt/advfs-test
advfsdb /tmp/b2_stress.img verify 2>&1 | tee /tmp/b2_stress_verify.log

sudo mount -t advfs -o ro "$LOOPDEV" /mnt/advfs-test
SPOT_OK=0
for i in 2 50 100 200 250 300; do
    [ -f "/mnt/advfs-test/mix_$i.txt" ] || continue
    CONTENT=$(cat "/mnt/advfs-test/mix_$i.txt")
    [ $i -le 200 ] && EXP="updated-$i" || EXP="new-$i"
    [ "$CONTENT" = "$EXP" ] && SPOT_OK=$((SPOT_OK+1)) || echo "MISMATCH: mix_$i.txt"
done
echo "Spot check: $SPOT_OK pass"
sudo umount /mnt/advfs-test; sudo losetup -d "$LOOPDEV"; rm -f /tmp/b2_stress.img
```

## Phase 5: 100x Mount-Write-Create-Umount Cycles

```bash
mkfs_advfs -s 64m -d cycletest -f default /tmp/b2_cycle.img
LOOPDEV=$(sudo losetup --find --show /tmp/b2_cycle.img)
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
FAILURES=0
for i in $(seq 1 100); do
    sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); continue; }
    echo "cycle-$i" | sudo tee /mnt/advfs-test/hello.txt > /dev/null 2>&1
    sudo touch /mnt/advfs-test/cycle_$i.txt 2>/dev/null
    sync; sudo umount /mnt/advfs-test 2>/dev/null || FAILURES=$((FAILURES+1))
done
echo "100 cycles: $FAILURES failures" | tee /tmp/b2_cycles.log
advfsdb /tmp/b2_cycle.img verify 2>&1 | tee -a /tmp/b2_cycles.log
sudo losetup -d "$LOOPDEV"; rm -f /tmp/b2_cycle.img
```

## Phase 6: LOCKDEP Focused

200 rapid extends + 50 create+delete to exercise sbm_lock/log_lock/bmt_alloc_lock ordering:

```bash
sudo dmesg -C; sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
mkfs_advfs -s 64m -d locktest -f default /tmp/b2_lock.img
LOOPDEV=$(sudo losetup --find --show /tmp/b2_lock.img)
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test

for i in $(seq 1 200); do
    dd if=/dev/urandom bs=8192 count=1 2>/dev/null | \
        sudo dd of=/mnt/advfs-test/hello.txt conv=notrunc oflag=append bs=8192 2>/dev/null
done
for i in $(seq 1 50); do
    sudo touch /mnt/advfs-test/lock_$i.txt 2>/dev/null
    sudo rm -f /mnt/advfs-test/lock_$i.txt 2>/dev/null
done
sync; sudo umount /mnt/advfs-test; sudo losetup -d "$LOOPDEV"; rm -f /tmp/b2_lock.img

LOCKDEP_HITS=$(sudo dmesg | grep -ciE 'possible.*circular.*locking|inconsistent.*lock.*state')
echo "LOCKDEP violations: $LOCKDEP_HITS" | tee /tmp/b2_lockdep.log
[ "$LOCKDEP_HITS" -gt 0 ] && sudo dmesg | grep -iE 'possible|inconsistent' -B2 -A20 | head -80
```

## Phase 7: Sanitizer Sweep

```bash
echo "=== Sanitizer sweep ===" | tee /tmp/b2_sanitizers.log
for label_pat in "KASAN:KASAN" "UBSAN:UBSAN" "LOCKDEP:possible.*locking|inconsistent lock state" "BUG:BUG:" "WARNING:WARNING:"; do
    LABEL="${label_pat%%:*}"; PAT="${label_pat#*:}"
    COUNT=$(sudo dmesg | grep -ciE "$PAT" || echo 0)
    echo "$LABEL: $COUNT" | tee -a /tmp/b2_sanitizers.log
    [ "$COUNT" -gt 0 ] && sudo dmesg | grep -iE "$PAT" -B2 -A10 | head -60 | tee -a /tmp/b2_sanitizers.log
done
```

## Report Format

Write report to `tests/linux-module/results/phase3-1def-integration-report.md`:

```
════════════════════════════════════════════════════════
  Phase 3.1d-f Integration Test Report (FTX Agent Batch 2)
════════════════════════════════════════════════════════
Branch: main at <commit>
Kernel: 6.12.76-advfs-debug
Date: <date>

BUILD: Errors: <N>  Warnings: <N>

AUTOMATED SUITE: P1 <N>/27, P2 <N>/N, Regression: YES/NO

RC1 KASAN REGRESSION (PRIMARY GATE):
  KASAN hits: <N>  (MUST be 0)
  advfsdb verify: PASS/FAIL

FTX AGENT TESTS: (table of each test result)
STRESS TESTS: (mixed workload, 100x cycles, lockdep)
SANITIZERS: KASAN:<N> UBSAN:<N> LOCKDEP:<N> BUG:<N> WARNING:<N>

VERDICT: PASS / FAIL / PARTIAL

PASS = all hard gates green:
  [ ] Build 0 errors
  [ ] P1 >= 17/27
  [ ] RC1 KASAN: 0
  [ ] LOCKDEP: 0
  [ ] Mixed workload: verify clean + files survive
  [ ] 100x cycles: 0 failures
  [ ] Sanitizers: all zero
```

If any FAIL: include full diagnostic. Do NOT fix.
