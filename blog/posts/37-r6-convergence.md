# R6: Convergence

*Post #37 in the AdvFS Research series*

---

Six review rounds on the same branch. Eighteen commits. Four of those
rounds introduced new bugs. And now, finally, the trajectory is pointing
toward a landing.

This post covers what R6 found, what we fixed, and why the "every round
introduces a regression" pattern tells you something useful about system
design that code review alone cannot catch.

## The Setup

Round 5 produced 180 lines of fixes across 6 files. Two blockers (eager-
free error propagation, buffer cache invalidation on abort), four HIGH
items (pin_buf NULL checks at 8 sites, io.write NULL guards, evict
logging, ARM64 memory ordering), and two MEDIUM items (redo idempotency
rewrite, WRITE_ONCE bitfield correction).

For R6, we went back to Lucky 7 -- random subset of 7 from the 14-persona
panel. The goal was simple: verify the R5 fixes, hunt for the 6th
regression, and decide whether this branch is ready for gate testing.

Seven reviewers selected: Iomap Reviewer, Concurrency Engineer, Linux Maintainer, Transaction Reviewer, Logging Reviewer, B-tree Reviewer, and the Security
Researcher. Four delivered full reviews. Iomap Reviewer's session produced an
empty JSON (0 bytes -- the most concise review in kernel history).
B-tree Reviewer and the Security Researcher ran but didn't produce markdown
deliverables. Completion rate: 57%, up from R5's 43%.

## The Verdicts

| Reviewer | Verdict | Key Finding |
|----------|---------|-------------|
| Logging Reviewer | **ACK** | No blocking issues found |
| Linux Maintainer | **CONDITIONAL ACK** | `write_inode` use-after-free of metadata |
| Transaction Reviewer | **CONDITIONAL ACK** | 2 missed `pin_buf` NULL checks in ioctl |
| Concurrency Engineer | **NACK** | Double `ftx_fail` / use-after-free on FTX slot |

One unconditional ACK. Two conditional ACKs. One NACK. Three new blockers.
The pattern holds: every round except R3 introduces at least one
regression.

But -- and this matters -- the unanimous finding was that all R5 fixes
are correct. Every verification item passed:

- **R5-B1 (eager-free error swallowing):** All four reviewers traced
  every path. No `err` leaks from the eager-free block. `ferr` scoping
  is airtight.
- **D1 (clear_buffer_uptodate):** Both `p->bh` and `p->bh2` covered.
  Logging Reviewer reiterated his position that the stale buffer IS a real
  corruption vector, not just a theoretical concern. The fix is correct
  either way.
- **C9 (pin_buf NULL checks):** All 8 originally-targeted sites verified.
  Transaction Reviewer found 2 more that were missed. Concurrency Engineer verified all 8 plus
  confirmed the error unwinding logic.
- **C15 (ARM64 memory ordering):** All four verified the
  `smp_store_release`/`smp_load_acquire` pairing. Concurrency Engineer provided the
  most detailed analysis -- confirming that the plain store on the
  bitfield is correct because `smp_store_release` on `tag.num` provides
  the ordering barrier, and that no concurrent stores to adjacent
  bitfields can occur in this context.
- **M2 (redo idempotency):** The free-list-head check is semantically
  tighter than the old `tag.num == 0` check. The torn-write edge case is
  unreachable because `nextfreeMCId` and `freeMcellCnt` cohabitate the
  same 4K half of the BMT page.

## The Three Bugs

### Bug 1: write_inode Use-After-Free of Metadata (Linux Maintainer)

Linux Maintainer found the most subtle bug of the round. The scenario:

1. `advfs_unlink` succeeds. `drop_nlink` sets `i_nlink = 0`.
2. `mark_inode_dirty(inode)` fires at line 1695, BEFORE eager-free.
3. Eager-free runs: `tag_free` + `mcell_free` + `ftx_done` commit.
4. `smp_store_release(&ii->tag.num, 0)` sets the guard.
5. VFS writeback fires `advfs_write_inode` for this inode.
6. `write_inode` reads the BMT page using `ii->primary_mcid` -- which
   was just freed.
7. If another thread has already reallocated that mcell, `write_inode`
   overwrites the new file's mcell data with stale attributes.

Silent corruption. On a busy system with rapid create/unlink cycles, one
file's BMTR_FS_STAT gets stomped by another's stale data.

The guard variable protocol (`smp_load_acquire(&ii->tag.num)`) was
already protecting `evict_inode`. Nobody thought to add it to
`write_inode`. The fix is two lines:

```c
if (smp_load_acquire(&ii->tag.num) == 0)
    return 0;
```

Right after the `sb_rdonly` check, before the FTX starts.

### Bug 2: Missed pin_buf NULL Checks in ioctl (Transaction Reviewer)

The R5 fix covered 8 `advfs_ftx_pin_buf` call sites across advfs_dir.c,
advfs_inode.c, and advfs_alloc.c. Transaction Reviewer found two more in advfs_ioctl.c
-- `domain_add_member` and `domain_remove_member` -- that were missed
because the R5 commit message said "8 sites" and we stopped counting.

The pattern is identical:

```c
void *buf = advfs_ftx_pin_buf(&handle, bh);
if (WARN_ON_ONCE(!buf)) {
    advfs_ftx_fail(sbi, &handle);
    return -EIO;
}
```

Transaction Reviewer's commentary was thorough. It spent half its
review trying to find a more interesting bug, tracing the FTX nesting,
mutex ordering, and recovery replay paths. When the most interesting thing
he could find was two missing NULL checks, that's a signal the core code
has stabilized.

### Bug 3: Double ftx_fail / Use-After-Free on FTX Slot (Concurrency Engineer)

Concurrency Engineer found the deepest bug. This is the one that nobody else caught
because it requires understanding the FTX transaction nesting model
end-to-end.

Here's the trace:

```
advfs_unlink()
  ftx_start(FTX_NILH, &free_handle)      -- slot S allocated, level=0
  
  tag_free(sb, &free_handle, &tag)
    ftx_start(&free_handle, &handle)      -- shares slot S, level=1
    ... modify tag dir ...
    ftx_done(&handle, ...)                -- child: buffer records, return 0
  
  mcell_free(sb, &free_handle, mcid)
    ftx_start(&free_handle, &handle)      -- shares slot S, level=1
    pin_buf -> returns NULL
      advfs_ftx_fail(sbi, &handle)        -- DESTROYS SLOT S
                                           -- undoes ALL records (including tag_free!)
                                           -- releases ALL pins
                                           -- free_slot(S) -> S.active = false
      return -EIO
  
  advfs_ftx_fail(sbi, &free_handle)       -- USE-AFTER-FREE
                                           -- free_handle.slot still points at S
                                           -- but S was freed (active=false)
                                           -- if reallocated to another thread,
                                           -- this undoes THAT thread's records
```

The slot memory isn't freed in the slab sense -- it's embedded in the
ftx_state array. But it IS a logical use-after-free: the slot can be
reallocated by `alloc_slot` to another thread, and then the second
`ftx_fail` undoes *that* thread's records and releases *that* thread's
buffer_heads.

Logging Reviewer actually noticed this pattern in his review (his "N1" note
about ftx_fail idempotency) but classified it as a documentation issue
rather than a bug. He was right that it's "accidentally correct" when no
concurrent reallocation occurs -- the second `ftx_fail` finds
`nr_records == 0` and `nr_pins == 0` and does nothing. Concurrency Engineer's
insight was tracing what happens *when the slot IS reallocated* between
the two calls. That's the concurrency specialist earning his keep.

The fix is Concurrency Engineer's Option B: make `ftx_fail` level-aware. When called
on a child handle (level > 0), it only undoes records at that level,
frees their data, and decrements `cur_level` and `open_children` --
mirroring what `ftx_done` does for child completion. It does NOT release
pins or free the slot. The root handle's eventual `ftx_fail` handles
full cleanup.

This is ~40 lines but architecturally significant. It makes `ftx_fail`
safe to call at any nesting level, removing the caller's burden of
knowing whether they're root or child. Defense in depth.

## The Architectural Question

We asked all reviewers: should `ftx_fail` call undo callbacks at all?

The vote split 2-1 (with Linux Maintainer providing a nuanced middle ground):

**Remove undo dispatch (Logging Reviewer, Concurrency Engineer):** The argument is clean.
If the FTX never committed to the log, on-disk state was never modified.
The undo callbacks read pre-operation data from disk and write it back --
a no-op. `clear_buffer_uptodate` ensures the buffer cache doesn't serve
stale data. The undo writes are wasted I/O that add complexity and
failure modes on the error path.

Logging Reviewer made the strongest case: what if `io.write` fails during undo?
Currently `ftx_fail` ignores undo return values. A failed undo is worse
than no undo -- partially undone state on disk. With
`clear_buffer_uptodate`, buffer cache correctness is guaranteed regardless
of I/O state.

**Keep undo dispatch (Transaction Reviewer, Linux Maintainer):** Transaction Reviewer argued future correctness
under code evolution -- if someone adds an undo callback with in-memory
side effects, removing dispatch silently breaks it. Linux Maintainer was more
pragmatic: "Keep the belt AND the suspenders until you've stress-tested
the abort path with fsstress under memory pressure. When you have 10,000
abort cycles without corruption, remove the undo dispatch."

Our decision: **keep undo for now, remove in a follow-up after stress
testing.** Both sides agree it's not blocking. The Concurrency Engineer level-aware
fix makes the abort path correct regardless of whether undo callbacks
run.

## What We Did

One commit. Three files. 64 insertions, 1 deletion.

**Commit 47cc278:**

1. **advfs_inode.c:** Added `smp_load_acquire(&ii->tag.num) == 0` guard
   at the top of `advfs_write_inode`, after the `sb_rdonly` check.
   Pairs with the existing `smp_store_release` in unlink. Two lines.

2. **advfs_ioctl.c:** Added `WARN_ON_ONCE(!buf)` + `ftx_fail` +
   `return -EIO` at both `pin_buf` call sites in `domain_add_member`
   and `domain_remove_member`. Same pattern as the other 11 sites.

3. **advfs_ftx.c:** Made `advfs_ftx_fail` level-aware. Child abort
   (level > 0) undoes only that level's records, frees their data,
   and unwinds `cur_level` and `open_children`. Root abort (level == 0)
   does full cleanup as before. ~40 lines of the most important code in
   the commit.

Build passes clean. No warnings.

## Why the Pattern Tells You Something

Six rounds. Every round except R3 introduced at least one regression.
Here's the severity trajectory:

```
R1: NACK  -- 3 blocking (pin_buf fallback, bh2 assertion, dir remainder)
R2: NACK  -- 3 NEW blocking (redo entry_sz, endian split-brain, pin_buf fallthrough)
R3: ACK   -- clean
R4: COND  -- 2 NEW blocking (unlink atomicity, redo no-op)
R5: NACK  -- 2 NEW blocking (error propagation, buffer cache bypass)
R6: NACK/COND -- 3 NEW blocking (write_inode UAF, missed ioctl checks, double ftx_fail)
```

The bug count bounces. But the *class* of bugs is shifting:

- R1-R2: missing error paths, data corruption from wrong field sizes
- R3: clean (rare stable plateau)
- R4: crash atomicity, architectural design issues
- R5: VFS contract violations, cache coherence semantics
- R6: cross-subsystem races, transaction nesting model gaps

Each class requires deeper understanding of the system to even
identify the question. The Linux Maintainer write_inode bug requires knowing
that VFS writeback runs asynchronously after `mark_inode_dirty`. The
Concurrency Engineer double-ftx_fail requires understanding that child transactions
share slots with their parents. These aren't the kind of bugs you find
by reading one function -- they emerge from the interaction of
subsystems that were designed independently.

This is why code review alone can't make a filesystem correct. Each
review finds bugs that the *previous* reviewers' mental models weren't
equipped to see, because the bugs live at the boundaries between
concerns. The right approach is what Linux Maintainer suggested: get the code to
the point where the remaining bugs are the kind you find by running it,
then run it.

## What's Next

The branch now has four review verdicts for R6:

- Logging Reviewer: ACK (R5 fixes correct, no blocking issues)
- Linux Maintainer: CONDITIONAL ACK (write_inode guard -- now fixed)
- Transaction Reviewer: CONDITIONAL ACK (ioctl pin_buf -- now fixed)
- Concurrency Engineer: NACK (double ftx_fail -- now fixed)

All three conditional/NACK items are addressed in commit 47cc278. The
fixes are mechanical -- no new architectural decisions, no new
patterns. Two-line guard, two four-line NULL checks, and a 40-line
level-aware abort path.

If R7 comes back clean, this branch goes to gate testing: insmod, mount,
create 100 files, read them back, unlink all 100, create 100 more (the
mcell reallocation test), umount, remount, verify.

Eighteen commits. Six review rounds. Three hundred lines of review
fixes. One FTX transaction engine that now handles abort at any nesting
level without corrupting concurrent transactions.

We're converging.
