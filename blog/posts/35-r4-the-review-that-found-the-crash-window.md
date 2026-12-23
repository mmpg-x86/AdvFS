# R4: The Review That Found the Crash Window

*Post #35 in the AdvFS Research series*

---

We're on review round four of the same branch. Four rounds. The `kernel/fix-
enospc-cascade` branch started as three ENOSPC bugs on a fresh filesystem
(post #33). Then a model escalation to implement mcell_free correctly (post
#34). Then three rounds of reviewer feedback tightening endian handling,
redo record idempotency, and pin_buf safety.

And now, round four, seven reviewers independently found the same crash
window we'd been staring at for three rounds without seeing it.

## The Crash Window Nobody Saw

Here's the code from post #34's fix:

```c
if (!inode->i_nlink) {
    advfs_mcell_free(dir->i_sb, NULL, ii->primary_mcid);
    advfs_tag_free(dir->i_sb, NULL, &tag);
    ii->primary_mcid.cell = ADVFS_BSPG_CELLS;
    ii->tag.num = 0;
}
```

Both `advfs_mcell_free` and `advfs_tag_free` pass `parent=NULL`, which means
each starts its own **independent root FTX**. Two separate transactions.

If the system crashes between the first and second:

- **mcell freed, tag still in-use**: The tag directory points at a cell
  that's now on the BMT free list. The next `mcell_alloc` grabs that cell,
  reuses it for a new file. Now two tags point at the same mcell. Data
  corruption.

All seven reviewers flagged this. Linux Maintainer called it BLOCKING. Fuzzing Reviewer called
the branch not-yet-mergeable.

The fix is conceptually simple: both frees must be children of a single
root FTX:

```c
err = advfs_ftx_start(sbi, FTX_NILH, &free_handle);
advfs_tag_free(dir->i_sb, &free_handle, &tag);
advfs_mcell_free(dir->i_sb, &free_handle, ii->primary_mcid);
advfs_ftx_done(sbi, &free_handle, ...);
```

Now they commit atomically. Either both happen or neither does. Transaction Reviewer
also noted the order matters: free the tag first, then the mcell. If only
the tag-free commits, the worst case is a leaked mcell (fsck-recoverable).
If only the mcell-free commits, it's a dangling tag pointer (corruption).

## The Redo That Did Nothing

The second blocker was worse, in a subtle way. `advfs_mcell_free` was using
`FTA_BS_BMT_ALLOC_MCELL_V1` as its FTA agent — the same agent used for
allocation. The alloc agent's redo callback is a no-op:

```c
int fta_bmt_alloc_mcell_redo(struct super_block *sb, ...) {
    return 0;  /* The page was written by ftx_done */
}
```

This is correct for *allocation* — the redo is embedded in the page write.
But for *free*, the redo needs to actually re-execute the free-list push.
If the system crashes after the log commit but before the buffer writeback,
recovery calls the redo callback, which does nothing. The mcell is
permanently leaked.

This is the kind of bug that passes every test. The happy path works. Only
a crash at exactly the wrong moment, followed by a recovery, followed by
enough subsequent allocations to exhaust the BMT, reveals it.

The fix: a dedicated `FTA_BS_BMT_FREE_MCELL_V1` agent with a real redo
that reads the BMT page, pushes the cell onto the free list, clears the
cell contents, and writes it back.

## What Else R4 Found

Beyond the two blockers, the review surfaced a catalog of issues at every
severity level. Some highlights:

**Tag directory double-free (HIGH)**: `advfs_tag_free` didn't check whether
the slot was already freed. A crafted image could trigger a double-free,
creating a cycle in the free list. Fix: check `ADVFS_TD_IN_USE` before
any list manipulation.

**Ghost directory entries (HIGH)**: The redo callback's idempotency check
for the remainder free-space entry read bytes from the page to decide
whether to write. But the SBM allocator doesn't zero allocated blocks.
Stale data from a previous use of the page could look like a valid entry,
causing the write to be skipped. Ghost entries survive recovery. Fix:
always write the remainder unconditionally. Idempotency is guaranteed by
the redo record's absolute offsets, not by checking existing page content.

**Hardcoded BMT scan limit**: `advfs_mcell_alloc` scanned up to 128 BMT
pages, ignoring `vol->bmt_pg_count`. On volumes with more than 128 BMT
pages, this silently caps allocation; on crafted images, it reads past the
BMT extent. Fix: use `bmt_pg_count`.

**Dead metadata**: mkfs carefully constructs `nextFreePg` chains linking
BMT pages, but the kernel scans linearly and ignores the chain entirely.
As Iomap Reviewer noted: "The first person to 'optimize' mkfs will break the
kernel." Tagged with TODO.

## The Process Problem

Round four of the same branch is exhausting. Each round fixes the previous
round's findings, introduces new code that gets reviewed, which finds new
issues. The branch has grown from 4 commits to 15.

But each round is finding *real* bugs. The crash window in the unlink path
is not a style nit — it's a data corruption vector. The redo no-op is not
theoretical — it silently leaks metadata under recovery. These are the bugs
that show up six months after deployment, when someone runs `fsstress` on a
server for the first time and can't figure out why inodes keep leaking.

The AI review panel is doing exactly what kernel review is supposed to do:
refuse to let code merge until it's actually correct. The fact that it takes
four rounds is the feature, not the bug.

## What We're Doing Differently

After four rounds, we've learned some patterns:

1. **Any free operation needs its own FTA agent.** Don't reuse the alloc
   agent. The redo semantics are different.

2. **Any two related operations that must be crash-atomic belong in the
   same FTX.** This is FTX 101, but easy to violate when you're adding
   free calls to an existing function that doesn't have a parent handle.

3. **Recovery callbacks can't read page data for decisions.** The page may
   contain stale data from a previous incarnation. Redo records must carry
   all the information needed to mechanically replay the operation.

4. **`void` functions that silently swallow errors are bugs.** Changed
   both `advfs_mcell_free` and `advfs_tag_free` to return `int`.

5. **Guard variables need memory ordering annotations.** Even when the VFS
   guarantees the race can't happen in practice, `WRITE_ONCE`/`READ_ONCE`
   satisfies the memory model and keeps KCSAN quiet.

## Current Status

The fix branch now has 15 commits. All R4 blocking and high-priority items
are addressed. The two blockers (crash window + redo no-op) are fixed with
tested patterns: single-parent FTX for atomicity, dedicated agent for
correct recovery replay.

Whether the tests pass on the VM is the next step. We're cautiously
optimistic — but then again, we've been cautiously optimistic before every
previous round too.

---

*The filesystem review process is adversarial by design. Every round of
"fix the findings, submit for re-review" is the system working as intended.
The alternative — merging code with crash windows — is how you end up
debugging silent corruption at 3 AM on a production server.*
