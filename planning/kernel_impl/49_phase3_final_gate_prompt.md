# Phase 3 Final Gate — Complete Validation

**Purpose:** Comprehensive final gate for Phase 3. All P0+P1 fixes merged,
multi-extent support merged, FTX operational log with 15 agents, recovery
engine, 1800 mount cycles proven. This gate determines if Phase 3 is DONE.

**CRITICAL:** This gate MUST run on the `kernel/fix-enospc-cascade` branch,
which contains three critical bug fixes that make file creation work:

1. **SBM goto bug** (`advfs_alloc.c`): `goto done_scan` skipped trailing
   free-run flush, losing ~60% of free space on every mount
2. **Missing dir free entry** (`mkfs main.c`): root directory had no free-space
   entry, causing ENOSPC on first file create
3. **4K/8K buffer mismatch** (`advfs_ftx.c`): `pin_page` returned 4K buffer
   on x86_64, but AdvFS pages are 8K — KASAN use-after-free on every write

These fixes were smoke-tested (mkfs 128MB + mount + create 6 files + read-back
+ unmount, zero KASAN/BUG/WARNING on 6.12.76-advfs-debug). The full gate below
validates at scale.

**Usage:** `Read planning/kernel_impl/49_phase3_final_gate_prompt.md and follow the instructions.`

**IMPORTANT:** No code changes. Report only. Write report to
`tests/linux-module/results/phase3-final-gate-report.md`

---

## Branch and Environment

```bash
cd ~/fs_research
git checkout kernel/fix-enospc-cascade
git log --oneline -5
uname -r
```

Kernel: `6.12.76-advfs-debug` (KASAN + LOCKDEP + UBSAN)

**Known benign:** mkfs doesn't write a clean shutdown marker in the log, so
every first mount after mkfs shows `advfs: dirty mount detected, starting
recovery`. This is harmless — recovery replays an empty log. Not a gate
failure. A future cleanup (mkfs writes clean log) will eliminate this message.

Clear dmesg:
```bash
sudo dmesg -C
```

---

## SECTION 1: Build (1 min)

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules 2>&1 | tee /tmp/gate_build.log
echo "Errors: $(grep -c 'error:' /tmp/gate_build.log)"
echo "Warnings: $(grep -c 'warning:' /tmp/gate_build.log)"
```

STOP if errors > 0.

---

## SECTION 2: Full Automated Suite (20 min)

```bash
cd ~/fs_research/tests/linux-module
sudo rmmod advfs 2>/dev/null
./run_all.sh 2>&1 | tee /tmp/gate_run_all.log
```

If stale module cascade, rerun individually:
```bash
for t in $(ls test_*.sh | sort); do
    sudo rmmod advfs 2>/dev/null
    echo "--- $t ---"
    timeout 180 bash ./$t 2>&1 || echo "FAIL_OR_TIMEOUT: $t"
    echo ""
done 2>&1 | tee /tmp/gate_isolated.log
```

Count: total pass / fail / skip / timeout.

---

## SECTION 3: 500x Mount Cycle Stress (10 min)

Previous crash point was ~85 cycles. We proved 1800 clean. Run 500 as
the gate standard:

```bash
echo "=== 500x mount cycles ==="
sudo dmesg -C
mkfs_advfs -s 64m -d cycletest -f default /tmp/gate_cycle.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_cycle.img)
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

FAILURES=0
for i in $(seq 1 500); do
    sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); echo "FAIL mount $i"; continue; }
    echo "cycle-$i" | sudo tee /mnt/advfs-test/hello.txt > /dev/null 2>&1
    sudo touch /mnt/advfs-test/file_$((i % 30)).txt 2>/dev/null
    sync
    sudo umount /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); echo "FAIL umount $i"; }
    [ $((i % 100)) -eq 0 ] && echo "  Cycle $i OK"
done

echo "500 cycles: $FAILURES failures"
advfsdb /tmp/gate_cycle.img verify 2>&1
sudo mount -t advfs -o ro "$LOOPDEV" /mnt/advfs-test 2>/dev/null
cat /mnt/advfs-test/hello.txt 2>/dev/null
sudo umount /mnt/advfs-test 2>/dev/null
sudo losetup -d "$LOOPDEV"; rm -f /tmp/gate_cycle.img
```

---

## SECTION 4: Concurrent FTX Tests (10 min)

```bash
echo "=== Concurrent FTX ==="
sudo rmmod advfs 2>/dev/null
for t in test_concurrent_ftx_commits test_concurrent_create_delete \
         test_concurrent_crash_recovery test_concurrent_4thread \
         test_lockdep_concurrent_commits; do
    [ -f ./${t}.sh ] || { echo "SKIP: $t"; continue; }
    echo "--- $t ---"
    sudo rmmod advfs 2>/dev/null
    timeout 300 bash ./${t}.sh 2>&1 || echo "FAIL: $t"
    echo ""
done 2>&1 | tee /tmp/gate_concurrent.log
```

---

## SECTION 5: Recovery Tests (10 min)

```bash
echo "=== Recovery ==="
sudo rmmod advfs 2>/dev/null
for t in test_recovery_clean_mount test_recovery_dirty_detect \
         test_recovery_synced_survives test_recovery_undo_incomplete \
         test_recovery_stress test_recovery_readonly_dirty \
         test_recovery_multiple_cycles; do
    [ -f ./${t}.sh ] || { echo "SKIP: $t"; continue; }
    echo "--- $t ---"
    sudo rmmod advfs 2>/dev/null
    timeout 300 bash ./${t}.sh 2>&1 || echo "FAIL: $t"
    echo ""
done 2>&1 | tee /tmp/gate_recovery.log
```

---

## SECTION 6: FTX Agent Tests (10 min)

```bash
echo "=== FTX agents ==="
sudo rmmod advfs 2>/dev/null
for t in test_ftx_rc1_regression test_ftx_lockdep_sbm \
         test_ftx_alloc_free_cycle test_ftx_mcell_persist \
         test_ftx_extent_agent test_ftx_mixed_dual_path \
         test_ftx_enospc_undo test_ftx_log_efficiency; do
    [ -f ./${t}.sh ] || { echo "SKIP: $t"; continue; }
    echo "--- $t ---"
    sudo rmmod advfs 2>/dev/null
    timeout 300 bash ./${t}.sh 2>&1 || echo "FAIL: $t"
    echo ""
done 2>&1 | tee /tmp/gate_ftx.log
```

---

## SECTION 7: Multi-Extent Validation (5 min)

Multi-extent (Phase 3.5) generated 4 of the 8 P0 bugs. Verify all fixed:

```bash
echo "=== Multi-extent ==="
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

mkfs_advfs -s 128m -d mxtest -f default /tmp/gate_mx.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_mx.img)
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test

# Create file, fragment SBM, force multi-extent
for i in $(seq 1 50); do
    sudo touch /mnt/advfs-test/frag_$i.txt 2>/dev/null
    dd if=/dev/urandom bs=8192 count=2 2>/dev/null | \
        sudo dd of=/mnt/advfs-test/frag_$i.txt bs=8192 2>/dev/null
done
sync
for i in $(seq 1 2 50); do
    sudo rm -f /mnt/advfs-test/frag_$i.txt 2>/dev/null
done
sync

# Write large file spanning holes (forces non-contiguous extents)
dd if=/dev/urandom bs=8192 count=30 2>/dev/null | \
    sudo dd of=/mnt/advfs-test/multiext.dat bs=8192 2>/dev/null
sync

SIZE=$(stat -c '%s' /mnt/advfs-test/multiext.dat 2>/dev/null)
MD5=$(md5sum /mnt/advfs-test/multiext.dat 2>/dev/null | awk '{print $1}')
echo "multiext.dat: $SIZE bytes, md5=$MD5"

# Remount verify (C1 fix: fill_inode with overflow chain)
sudo umount /mnt/advfs-test
sudo mount -t advfs -o ro "$LOOPDEV" /mnt/advfs-test
REMOUNT_MD5=$(md5sum /mnt/advfs-test/multiext.dat 2>/dev/null | awk '{print $1}')
echo "After remount: md5=$REMOUNT_MD5"
[ "$MD5" = "$REMOUNT_MD5" ] && echo "MULTI-EXTENT: PASS" || echo "MULTI-EXTENT: FAIL"

sudo umount /mnt/advfs-test
advfsdb /tmp/gate_mx.img verify 2>&1
sudo losetup -d "$LOOPDEV"; rm -f /tmp/gate_mx.img
```

---

## SECTION 8: 30-Minute Heavy Mixed Workload (30 min)

```bash
echo "=== 30-min heavy workload ==="
sudo dmesg -C
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

mkfs_advfs -s 256m -d heavytest -f default /tmp/gate_heavy.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_heavy.img)
sudo mkdir -p /mnt/advfs-heavy
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-heavy

START=$(date +%s); END=$((START + 1800)); ITER=0; ERRORS=0

while [ $(date +%s) -lt $END ]; do
    ITER=$((ITER + 1)); OP=$((ITER % 7))
    case $OP in
    0) sudo touch /mnt/advfs-heavy/h_$((ITER % 500)).txt 2>/dev/null ;;
    1) echo "d-$ITER" | sudo tee /mnt/advfs-heavy/h_$((ITER % 500)).txt > /dev/null 2>&1 ;;
    2) dd if=/dev/urandom bs=4096 count=1 2>/dev/null | sudo dd of=/mnt/advfs-heavy/h_$((ITER % 100)).txt conv=notrunc oflag=append bs=4096 2>/dev/null ;;
    3) sudo rm -f /mnt/advfs-heavy/h_$((ITER % 500)).txt 2>/dev/null ;;
    4) sudo mv /mnt/advfs-heavy/h_$((ITER % 500)).txt /mnt/advfs-heavy/r_$((ITER % 500)).txt 2>/dev/null ;;
    5) echo "ow-$ITER" | sudo tee /mnt/advfs-heavy/h_$((ITER % 200)).txt > /dev/null 2>&1 ;;
    6) sudo ln /mnt/advfs-heavy/h_$((ITER % 200)).txt /mnt/advfs-heavy/l_$((ITER % 200)).txt 2>/dev/null ;;
    esac
    [ $((ITER % 100)) -eq 0 ] && sync
    if [ $((ITER % 500)) -eq 0 ]; then
        ELAPSED=$(($(date +%s) - START))
        KASAN=$(sudo dmesg | grep -c 'BUG: KASAN' 2>/dev/null || echo 0)
        FILES=$(ls /mnt/advfs-heavy/ 2>/dev/null | wc -l)
        echo "  ${ELAPSED}s: $ITER ops, $FILES files, KASAN=$KASAN"
        [ "$KASAN" -gt 0 ] && { ERRORS=$((ERRORS+1)); break; }
    fi
done

TOTAL=$(($(date +%s) - START))
echo "Heavy: $ITER ops in ${TOTAL}s ($((ITER / (TOTAL+1)))/sec), errors=$ERRORS"
sync
sudo umount /mnt/advfs-heavy
advfsdb /tmp/gate_heavy.img verify 2>&1
sudo losetup -d "$LOOPDEV"; rm -f /tmp/gate_heavy.img
```

---

## SECTION 9: 4-Thread Concurrent Stress (15 min)

```bash
echo "=== 15-min 4-thread concurrent ==="
sudo dmesg -C
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

mkfs_advfs -s 256m -d conctest -f default /tmp/gate_conc.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_conc.img)
sudo mkdir -p /mnt/advfs-conc
sudo mount -t advfs "$LOOPDEV" /mnt/advfs-conc

END=$(($(date +%s) + 900))
for S in A B C D; do
    ( I=0; while [ $(date +%s) -lt $END ]; do
        I=$((I+1))
        sudo touch "/mnt/advfs-conc/${S}_$((I%200)).txt" 2>/dev/null
        echo "${S}-$I" | sudo tee "/mnt/advfs-conc/${S}_$((I%200)).txt" > /dev/null 2>&1
        [ $((I%3)) -eq 0 ] && sudo rm -f "/mnt/advfs-conc/${S}_$((I%200-100)).txt" 2>/dev/null
        [ $((I%50)) -eq 0 ] && sync
      done; echo "Stream $S: $I ops" ) &
done
wait; sync

FILES=$(ls /mnt/advfs-conc/ 2>/dev/null | wc -l)
KASAN=$(sudo dmesg | grep -c 'BUG: KASAN' 2>/dev/null || echo 0)
LOCKDEP=$(sudo dmesg | grep -ciE 'possible.*circular.*locking|inconsistent.*lock' 2>/dev/null || echo 0)
echo "4-thread: $FILES files, KASAN=$KASAN, LOCKDEP=$LOCKDEP"

sudo umount /mnt/advfs-conc
advfsdb /tmp/gate_conc.img verify 2>&1
sudo losetup -d "$LOOPDEV"; rm -f /tmp/gate_conc.img
```

---

## SECTION 10: Crash + Recovery (5x Cycles) (10 min)

```bash
echo "=== 5x crash+recovery ==="
sudo dmesg -C
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

mkfs_advfs -s 64m -d crashtest -f default /tmp/gate_crash.img

for C in $(seq 1 5); do
    echo "--- Crash cycle $C ---"
    LOOPDEV=$(sudo losetup --find --show /tmp/gate_crash.img)
    sudo mkdir -p /mnt/advfs-crash
    if sudo mount -t advfs "$LOOPDEV" /mnt/advfs-crash 2>/dev/null; then
        echo "synced-$C" | sudo tee /mnt/advfs-crash/hello.txt > /dev/null
        for i in $(seq 1 20); do
            sudo touch "/mnt/advfs-crash/c${C}_$i.txt" 2>/dev/null
            echo "c${C}-$i" | sudo tee "/mnt/advfs-crash/c${C}_$i.txt" > /dev/null 2>&1
        done
        sync
        for i in $(seq 21 40); do
            echo "dirty-${C}-$i" | sudo tee "/mnt/advfs-crash/d${C}_$i.txt" > /dev/null 2>&1
        done
        sudo umount -l /mnt/advfs-crash 2>/dev/null
    fi
    sudo losetup -d "$LOOPDEV" 2>/dev/null; sleep 1

    LOOPDEV=$(sudo losetup --find --show /tmp/gate_crash.img)
    if sudo mount -t advfs "$LOOPDEV" /mnt/advfs-crash 2>/dev/null; then
        [ -f /mnt/advfs-crash/hello.txt ] && echo "  hello.txt: $(cat /mnt/advfs-crash/hello.txt)" || echo "  hello.txt: MISSING"
        sudo umount /mnt/advfs-crash 2>/dev/null
    else
        echo "  Mount failed — trying RO"
        sudo mount -t advfs -o ro "$LOOPDEV" /mnt/advfs-crash 2>/dev/null && sudo umount /mnt/advfs-crash 2>/dev/null
    fi
    sudo losetup -d "$LOOPDEV" 2>/dev/null
done

advfsdb /tmp/gate_crash.img verify 2>&1
rm -f /tmp/gate_crash.img
```

---

## SECTION 11: xfstests — MANDATORY (30 min)

xfstests is installed at `/opt/xfstests` with `mkfs.advfs` and `fsck.advfs`
wrappers. This is a HARD gate requirement — Phase 3 cannot pass without it.

```bash
echo "=== xfstests (MANDATORY) ==="
sudo rmmod advfs 2>/dev/null

# Verify infrastructure
[ -x /opt/xfstests/check ] || { echo "FAIL: /opt/xfstests/check missing — run setup_xfstests.sh"; exit 1; }
[ -x /usr/local/bin/mkfs.advfs ] || { echo "FAIL: mkfs.advfs wrapper missing"; exit 1; }
[ -x /usr/local/bin/fsck.advfs ] || { echo "FAIL: fsck.advfs wrapper missing"; exit 1; }

# Run xfstests via our test script
if [ -f ./test_xfstests_p0.sh ]; then
    timeout 1800 bash ./test_xfstests_p0.sh 2>&1 | tee /tmp/gate_xfstests.log
    XFSTESTS_RC=$?
else
    # Run xfstests directly if test script is missing
    echo "test_xfstests_p0.sh not found — running xfstests directly"

    sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko 2>/dev/null

    # Create fresh test images
    sudo dd if=/dev/zero of=/opt/advfs-test-images/test.img bs=1M count=256 status=none
    sudo dd if=/dev/zero of=/opt/advfs-test-images/scratch.img bs=1M count=512 status=none

    TEST_LOOP=$(sudo losetup --find --show /opt/advfs-test-images/test.img)
    SCRATCH_LOOP=$(sudo losetup --find --show /opt/advfs-test-images/scratch.img)

    mkfs.advfs "$TEST_LOOP" 2>/dev/null
    mkfs.advfs "$SCRATCH_LOOP" 2>/dev/null

    sudo tee /opt/xfstests/local.config > /dev/null << EOF
export FSTYP=advfs
export TEST_DEV=$TEST_LOOP
export TEST_DIR=/mnt/advfs-test
export SCRATCH_DEV=$SCRATCH_LOOP
export SCRATCH_MNT=/mnt/advfs-scratch
export MKFS_OPTIONS=""
export MOUNT_OPTIONS=""
export FSCK_OPTIONS=""
EOF

    sudo mkdir -p /mnt/advfs-test /mnt/advfs-scratch

    # Build exclude args
    EXCLUDE_ARGS=""
    EXCLUDE_FILE="$HOME/fs_research/tests/linux-module/xfstests-exclude.txt"
    if [ -f "$EXCLUDE_FILE" ]; then
        RUNTIME_EXCLUDE="/tmp/xfstests-exclude-$$.txt"
        grep -v '^\s*#' "$EXCLUDE_FILE" | grep -v '^\s*$' > "$RUNTIME_EXCLUDE" 2>/dev/null || true
        [ -s "$RUNTIME_EXCLUDE" ] && EXCLUDE_ARGS="-X $RUNTIME_EXCLUDE"
    fi

    cd /opt/xfstests
    echo "Running xfstests -g quick..."
    sudo -E RESULT_BASE=/tmp/xfstests-results \
        ./check -g quick $EXCLUDE_ARGS 2>&1 | tee /tmp/gate_xfstests.log
    XFSTESTS_RC=$?
    cd ~/fs_research/tests/linux-module

    sudo losetup -d "$TEST_LOOP" 2>/dev/null
    sudo losetup -d "$SCRATCH_LOOP" 2>/dev/null
fi

# Parse results
echo ""
echo "=== xfstests results ==="
PASSED=$(grep -c ' [0-9]*s$' /tmp/gate_xfstests.log 2>/dev/null || echo 0)
FAILED=$(grep -c '\[failed' /tmp/gate_xfstests.log 2>/dev/null || echo 0)
NOTRUN=$(grep -c '\[not run\]' /tmp/gate_xfstests.log 2>/dev/null || echo 0)
echo "Passed: $PASSED  Failed: $FAILED  Not run: $NOTRUN"

if [ "$FAILED" -gt 0 ]; then
    echo ""
    echo "Failed tests:"
    grep '\[failed' /tmp/gate_xfstests.log
fi
```

---

## SECTION 12: Performance (5 min)

```bash
echo "=== Performance ==="
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
mkfs_advfs -s 256m -d perftest -f default /tmp/gate_perf.img
LOOPDEV=$(sudo losetup --find --show /tmp/gate_perf.img)
sudo mkdir -p /mnt/advfs-perf; sudo mount -t advfs "$LOOPDEV" /mnt/advfs-perf

echo "Sequential write (50MB):"
sudo dd if=/dev/zero of=/mnt/advfs-perf/hello.txt bs=1M count=50 conv=notrunc 2>&1 | grep -i copied

echo "1000 creates:"
S=$(date +%s%N); for i in $(seq 1 1000); do sudo touch /mnt/advfs-perf/p_$i.txt 2>/dev/null; done; sync
echo "  $((( $(date +%s%N) - S ) / 1000000))ms"

echo "1000 deletes:"
S=$(date +%s%N); for i in $(seq 1 1000); do sudo rm -f /mnt/advfs-perf/p_$i.txt 2>/dev/null; done; sync
echo "  $((( $(date +%s%N) - S ) / 1000000))ms"

sudo umount /mnt/advfs-perf; sudo losetup -d "$LOOPDEV"; rm -f /tmp/gate_perf.img
```

---

## SECTION 13: Final Sanitizer Sweep (1 min)

```bash
echo "=== FINAL SANITIZER SWEEP ==="
for label_pat in "KASAN:BUG: KASAN" "UBSAN:UBSAN" "LOCKDEP:possible.*circular.*locking|inconsistent lock state" "BUG:BUG:" "WARNING:WARNING:" "OOPS:Oops:" "PANIC:Kernel panic"; do
    LABEL="${label_pat%%:*}"; PAT="${label_pat#*:}"
    COUNT=$(sudo dmesg | grep -ciE "$PAT" || echo 0)
    echo "$LABEL: $COUNT"
    [ "$COUNT" -gt 0 ] && sudo dmesg | grep -iE "$PAT" -B2 -A10 | head -60
done
sudo dmesg > /tmp/gate_full_dmesg.txt
echo "Full dmesg: $(wc -l < /tmp/gate_full_dmesg.txt) lines"
```

---

## Report Format

Write to `tests/linux-module/results/phase3-final-gate-report.md`:

```
════════════════════════════════════════════════════════════════
  ADVFS Phase 3 Final Gate Report
════════════════════════════════════════════════════════════════

Branch: kernel/fix-enospc-cascade at <commit>
Kernel: 6.12.76-advfs-debug
Date: <date>
Module: ~6,350 lines, 15 FTX agents, 20 P0+P1 fixes + 3 ENOSPC cascade fixes
Tests: 88 scripts
ENOSPC fixes: SBM goto, dir free entry, 4K/8K pin_buf (see blog post #33)
Runtime: ~2.5 hours

BUILD:        <errors> errors, <warnings> warnings

AUTOMATED SUITE: <pass>/<total> (P1 baseline: 17/27)

500x MOUNT CYCLES: <failures> failures

CONCURRENT FTX: <table>
RECOVERY: <table>
FTX AGENTS: <table>
MULTI-EXTENT: PASS/FAIL
30-MIN WORKLOAD: <ops>, <ops/sec>, advfsdb=<result>
4-THREAD 15-MIN: <files>, KASAN=<N>, LOCKDEP=<N>, advfsdb=<result>
5x CRASH+RECOVERY: synced survived=<Y/N>, advfsdb=<result>
xfstests -g quick: <pass> passed / <fail> failed / <notrun> not run (MANDATORY)
PERFORMANCE: seq=<MB/s>, creates=<ms>, deletes=<ms>

SANITIZERS: KASAN=<N> UBSAN=<N> LOCKDEP=<N> BUG=<N> WARNING=<N>

════════════════════════════════════════════════════════════════
  VERDICT: PASS / FAIL / PARTIAL
════════════════════════════════════════════════════════════════

PASS = ALL of:
  [ ] Build: 0 errors
  [ ] P1 regression: >= 17/27
  [ ] 500x mount cycles: 0 failures
  [ ] Concurrent: all PASS (or SKIP if not found)
  [ ] Recovery: all PASS (or SKIP)
  [ ] Multi-extent: PASS
  [ ] 30-min workload: advfsdb clean, 0 KASAN
  [ ] 4-thread: advfsdb clean, 0 KASAN, 0 LOCKDEP
  [ ] 5x crash: synced data survives, advfsdb clean
  [ ] xfstests -g quick: 0 failures (excluding unsupported features)
  [ ] ALL sanitizers: zero

BLOCKING ISSUES: <details if any>
NON-BLOCKING: <observations>
```

If any FAIL: full diagnostic. Do NOT fix.

---

## Estimated Runtime

| Section | Time |
|---------|------|
| Build | 1 min |
| Automated suite | 20 min |
| 500x mount cycles | 10 min |
| Concurrent FTX | 10 min |
| Recovery | 10 min |
| FTX agents | 10 min |
| Multi-extent | 5 min |
| 30-min workload | 30 min |
| 4-thread 15-min | 15 min |
| 5x crash+recovery | 10 min |
| xfstests | 30 min (or SKIP) |
| Performance | 5 min |
| Sanitizer sweep | 1 min |
| **Total** | **~2.5 hours** |
