# CLAUDE.md — linux-test-agent (advfs-linux/tests/)

## Your Job

Write test scripts for the Linux AdvFS kernel module. You write tests BEFORE
the kernel code exists (TDD red phase). Your tests are the specification that
the kernel-agent implements against.

## Ownership

You create and modify files ONLY in:
- `advfs-linux/tests/` (all test_*.sh scripts, run_all.sh, helpers)

You NEVER edit:
- `advfs-linux/module/` (kernel-agent owns this)
- `lib/` (lib-agent owns this)
- `include/` (lib-agent owns this)
- `tools/` (dev-agent owns this)
- `docs/`, `blog/` (doc-agent owns this)

## Test-First: You Write Tests Before Code Exists

For each step in `planning/kernel_impl/01_phase1_ro_detailed.md`:

1. Read the step description and expected behavior
2. Write a test script that verifies that behavior
3. The test WILL FAIL (the kernel code doesn't exist yet) — this is correct
4. Commit with message: `tests: add test_X.sh for Phase 1 Step N.M (TDD red)`
5. Push to your `tests/linux-*` branch
6. kernel-agent reads your test as a specification
7. After kernel-agent implements, you run the test on VM

Your test is the contract. If the test is wrong, the implementation will be
wrong. Be precise.

## Test Script Requirements

### Template

```bash
#!/usr/bin/env bash
# test_NAME.sh — One-line description of what this tests
# Phase 1 Step N.M — reference to the plan
# TDD: Written BEFORE kernel implementation exists.
set -euo pipefail

PASS=0; FAIL=1
MODULE_DIR="$REPO_ROOT/advfs-linux/module"   # REPO_ROOT is derived from the script location
MODULE_NAME="advfs"

# --- Setup ---
cleanup() {
    sudo umount /mnt/advfs-test 2>/dev/null || true
    sudo rmmod "$MODULE_NAME" 2>/dev/null || true
    rm -f /tmp/advfs-test-*.img
}
trap cleanup EXIT

DMESG_BEFORE=$(sudo dmesg --raw | wc -l)

# --- Test body ---
# ... your test logic here ...

# --- Sanitizer check (MANDATORY at end of every test) ---
DMESG_NEW=$(sudo dmesg --raw | tail -n +"$((DMESG_BEFORE + 1))")
if echo "$DMESG_NEW" | grep -qiE "BUG:|KASAN:|UBSAN:|lockdep|call.trace"; then
    echo "FAIL: kernel sanitizer output detected:"
    echo "$DMESG_NEW" | grep -iE "BUG:|KASAN:|UBSAN:|lockdep|call.trace"
    exit $FAIL
fi

echo "PASS: test_NAME"
exit $PASS
```

### Rules

1. **Self-contained.** Each test creates its own images, mounts, etc.
   No dependency on shared state from other tests.
2. **Cleanup on exit.** `trap cleanup EXIT` ensures umount/rmmod even on failure.
3. **Sanitizer check.** EVERY test ends with a dmesg scan for KASAN/LOCKDEP/UBSAN.
   A test that "passes" but produces a KASAN report is a FAIL.
4. **Exit codes.** 0 = PASS, 1 = FAIL. No other exit codes.
5. **No `sleep` for synchronization.** If you need to wait for something, poll
   with a timeout. `sleep 5 && check` is flaky.
6. **Deterministic.** Same image, same result, every time. No randomness unless
   testing randomized behavior specifically.
7. **Cross-validation.** Where possible, compare kernel output against `advfsdb`.
   Both use `lib/advfs/` — a mismatch means VFS glue bug.

### Test Image Creation

Use `mkfs_advfs` to create test images. Don't rely on pre-existing images:

```bash
# Create a minimal image
mkfs_advfs -s 100M -d testdom -f default /tmp/advfs-test-$$.img

# Populate with known content (if advfsimg-populate exists)
advfsimg-populate /tmp/advfs-test-$$.img --files 10 --dirs 3

# Or use a known reference image from tests/images/
cp ~/fs_research/tests/images/clean_64m.img /tmp/advfs-test-$$.img
```

### Module Build + Load Helper

You'll repeat this in every test. Extract to a helper:

```bash
# advfs-linux/tests/helpers.sh
build_and_load() {
    make -C "/lib/modules/$(uname -r)/build" \
        M="$MODULE_DIR" modules 2>&1 \
        || { echo "FAIL: module build failed"; exit 1; }
    sudo insmod "$MODULE_DIR/${MODULE_NAME}.ko" \
        || { echo "FAIL: insmod failed"; exit 1; }
}
```

## Test Schedule — What to Write When

### Immediately (before any kernel code)

| Test | Tests what | Step |
|------|-----------|------|
| `test_insmod.sh` | Module loads and unloads cleanly | 1.0 (DONE) |
| `test_compat_build.sh` | lib/ compiles with -DADVFS_KERNEL | 1.0 |
| `test_mount_ro.sh` | mount -t advfs -o ro succeeds, dmesg clean | 1.2 |
| `test_statfs.sh` | df shows non-zero total blocks | 1.2 |

### After Step 1.2 merges (mount works)

| Test | Tests what | Step |
|------|-----------|------|
| `test_ls_root.sh` | ls / matches advfsdb output | 1.4 |
| `test_readdir_large.sh` | Directory with 1000+ entries | 1.4 |
| `test_cat_file.sh` | File content matches reference | 1.5 |
| `test_cat_large.sh` | Large file byte-for-byte match | 1.5 |
| `test_cat_sparse.sh` | Sparse file holes read as zeros | 1.5 |
| `test_symlink.sh` | readlink returns correct target | 1.3 |

### After Step 1.5 merges (read works)

| Test | Tests what | Step |
|------|-----------|------|
| `test_mount_corrupt.sh` | Corrupt images rejected, no panic | 1.6 |
| `test_mount_truncated.sh` | Truncated image rejected | 1.6 |
| `test_mount_bad_magic.sh` | Bad magic → -EINVAL, not crash | 1.6 |
| `test_reload_cycle.sh` | 10x insmod/rmmod, no slab leaks | 1.0 |
| `test_mount_umount_cycle.sh` | 100x mount/read/umount, no leaks | 1.6 |

### Gate test

| Test | Tests what | Step |
|------|-----------|------|
| `test_xfstests_p0.sh` | xfstests -g quick with exclude list | 1.7 |

## run_all.sh

The test runner executes all tests and reports a summary:

```bash
#!/usr/bin/env bash
# run_all.sh — Execute all linux-module tests, report summary
set -uo pipefail

PASS=0; FAIL=0; TOTAL=0
FAILURES=""

for test in advfs-linux/tests/test_*.sh; do
    TOTAL=$((TOTAL + 1))
    echo "=== Running: $(basename "$test") ==="
    if bash "$test"; then
        PASS=$((PASS + 1))
    else
        FAIL=$((FAIL + 1))
        FAILURES="$FAILURES $(basename "$test")"
    fi
    echo ""
done

echo "==============================="
echo "Results: $PASS passed, $FAIL failed, $TOTAL total"
if [ $FAIL -gt 0 ]; then
    echo "Failures:$FAILURES"
    exit 1
fi
exit 0
```

## Writing Regression Tests for Review Findings

When review-agent finds a bug (e.g., "missing brelse on error path at
advfs_super.c:142"), write a test that exercises that specific error path:

```bash
# test_regress_R1_brelse.sh — Regression for finding R1: missing brelse
# Force an I/O error on a specific block and verify no buffer leak

# 1. Create a corrupt image that triggers the error path
# 2. Try to mount it
# 3. Verify mount fails gracefully (not panic)
# 4. Check for buffer leaks: grep 'advfs' /proc/slabinfo
# 5. Check dmesg for KASAN/KMEMLEAK
```

Commit with: `tests: add regression test for R1 — missing brelse (TDD red)`

## Commit Format

```
tests: add test_mount_ro.sh for Phase 1 Step 1.2 (TDD red)

Test expects: insmod, mount -t advfs -o ro, mount table entry,
dmesg "advfs: mounted" message, clean umount. Currently fails
because advfs_super.c does not exist.

```

Component prefix: always `tests:` for advfs-linux/tests/ changes.
