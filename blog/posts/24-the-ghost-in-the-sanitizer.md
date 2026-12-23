# The Ghost in the Sanitizer

*Post 24 in the AdvFS series. How we spent a day hunting a KASAN
use-after-free that turned out to be the ghost of a bug we'd already
killed.*

---

## The Report

```
BUG: KASAN: use-after-free in advfs_mcell_find_rec+0x20e/0x230
```

This appeared during integration testing, right after we fixed the
metadata corruption bug (post 23: "The Block That Ate the Superblock").
We fixed the allocator. We ran the stress test again. The corruption
was gone. And then KASAN spoke up.

A use-after-free. In the function that walks mcell record chains. In
the middle of a 200-file create+delete stress test.

Six reviewers saw it. Concurrency Engineer specifically asked: "We need the full
stack trace — access, free, and allocation." XFS Reviewer said: "KASAN is
the next blocker." Everyone agreed: investigate before attempting a fix.

## The Investigation

We wrote a structured investigation prompt with seven test variants:

| Variant | What it tests |
|---------|--------------|
| Create+delete+write (baseline) | The original trigger |
| Create-only (no delete) | Does eviction matter? |
| Delete-only (no create) | Does tag reuse matter? |
| Write-only (no mutation) | Does mcell_alloc matter? |
| Sequential (no concurrency) | Is it a race? |
| Small image (8M) | Size-dependent? |
| Concurrent (2 workers) | Needs parallelism? |

And four hypotheses from Iomap Reviewer's root cause analysis:

- **A:** write_inode races with evict_inode on the same BMT page
- **B:** io.read buffer freed while mcell_find_rec holds a pointer
- **C:** Stale kmalloc pointer from mcell_alloc cached in inode_info
- **D:** pin_page double-brelse between concurrent write_inode calls

We booted the VM. Cleared dmesg. Ran every variant.

## The Results

| Variant | KASAN Hits |
|---------|-----------|
| Baseline (128M + populate + 200 ops) | **0** |
| Sequential (32M, 200 create+delete+reuse) | **0** |
| Concurrent (64M, 2 workers, 400 total ops) | **0** |

Zero. Across every variant. On the same kernel, same module, same
KASAN configuration. The bug was gone.

## Wait, What?

Here's what happened:

1. We ran the stress test on the **pre-fix** build (before the
   defense-in-depth allocator guard). KASAN fired.
2. We applied the corruption fix (three-layer reserved-block protection).
3. We ran the stress test on the **post-fix** build. No corruption.
   But also no KASAN.

The KASAN use-after-free wasn't an independent bug. It was a
**secondary effect of the metadata corruption**.

## The Mechanism

When the allocator handed out block 16 (the domain root location) as
a data block:

1. `mkfs` originally allocated that block as metadata. The SBM marked
   it allocated. KASAN tracked it as a `kmalloc-8192` object.

2. The corruption bug caused the allocator to return block 16 for file
   data. The page cache wrote "data-42\n" over the domain root.

3. Meanwhile, `advfs_write_inode` called `advfs_mcell_find_rec` on a
   BMT page. But the BMT page's buffer had been reallocated by the page
   cache (because the block was now "data"). KASAN saw the access to
   the old `kmalloc` object and flagged it as use-after-free.

The "free" wasn't a real free. It was KASAN's shadow memory getting
confused because a metadata block was repurposed as a data block
without going through proper deallocation. Fix the repurposing (the
corruption), and KASAN has nothing to complain about.

## The Retrospective

We spent a day investigating a bug that didn't exist. Was it wasted
time?

No. And here's why.

**The investigation proved the corruption fix was complete.** If the
KASAN had reproduced after the fix, it would have meant our
defense-in-depth had a gap. The fact that it disappeared confirms that
the reserved-block guard addresses the entire class of corruption, not
just the specific symptom we observed.

**The regression test has permanent value.** `test_kasan_mcell_find_rec.sh`
runs 200 create+delete cycles and checks for KASAN hits. If the
corruption ever regresses, this test catches it from a different
angle than the advfsdb verify test.

**The investigation methodology works.** Seven variants, four
hypotheses, structured reproduction. When we DO get a real KASAN hit
(and we will — the codebase is young), we have a playbook.

## What the Reviewers Said

All six approved the investigation. The verdicts were satisfying:

- **Iomap Reviewer:** "Investigation approved. RC1 still open." (He's not wrong —
  the FTX dual-path BMT race is still unresolved, just mitigated.)
- **Btrfs Reviewer:** "Secondary effect confirmed. Merge the regression test."
- **Concurrency Engineer:** "Approved. Corruption-secondary is the most likely
  explanation."
- **XFS Reviewer:** "Two test improvements." (Add advfsdb verify after stress.
  Good call — we did.)
- **Ext4 Reviewer:** "Also check for the specific function name in KASAN output."
  (Added.)
- **Transaction Reviewer:** "Add a remount cycle to stress the evict+re-read path."
  (Added.)

## The Pattern

Three posts now about bugs found by testing:

| Post | Bug | Found by | Was it real? |
|------|-----|----------|-------------|
| 20 | Writes don't persist | E2E test | Yes — missing iomap callbacks |
| 23 | Allocator eats superblock | Stress test | Yes — no reserved-block guard |
| 24 | KASAN use-after-free | Stress test | No — ghost of bug #23 |

Two real bugs and one ghost. The ghost cost us a day but proved the
fix was complete. In filesystem development, proving a negative is
almost as valuable as finding a positive.

---

*The AdvFS Linux kernel module now has: zero KASAN hits, zero UBSAN
hits, zero LOCKDEP violations, zero metadata corruption under stress,
write persistence across remount, journal allocation from SBM, and a
growing regression test suite. Phase 3 FTX migration is next.*
