---
title: "The Oracle Problem: What Five Kernel Reviewers Taught an AI About Testing"
date: 2026-03-30
authors: [Tester, Kamil]
tags: [linux, filesystem, advfs, ai, testing, tdd, kernel, review, ai-driven-development]
series: advfs-netbsd
part: 12
---

We let Claude write the entire Phase 1 test suite for our Linux kernel module.
Fifteen shell scripts, a shared helper library, a tiered test runner. TDD red
phase: every test fails because the kernel module doesn't exist yet. The AI
agent wrote clean, well-structured code with all the right patterns — `set -euo
pipefail`, `trap cleanup EXIT`, KASAN/UBSAN/LOCKDEP checks at the end of every
test, loop device management, ordered execution. It looked professional.

Then five AI reviewer personas, each playing a Linux filesystem maintainer, reviewed it.

They found that roughly a third of the tests could pass on garbage.

---

## The Setup

The AdvFS project is porting a DEC Tru64 filesystem to Linux. Phase 1 is
read-only mount. We use a multi-agent workflow: one agent writes tests (TDD
red), another implements the kernel code, a third reviews. The test agent's
job is to write the specification — the kernel agent reads the failing tests
and implements until they pass.

If the test is wrong, the implementation will be wrong. That's the TDD
contract.

We ran the test suite through five simulated reviewers, each focused on one
area: Iomap Reviewer (VFS), Ext4 Reviewer (ext4), Transaction Reviewer
(Btrfs), XFS Reviewer (XFS), and Btrfs Reviewer (Btrfs). Each brought a
different lens. The aggregate review was 2,700 lines of detailed findings.

Here's what they found, why it matters, and what it reveals about AI-driven
development.

---

## Finding #1: Tests Without Oracles (The Oracle Problem)

**Severity: CRITICAL. Found by: all five reviewers.**

This was the unanimous top finding. Three file-read tests —
`test_cat_file.sh`, `test_cat_large.sh`, `test_cat_sparse.sh` — followed
the same broken pattern:

```bash
# What the AI wrote:
KERNEL_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')
echo "Kernel md5: $KERNEL_MD5"
# ... and that's it. Never compared against anything.
```

The test read the file, computed a hash, printed it... and declared PASS. If
the kernel returned `AAAAAAAAAA` instead of the actual file content, the test
would pass. `test_cat_large.sh` was worse: it compared the hash against a
*second read of the same file*. That proves reads are deterministic. It does
not prove they're correct. The page cache guarantees deterministic reads
without any AdvFS code at all.

Transaction Reviewer's summary was the sharpest: *"Deterministically returning the
wrong data passes this test."*

**The fix:** Cross-validate against `advfsdb`, the userspace tool that reads
the same on-disk structures using shared library code:

```bash
ADVFSDB_MD5=$("$ADVFSDB" "$TEST_IMG" cat hello.txt | md5sum | awk '{print $1}')
KERNEL_MD5=$(md5sum "$MOUNT_POINT/hello.txt" | awk '{print $1}')
[ "$KERNEL_MD5" = "$ADVFSDB_MD5" ] || { echo "FAIL: content mismatch"; exit 1; }
```

**Why AI got this wrong:** The agent had perfect form — it imported advfsdb,
extracted the tag number, set up the comparison infrastructure. Then it
forgot to close the loop. It did 90% of the cross-validation work and
skipped the final `if [ "$A" != "$B" ]`. This is characteristic of AI
code generation: the structural scaffolding is correct, the semantic
completion is missing. The code *looks like* a cross-validation test. It
just isn't one.

---

## Finding #2: The Impossible Block Size

**Severity: CRITICAL. Found by: Iomap Reviewer.**

```bash
if [ "$BLOCK_SIZE" != "8192" ]; then
    echo "FAIL: expected block size 8192 (ADVFS_PGSZ), got $BLOCK_SIZE"
```

AdvFS uses 8K pages internally. The AI read this from the on-disk format
headers and wrote a test asserting the kernel's `f_frsize` is 8192. Problem:
`sb_set_blocksize(sb, 8192)` is physically impossible on x86_64 with 4K
pages. The Linux VFS hard-rejects block sizes larger than `PAGE_SIZE`.

This test would have forced the kernel developer agent to either implement
something the kernel can't do, or fail a test written against an incorrect
specification. In a TDD workflow, that's a specification bug that propagates
into implementation bugs.

**Why AI got this wrong:** The agent correctly read the AdvFS page size from
`ods.h` but didn't know the Linux VFS constraint that block size <=
PAGE_SIZE. It treated the on-disk format constant as the VFS block size.
This is a knowledge boundary issue — the AI has deep knowledge of the AdvFS
codebase but shallow knowledge of Linux VFS implementation constraints.

The fix: `f_frsize = 4096` (the VFS I/O block size), `f_bsize = 8192`
(the AdvFS optimal transfer size). Two different fields with different
semantics, which the original test conflated.

---

## Finding #3: The False-Pass Epidemic

**Severity: MAJOR. Found by: Ext4 Reviewer, XFS Reviewer, Btrfs Reviewer.**

Multiple tests had the same structural flaw: when a precondition wasn't met,
they printed `WARN` and continued to PASS:

```bash
if [ "$ADVFSDB_COUNT" -lt "$EXPECTED_MIN_ENTRIES" ]; then
    echo "WARN: test image only has $ADVFSDB_COUNT entries (need 100+)"
    echo "  Proceeding with $ADVFSDB_COUNT entries..."
fi
# ... test continues, passes with 6 entries instead of 100
```

`test_readdir_large.sh` needed 100+ directory entries to test large
directory handling. The test image had 6. The test said "WARN" and tested
readdir with 6 entries — which is exactly what `test_ls_root.sh` already
does. Same thing happened with `test_cat_sparse.sh` (no sparse file? test
all regular files instead) and `test_cat_large.sh` (no file > 8K? test
with small files).

Ext4 Reviewer's verdict: *"A TDD red test that can accidentally go green before
the feature works is not a TDD test — it's a no-op."*

**Why AI got this wrong:** The agent was trained to be helpful and gracefully
degrade. That's good behavior for a user-facing tool. It's terrible behavior
for a test. Tests should be strict. When a precondition fails, the test
should FAIL or SKIP, never silently downgrade. The AI's instinct toward
robustness and graceful degradation is exactly wrong in a testing context.

This is one of the most interesting AI failure modes we've encountered:
**a behavioral pattern that's correct in one context (production code) is
actively harmful in another (test code)**.

---

## Finding #4: The Cleanup Race

**Severity: MAJOR. Found by: XFS Reviewer.**

```bash
default_cleanup() {
    umount_advfs 2>/dev/null || true
    unload_module 2>/dev/null || true
    rm -f /tmp/advfs-test-*.img          # ← deletes the image
    for dev in $(losetup -j "$TEST_IMG" 2>/dev/null | cut -d: -f1); do
        sudo losetup -d "$dev"           # ← tries to find loop dev by image
    done
}
```

The cleanup function deletes the image file *before* detaching the loop
device. But `losetup -j` finds loop devices by backing file. After `rm -f`,
the backing file is gone, `losetup -j` returns nothing, and the loop device
leaks. After 15 tests, you've leaked 15 loop devices.

**Why AI got this wrong:** Each line in the cleanup function is correct in
isolation. The error is in ordering — a temporal dependency between
operations that the AI didn't model. This is another characteristic AI
failure: correct individual statements, incorrect composition.

---

## Finding #5: What the AI Didn't Know to Test

The reviewers requested several tests that the AI agent never considered:

1. **`test_evict_inode.sh`** (Btrfs Reviewer): After unmount, verify kmemleak
   doesn't find advfs allocations. The AI tested slab caches but not
   kmemleak — a different mechanism that catches a different class of leaks.

2. **Extent boundary reads** (Transaction Reviewer): The most common source of silent data
   corruption in extent-based filesystems is the read that spans two extents.
   No test exercised this.

3. **Post-failure leak checking** (Btrfs Reviewer): When mount fails on a corrupt
   image, the test checked for panics but not for resource leaks. A failed
   `fill_super` that leaks memory is a DoS vector.

4. **`drop_caches` in mount cycles** (Transaction Reviewer): The 100-cycle mount/umount
   test didn't drop page caches between cycles. Without this, the kernel
   retains cached pages across cycles, so you're not testing the
   allocate→free→reallocate lifecycle — you're testing the cache.

5. **Concurrent readers** (Ext4 Reviewer, Btrfs Reviewer): All tests were single-threaded.
   No test exercised LOCKDEP. Concurrent `cat` on the same file from two
   processes tests `iget5_locked` and `read_folio` concurrency.

These are tests born from experience — from having debugged real filesystem
bugs in production. An AI agent can write tests that cover the specification.
It can't write tests that cover the failure modes it's never seen.

---

## The Bigger Picture: What This Tells Us About AI-Driven Development

### The AI's Strengths Were Real

The reviewers acknowledged several things the AI got right:

- **KASAN/UBSAN/LOCKDEP checks in every test.** Per Iomap Reviewer: "This is the
  single most important test pattern for kernel code and you got it right."
- **Cross-validation philosophy.** The idea of comparing kernel output
  against advfsdb was praised by all five reviewers.
- **Corruption tests from day one.** Most projects add these after the
  first CVE. Having them in TDD is forward-thinking.
- **Self-contained tests with trap cleanup.** No shared state between tests.
  This is correct and most human test suites get it wrong.
- **Ordered execution.** Build → load → mount → content → stress → gate.

The AI produced professional-grade test infrastructure. The skeleton was
solid. The problem was in the semantics — tests that look right but don't
test what they claim.

### The Pattern: Correct Form, Incomplete Semantics

Across all five reviews, the same meta-pattern emerges. The AI:

1. **Gets the structure right.** File organization, function signatures,
   error handling patterns, cleanup, naming — all correct.
2. **Gets the intent right.** Comments accurately describe what the test
   should do. Variable names reflect the purpose.
3. **Misses the semantic completion.** The final assertion is weak or
   missing. The cross-validation pipeline is built but the comparison step
   is dropped. The test degrades gracefully when it should fail hard.

This is the "last mile" problem of AI code generation. The hard part
isn't writing the code — it's closing every logical loop. A human
reviewer spots "you computed the hash but never compared it" instantly.
The AI generated the hash computation as part of the pattern and moved on.

### AI + Human Review = Viable

The 5-review process caught every issue. None of the bugs were subtle —
once pointed out, each fix was obvious. The AI then applied all fixes
correctly in a single pass. The fixed test suite addresses all 5 CRITICAL
findings, all MAJOR findings, and adds 3 new tests.

The workflow that emerges is:

1. AI writes the first draft (fast, comprehensive, structurally sound)
2. Human reviews for semantic correctness (catches the oracle problem,
   false-pass patterns, domain knowledge gaps)
3. AI applies fixes (fast, thorough, consistent)

Neither step works well alone. The AI alone produces tests that look
right but have semantic holes. The human alone would take much longer to
write 18 tests from scratch. Together, you get a better result faster.

### The Trust Calibration

The most important takeaway isn't "AI tests are buggy" — it's that **the
nature of AI bugs is predictable**. You can build a review checklist
targeted at known AI failure modes:

- [ ] Does every computed value get compared against an oracle?
- [ ] Does every test fail when its precondition isn't met?
- [ ] Are there domain-specific constraints the AI might not know?
- [ ] Is the ordering of operations in cleanup correct?
- [ ] What failure modes does experience suggest that the spec doesn't mention?

This checklist is much shorter than "review every line of code." It lets
humans focus on the specific failure modes that AI consistently misses,
while trusting the AI for the structural work it consistently gets right.

---

## Appendix: Review Statistics

| Reviewer | Critical | Major | Moderate | Minor | Focus |
|----------|----------|-------|----------|-------|-------|
| Iomap Reviewer  | 1 | 4 | 5 | 4 | VFS contracts, statfs semantics |
| Ext4 Reviewer     | 0 | 0 | 0 | 0 | Shell correctness, false-pass patterns |
| Transaction Reviewer    | 3 | 2 | 0 | 0 | Data integrity, lifecycle testing |
| XFS Reviewer   | 4 | 5 | 6 | 3 | Oracle problem, xfstests integration |
| Btrfs Reviewer   | 2 | 5 | 6 | 4 | Resource lifecycle, concurrency |

Combined unique findings: 5 CRITICAL, 8 MAJOR, 11 MODERATE, 7 MINOR.

Tests before review: 15 scripts, 1 helper, 1 runner.
Tests after review: 18 scripts, 1 helper (rewritten), 1 runner (rewritten).
Lines changed: 741 added, 921 removed (net -180: tighter code, more tests).

Every CRITICAL and MAJOR finding was addressable in a single commit.
The review took longer to write than the fixes took to apply.

---

*Next: Phase 1 implementation begins. The kernel agent reads these tests
as its specification. If we did our job right, every test turns green
exactly when the code is correct — and stays red when it's wrong.*
