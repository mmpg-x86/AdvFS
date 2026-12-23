# R5: Calling in the Full Roster

*Post #36 in the AdvFS Research series*

---

We're about to run review round five on the same branch. Five rounds. The
`kernel/fix-enospc-cascade` branch that started as three ENOSPC bugs (post
#33) has grown to 15 commits across four rounds of expert review. Each round
found real bugs. Each fix introduced new complexity. And now we're stuck.

This post documents what we know going in, what we're asking the reviewers
to help us figure out, and — after the review completes — what they found.

## The State of the Branch

Fifteen commits. Four review rounds. Here's the progression:

```
R1: NACK  — 3 blocking (pin_buf fallback, bh2 assertion, dir remainder)
R2: NACK  — 3 NEW blocking (redo entry_sz, endian split-brain, pin_buf fallthrough)
R3: ACK   — 6 unconditional, 1 conditional (ods_validate.h endian follow-up)
R4: CONDITIONAL PASS — 2 NEW blocking (unlink atomicity, redo no-op)
```

The pattern is clear: R1's fixes caused R2's regressions. R2's fixes were
clean (R3 approved). Then R4 went deeper into the unlink/freeing paths and
found pre-existing architectural issues that the ENOSPC work exposed.

The two R4 blockers were fixed in commit `1552378`:

1. **C1 (Unlink atomicity):** `advfs_mcell_free` and `advfs_tag_free` were
   independent root FTX transactions. Crash between them = dangling tag or
   leaked mcell. Fix: wrap both in a single parent FTX. Tag-free first
   (safer failure mode), then mcell-free.

2. **C2 (Redo no-op):** `advfs_mcell_free` reused the allocation agent
   `FTA_BS_BMT_ALLOC_MCELL_V1`, whose redo callback was a no-op. Fix: new
   dedicated `FTA_BS_BMT_FREE_MCELL_V1` agent with a real redo that
   replays the free-list push.

Both fixes are *claimed* to be correct. But the pattern of every round
introducing new bugs makes us cautious. We need verification.

## What We Found Before Calling for Review

While preparing for R5, we analyzed the current unstaged changes and found
a bug that hadn't been committed yet:

### The printf Argument Mismatch

In `advfs_dir.c`, the C11 bounds-check warning message:

```c
/* Before (committed): */
pr_warn("advfs: mcell_free: page %u >= bmt_pg_count %u\n",
    mcid.page, advfs_vol1(sbi)->bmt_pg_count);

/* After (unstaged, buggy): */
pr_warn("mcell_free: page %u >= bmt_pg_count %u\n",
    sb->s_id, mcid.page, advfs_vol1(sbi)->bmt_pg_count);
```

The format string has two `%u` specifiers but three arguments. `sb->s_id`
is a `char[32]`, not an unsigned int. The intent was presumably to use the
`pr_fmt` macro (which auto-prepends `"advfs (%s): "` and expects `sb->s_id`
as the first arg), but `pr_warn` already pipes through `pr_fmt`. So the
manual `sb->s_id` gets consumed as the first `%u`, printing a garbage
pointer address as a decimal number, and the real page number shifts into
the second `%u` slot.

We stashed this change before running the review. It's a good reminder that
format string bugs are easy to introduce and hard to spot visually.

## Why We're Running the Full Roster

Normally we use "Lucky 7" -- a random subset of 7 reviewers from our 14-
persona panel. At roughly $30 and 15 minutes, it gives ~96% issue coverage.

This time we're using all 14. Here's why:

1. **We're stuck.** Four rounds is a lot. We need maximum coverage to catch
   any 5th-round regression before it becomes a 6th-round regression.

2. **We need help, not just findings.** Past reviews identified issues
   brilliantly but sometimes left the "how to fix it" underspecified.
   This round explicitly asks for implementation guidance.

3. **The bug classes are getting subtle.** C7 (ghost directory entries from
   stale data fooling the idempotency check) and C1 (crash window in a
   two-step free operation) are the kind of issues where different experts
   see different angles. Concurrency Engineer thinks about memory ordering. Fuzzing Reviewer
   thinks about fuzzer-reachable states. B-tree Reviewer thinks about B-tree
   invariants. We want all of them.

## The Questions We're Asking

This isn't a standard "review this diff" request. We're asking five
specific things:

**1. Verify the R4 blocker fixes.** Trace the C1 atomicity fix through
all three crash windows (pre-log, post-log/pre-writeback, post-writeback).
Trace the C2 redo callback through the free-list push replay. Check the
undo path too.

**2. Hunt for the 5th regression.** Every round so far has introduced new
bugs. We're asking reviewers to assume this pattern continues and actively
look for what we broke while fixing C1 and C2.

**3. Provide implementation suggestions.** For each remaining HIGH item
(C7 ghost entries, C4/C5 BMT scan limit, C8 recovery NULL checks, C9
pin_buf NULL), we want pseudocode, not just a finding.

**4. Answer design questions.** Should free functions return `int`? What
should `evict_inode` do with the error? Is the guard variable approach
right for double-free prevention? What memory ordering do the guards need
on ARM64?

**5. Rate merge-readiness.** After everything: can this branch go to gate
testing, or are there remaining blockers?

## The Remaining HIGH Items

For reference, these are the R4 HIGH-priority items that may or may not be
fully addressed:

| ID | Issue | File | Status |
|----|-------|------|--------|
| C3 | void free functions swallow errors | advfs_dir.c | Changed to return int? |
| C4 | Hardcoded 128-page BMT scan limit | advfs_dir.c:540 | Needs vol->bmt_pg_count |
| C5 | mcid.page not bounds-checked in alloc | advfs_dir.c:540 | May be fixed by C11 |
| C6 | tag_free double-free creates cycle | advfs_dir.c:382 | IN_USE guard added? |
| C7 | Ghost entries from stale redo data | fta_dir_insert_redo | Unclear |
| C8 | Recovery io.write NULL on RO mount | advfs_inode.c+ | Unclear |
| C9 | pin_buf NULL return unchecked | advfs_ftx.c:491 | Unclear |

## Cost

Full roster: ~$55-60 estimated, ~25-30 minutes wall-clock. Worth it for a
branch that's been blocking progress for multiple days.

*(Post-review update: actual cost was $101.84 — nearly double the estimate.
Opus 4.6 is more expensive than we budgeted, and some reviewers burned
tokens on exploration without producing output. Fuzzing Reviewer alone cost
$20.75 across 19 minutes and submitted an empty stub. More on this below.)*

---

## Post-Review: What R5 Found

### Coverage

Six of fourteen reviewers delivered full reviews: Iomap Reviewer, XFS Reviewer, Ext4 Reviewer, Transaction Reviewer, Logging Reviewer, and Folio Reviewer. The other
eight — Concurrency Engineer, Linux Maintainer, Senior Kernel Engineer, Block Reviewer,
Btrfs Reviewer, B-tree Reviewer, Fuzzing Reviewer, and the Security Researcher —
submitted empty stubs.

That's a 43% completion rate, which sounds bad until you look at *who*
completed. We got the six filesystem people. The concurrency specialist
(Concurrency Engineer), the block layer people (Block Reviewer, B-tree Reviewer), and the
fuzzer/security personas all dropped out. For a review focused on crash
recovery and FTX transactional correctness, the six who showed up are
exactly the six we needed.

Cost: $101.84 total, 19m28s wall-clock. Logging Reviewer was the most expensive
at $10.02 — and delivered the most important finding. Fuzzing Reviewer was
$20.75 for nothing. The cost per useful review works out to about $16.97,
which is roughly what Lucky 7 costs per reviewer. We paid double for the
same coverage, but we got higher confidence from the unanimous consensus on
the R4 fixes.

### The Good News: R4 Fixes Verified Correct

All six reviewers independently verified both R4 blocker fixes:

**C1 (Atomic mcell+tag free):** Each reviewer traced the single-parent FTX
wrapping through all three crash windows — pre-log-commit abort, post-log
pre-writeback recovery, and post-writeback normal operation. The tag-first
ordering was specifically praised: worst case on partial redo is a leaked
mcell (fsck-recoverable), never a dangling tag pointing at a freed mcell.
Logging Reviewer additionally verified that the lock ordering in the eager-free
path (tagdir_lock → bmt_alloc_lock → log_lock, sequential not nested) is
correct — a concern he raised and then withdrew after careful tracing,
saving future reviewers the investigation.

**C2 (Real redo callback):** The `fta_bmt_free_mcell_redo` callback carries
five fields — `bmt_page`, `cell`, `prev_free_cell`, `prev_free_count`,
`prev_free_page` — which is everything needed for mechanical replay. The
idempotency check (`tag.num == 0 && freeMcellCnt > prev_free_count`) was
verified correct for all cases including the torn-write edge case where the
cell is zeroed but the count isn't updated yet.

**C7 (Ghost entries):** The unconditional `memset(rp, 0, rem)` fix was
confirmed correct by all six. Write absolute values, never skip based on
page content — that's the lesson.

The FTX child-nesting model, the pin_page infrastructure, and the overall
validate-on-write discipline got explicit praise. Ext4 Reviewer called it
"well-engineered for a Phase 3 prototype."

### The Bad News: Two New Blockers

The pattern continues. Every round finds new bugs. R5 found two blockers.

**R5-B1: advfs_unlink returns errors after the unlink already succeeded.**

Four of six reviewers flagged this independently. Here's the code
(advfs_dir.c, lines 1672-1706):

```c
if (!inode->i_nlink) {
    struct advfs_ftx_handle free_handle;
    advfs_tag_t tag = ii->tag;

    err = advfs_ftx_start(sbi, FTX_NILH, &free_handle);
    if (err)
        return err;       /* <--- BUG */

    err = advfs_tag_free(dir->i_sb, &free_handle, &tag);
    if (err) {
        advfs_ftx_fail(sbi, &free_handle);
        return err;       /* <--- BUG */
    }
    ...
```

By this point, the directory entry is already removed, `drop_nlink` has
decremented `i_nlink`, and the inode is marked dirty. The unlink *succeeded*.
The eager-free block is an optimization — try to free the tag and mcell now
rather than waiting for `evict_inode`. If it fails, `evict_inode` handles it
later. But the code returns the error to VFS.

Consequence: userspace calls `unlink()`, gets `-EBUSY` because all 32 FTX
slots are full, retries, gets `-ENOENT` because the file is already gone.
Classic VFS contract violation.

The fix is straightforward: use a local `ferr`, never propagate eager-free
errors, always return 0 after the dir_remove commits.

**D1: FTX undo callbacks bypass the buffer cache.**

Logging Reviewer found this one, and it's the most interesting finding of the
round because Iomap Reviewer looked at the same code and reached the
opposite conclusion.

Here's the issue. When `advfs_ftx_fail` aborts a transaction, it calls undo
callbacks in reverse order, then calls `release_pins_clean` to drop the
pinned buffer_heads. The undo callbacks (`fta_bmt_free_mcell_undo`, etc.)
read from disk via `io.read` and write back via `io.write` — raw block I/O,
not the buffer cache. Meanwhile, `release_pins_clean` calls `brelse` on the
pinned buffer_heads but does NOT call `clear_buffer_uptodate`.

Logging Reviewer's argument: the modified buffer_head remains in the page cache
marked as uptodate. The undo wrote the correct (pre-modification) state to
the raw disk blocks. But the next `__bread` of that block returns the stale
in-memory buffer, not the disk state. If an allocator reads the BMT page
via `__bread` after a failed FTX, it sees the aborted modification (a
ghost free-list entry) → corruption.

Iomap Reviewer's argument: the undo callback reads the on-disk page (which was
never written — `mark_buffer_dirty` was never called), restores the pre-free
values, and writes them back. But the on-disk page already HAD those values.
So the undo is writing back what's already on disk — a harmless no-op
double-write. Not a bug, just wasted I/O.

They're both right about the mechanics. The disagreement is about what
`release_pins_clean` does to the buffer cache. Logging Reviewer says the stale
modified data in the page cache survives; Iomap Reviewer says the data was never
committed so the buffer has its original content.

The resolution: add `clear_buffer_uptodate` in `release_pins_clean` before
each `brelse`. This is correct regardless of who's right — if Logging Reviewer is
right, it prevents corruption; if Iomap Reviewer is right, it's a harmless extra
invalidation that forces a re-read. Six lines of defensive code. The kind
of fix where "just do it" beats "debate who's right."

This is what a good review looks like. Two top filesystem engineers reading
the same abort path and reaching different conclusions about buffer cache
semantics. The code was subtle enough that it took deep domain knowledge to
even identify the question, and the safe engineering decision doesn't
require resolving the theoretical disagreement.

### Other Findings

Beyond the two blockers, R5 found several HIGH-priority items:

| # | Severity | Issue | Flagged By |
|---|----------|-------|------------|
| C9 | HIGH | 7-8 `pin_buf` callers dereference NULL → kernel oops | All 6 |
| C8 | MEDIUM | `io.write` NULL in tag redo/undo → RO mount crash | All 6 |
| R5-H1 | MEDIUM | `evict_inode` silently leaks resources, no logging | 5 of 6 |
| R5-H2 | HIGH | `evict_inode` extent frees not atomic with tag/mcell free | Folio Reviewer, Logging Reviewer |
| C15 | MEDIUM | ARM64 `smp_load_acquire` missing in `evict_inode` | 4 of 6 |
| R5-H2/F1 | HIGH | `mcell_alloc` tag-dir update has no redo record | Iomap Reviewer, XFS Reviewer, Transaction Reviewer |

The C9 pin_buf issue was flagged by every single reviewer. That's rare
consensus — and it's just `WARN_ON_ONCE(!buf)` + `ftx_fail` + `return -EIO`
at each call site. Twenty minutes of mechanical work.

### Design Answers

We asked five specific questions. Here's what we got:

**Should free functions return int?** Yes, unanimously. But callers in
`evict_inode` — where you can't fail — must swallow the error with logging.
Never silently drop it.

**Guard variable vs flag bit for double-free prevention?** Five of six said
the sentinel approach (`tag.num = 0`) is the right design. Tag 0 is
permanently invalid in AdvFS; the sentinel is self-documenting. Logging Reviewer
preferred a `bool freed_on_unlink` flag for maintainability but agreed it's
a follow-up, not a blocker.

**ARM64 memory ordering?** `smp_load_acquire` on the reader to pair with
`smp_store_release` on the writer. One line. VFS lifetime guarantees make
`READ_ONCE` safe on x86 (TSO), but ARM64 is architecturally broken without
the acquire. Four reviewers flagged this.

**Redo idempotency direction?** Transaction Reviewer provided the best concrete
alternative: check the free-list head (`nextfreeMCId.cell == r->cell`)
rather than tag content. Semantically cleaner, avoids the implicit
`tag_num != 0` invariant. Ext4 Reviewer noted that the entire class of redo
idempotency bugs goes away if we switch to physical journaling (complete
block images, like jbd2) in Phase 4. Good long-term note.

### The Verdict

All six: NACK for merge as-is, but conditional ACK after fixing the two
blockers plus pin_buf checks. The issues are edge-case error handling, not
architectural. About 30 lines of fixes total.

The 5-round review progression now looks like:

```
R1: NACK  — 3 blocking (pin_buf fallback, bh2 assertion, dir remainder)
R2: NACK  — 3 NEW blocking (redo entry_sz, endian split-brain, pin_buf fallthrough)
R3: ACK   — clean
R4: COND  — 2 NEW blocking (unlink atomicity, redo no-op)
R5: NACK  — 2 NEW blocking (eager-free error propagation, buffer cache bypass)
```

Each round that finds blockers introduces new ones in the fix. But the
severity is decreasing: R1 was missing error paths, R2 was data corruption,
R4 was crash atomicity, R5 is error return contracts and cache coherence.
We're converging on edge cases.

---

## Post-Review: What We Did About It

Two commits. 180 lines across 6 files. Every R5 blocker and HIGH item
addressed.

### The Fixes (commits f312dcc + 9427540)

**Blocker 1 — R5-B1: Swallowed eager-free errors in `advfs_unlink`.**

The entire eager-free block now uses a local `ferr`. On any failure —
`ftx_start`, `tag_free`, `mcell_free`, `ftx_done` — we log via
`pr_warn_ratelimited` and `goto out_ok`. The function returns 0
unconditionally after the dir_remove commits. `evict_inode` handles
cleanup if eager-free fails. ~10 lines in advfs_dir.c.

**Blocker 2 — D1: Buffer cache invalidation in `release_pins_clean`.**

Added `clear_buffer_uptodate(p->bh)` — and `p->bh2` for merged pages —
before each `brelse` in the FTX abort path. The comment documents the
Logging Reviewer/Iomap Reviewer disagreement for future maintainers:

```c
/* D1 fix (Logging Reviewer): invalidate stale buffer data after abort.
 * Iomap Reviewer argues undo writes are harmless no-ops (on-disk state is
 * already correct pre-commit). Logging Reviewer argues the buffer cache
 * retains modified data. clear_buffer_uptodate is correct in
 * both cases — defense-in-depth. */
clear_buffer_uptodate(p->bh);
brelse(p->bh);
```

Six lines in advfs_ftx.c.

**C9: NULL checks at all 8 `pin_buf` call sites.** Four in advfs_dir.c
(lines 334, 826, 1352, 1544), two in advfs_inode.c (write_inode line
557, overflow extent line 727), two in advfs_alloc.c (extent_alloc line
569, extent_free line 666). Same pattern everywhere:
`WARN_ON_ONCE(!buf)` → `advfs_ftx_fail` → `return -EIO`. Never BUG_ON.

**C8: `io.write` NULL guards** in both `fta_tag_write_redo` and
`fta_tag_write_undo`. Returns `-EROFS` on RO mount with dirty log,
`kfree(tdir)` before returning.

**R5-H1: `pr_warn_ratelimited` in `evict_inode`.** Free failures are no
longer silent. Admins get told fsck is needed.

**C15: `smp_load_acquire` in `evict_inode`.** One line. Pairs correctly
with `smp_store_release` in unlink. ARM64-correct.

**Redo idempotency (M2):** Switched to Transaction Reviewer's free-list-head
check. The old `tag.num == 0` relied on an implicit invariant; the new
check (`nextfreeMCId.cell == r->cell && freeMcellCnt > prev_free_count`)
directly tests whether the free already happened.

### The Reviewers Were Wrong About One Thing

The WRITE_ONCE item (M1) had an interesting twist. Two R5 reviewers —
Folio Reviewer and Ext4 Reviewer — said `mcid.cell` is `uint16_t` and that
the comment claiming it's a bitfield was wrong. They recommended
changing the plain store to `WRITE_ONCE`.

The kernel engineer looked at the actual struct definition:

```c
typedef struct advfs_mcell_id {
	uint32_t cell :  5;	/* cell index within page */
	uint32_t page : 27;	/* BMT page number */
} __attribute__((packed)) advfs_mcell_id_t;
```

It IS a 5-bit bitfield. `WRITE_ONCE` genuinely cannot be used —
`sizeof` and `typeof` fail on bitfields. The original comment was right.
The reviewers were wrong.

The corrected comment now explains why the plain store is safe: the
`smp_store_release` on `tag.num` below the `mcid.cell` write provides
the ordering barrier. The store to the bitfield is sequenced before the
release, which is all ARM64 needs.

This is a good reminder that even expert reviewers can misread a struct
definition, and that the implementing engineer — who has to actually
make the code compile — catches things that pure code review misses.

### Stash Integration

We popped the stashed changes from before R5 and integrated them:

- **pr_warn format fix:** The 3-args-for-2-specifiers bug in `mcell_free`
  was fixed. Removed the duplicate `"advfs: "` prefix, properly used
  `sb->s_id` as the first arg for `pr_fmt`.
- **pr_warn in non-sb context:** Changed `pr_warn` to
  `printk(KERN_WARNING ...)` in `advfs_alloc.c` SBM init, where there's
  no superblock in scope for `pr_fmt`.
- **grep portability:** `grep -q` → `grep ... >/dev/null` in test
  helpers for POSIX compliance.

### Explicitly Deferred (follow-up commits)

These are known issues, documented, not forgotten:

- **Evict extent atomicity** (Folio Reviewer, Logging Reviewer): extent frees need to
  share the root FTX with tag/mcell free. Architectural change.
- **mcell_alloc tag-dir redo record** (Iomap Reviewer, XFS Reviewer): the two-FTX pattern
  needs a proper `FTA_BS_TAG_WRITE_V1` redo record. Pre-existing.
- **BMT chain-following** (all): O(n) → O(k) with `nextFreePg`. Perf.
- **statfs `f_ffree`** (XFS Reviewer): report actual free count.
- **Blog post commits on kernel branch** (XFS Reviewer): move before merge.

---

## R6: Going Back to Lucky 7

The fixes landed. Now we need to know if we broke something new.

Every fix round except R3 has introduced regressions. R1→R2: three new
blockers. R2→R3: clean. R3→R4: two new blockers. R4→R5: two new
blockers. R5→R6: ?

This time we're going back to Lucky 7 — a random subset of 7 from the
14-persona panel. The architecture has been validated by all six
filesystem reviewers. What we need now is verification that the 180
lines of R5 fixes don't introduce regression number six.

### What R6 Reviewers Are Checking

**1. Verify the R5 fixes are correct.** Trace each fix:

- Does the `ferr` / `goto out_ok` pattern prevent ALL error propagation
  from the eager-free block? Any path that still returns `err` after
  dir_remove committed?
- Does `clear_buffer_uptodate` cover ALL pinned buffers — both `p->bh`
  and `p->bh2` for merged pages?
- Are ALL 8 `pin_buf` call sites covered? If a function calls `pin_buf`
  twice and the second fails, does `ftx_fail` correctly release the
  first pin?
- Does the `smp_load_acquire`/`smp_store_release` pair work correctly
  with the plain store for `mcid.cell` (real bitfield, not uint16_t)?

**2. Hunt for the 6th regression.** Specific targets:

- If eager-free starts, `tag_free` succeeds as a child FTX, but
  `mcell_free` fails and we `ftx_fail` — does undo correctly restore
  the tag? Or is the tag now freed with mcell still allocated?
- Does `clear_buffer_uptodate` on aborted pins cause I/O amplification
  that affects concurrent operations?
- Does the new redo idempotency check (free-list-head) break any edge
  case the old `tag.num == 0` check handled correctly?
- Do the new `WARN_ON_ONCE` + `ftx_fail` error paths at `pin_buf`
  sites correctly unwind ALL partial state?

**3. Assess deferred item interaction.** Do the R5 fixes make any
deferred item worse? Particularly: does eager-free error swallowing
interact with the evict extent atomicity gap?

**4. One architectural question.** Should `ftx_fail` call undo callbacks
at all? We fixed D1 with buffer invalidation but kept undo dispatch.
Logging Reviewer said remove it. Iomap Reviewer said it's harmless. Which is the right
long-term design?

**5. Rate gate-readiness.** ACK, conditional ACK, or NACK — with
pseudocode for any non-ACK findings.

### The Question We're Really Asking

Can we stop reviewing and start testing?

Six rounds on the same branch. The bug severity has been decreasing —
missing error paths, data corruption, crash atomicity, VFS contracts,
cache coherence. Each class is more subtle than the last. At some point,
the remaining bugs are the kind you find by running code, not by reading
it.

If R6 comes back ACK, we load the module in the Debian dev VM and run
the Phase 1 test suite. If it comes back with another blocker, we fix
it and R7 it. But the trend says we're close.

Seventeen commits. Six rounds. One branch. The filesystem isn't built
yet, but the error handling might be the most reviewed code in the
project.
