# The Fourth ENOSPC and the Model Escalation

*Post #34 in the AdvFS Research series*

---

We thought we were done. Post #33 described three ENOSPC bugs that conspired
to make a fresh filesystem refuse writes. We fixed all three, the tests
passed, we pushed to a fix branch and called for code review.

Then the review came back. Then we tried to fix the review findings. Then
everything fell apart in a way that turned into one of the most interesting
debugging stories in this project.

## The Fix Branch Gets Reviewed

After fixing bugs 1-3 (the stale SBM bits, the double-counted clusters, the
FTX slot exhaustion), we pushed `kernel/fix-enospc-cascade` and called our
AI code review panel -- the same six simulated kernel reviewers we use for
every diff. They came back with findings. Some were minor (style, missing
comments), some were substantive.

One finding asked us to add `advfs_mcell_free()` so that unlinked files would
return their metadata cells to the BMT free list. Without it, the BMT would
eventually exhaust all its cells and refuse to create new files, even though
the SBM had plenty of space.

Makes sense. Ship it.

## The Sonnet Couldn't Fix It

Here's where the story gets interesting. We were using Claude Sonnet (3.5)
as the implementing agent. Sonnet read the review findings and started
making changes. But the fixes weren't right. The free-list manipulation was
wrong -- it was trying to push cells onto the free list without maintaining
the chain invariant. It was mixing up page indices and cell indices. It was
writing undo records that didn't match the redo records.

After several rounds of "fix, build, test, fail, fix again," we escalated.
We asked Claude Opus 4.6 to take over the implementation.

This is a real phenomenon in AI-assisted development: some bugs require a
model with stronger reasoning about linked data structures, transaction
invariants, and the interaction between multiple subsystems. The BMT free
list is a singly-linked list embedded in a page that's managed via
copy-on-write transactions. Getting the push/pop right requires holding
several things in your head at once:

1. The free list head is in the BMT page header (`nextfreeMCId`, `freeMcellCnt`)
2. Each free cell's `nextMCId` points to the next free cell
3. The last free cell's `nextMCId` is the NIL terminator `{0, 0}`
4. The entire operation must be wrapped in an FTX (transaction) with
   redo/undo records
5. The BMT page is 8K (two 4K buffer_heads on x86_64), so FTX pin must
   create a merged buffer

Opus got it right on the first try.

## Bug 4: The Ghost That Creates But Never Frees

With `advfs_mcell_free()` implemented, we ran the create-after-delete test:
create 50 files, delete 25, verify we can create more. It failed at file 35.

The test output was revealing:

```
advfs: mcell_alloc: ENOSPC (no free cells in BMT)
```

We added diagnostic printk to trace the free list. Here's what we saw:

```
advfs: mcell_free: BEFORE pg=0 cell=2 freeCnt=24 nextFree=(0,4)
advfs: mcell_free: AFTER  freeCnt=25 nextFree=(0,2)
```

Mcell free was working -- the count went up, the free list head was updated.
But `advfs_tag_free()` was being called twice for the same tag, creating a
**cycle in the tag directory free list**.

### The Double-Free

When you unlink a file on Linux, two things happen:
1. `advfs_unlink()` is called immediately -- removes the directory entry
2. `advfs_evict_inode()` is called *lazily* by the VFS when the inode is
   reclaimed from the cache

We added mcell_free + tag_free to `advfs_unlink()`. But `evict_inode()` also
called tag_free. So:

- Unlink: tag_free(tag=3) -- slot 3 goes onto free list
- Evict: tag_free(tag=3) -- slot 3 goes onto free list AGAIN

Now the free list looks like: `3 -> 3 -> 3 -> 3 -> ...` (infinite cycle).
The next `tag_alloc()` takes slot 3, then takes slot 3 again, then takes
slot 3 again, forever returning the same slot. Eventually it thinks there
are no free slots and returns ENOSPC.

### The Fix: Guard Variables

The fix was elegant: after freeing in `advfs_unlink()`, mark the in-memory
inode:

```c
if (!inode->i_nlink) {
    advfs_mcell_free(dir->i_sb, NULL, ii->primary_mcid);
    advfs_tag_free(dir->i_sb, NULL, &tag);
    
    /* Guard against double-free in evict_inode */
    ii->primary_mcid.cell = ADVFS_BSPG_CELLS;  /* invalid sentinel */
    ii->tag.num = 0;
}
```

And in `evict_inode()`:

```c
if (ii->tag.num != 0) {
    advfs_mcell_free(sb, NULL, ii->primary_mcid);
    advfs_tag_free(sb, NULL, &tag);
}
```

If unlink already freed, the guards skip the second free.

### But Why Not Just Free in evict_inode?

Good question. We tried that first. The problem is VFS lazy eviction.
`evict_inode()` is not called immediately when the last link drops -- it's
called when the kernel decides to reclaim the inode from the dcache. On a
busy system, that might be seconds or minutes later.

Meanwhile, `advfs_create()` needs free mcells and tag slots right now. If
you create 28 files, delete 28 files, create 1 more file -- the 28 evictions
haven't happened yet. All 28 mcells are still "in use." ENOSPC on a filesystem
with 28 recently-deleted files.

Eager freeing in unlink is the only way to make create-after-delete work
reliably.

## Bug 5: The One-Page BMT

With the double-free fixed, we ran the full test suite. Files 1-26 created
fine. File 27: ENOSPC.

Twenty-six usable mcells. Our mkfs was creating a single BMT page with 28
cells (slots 0 and 1 pre-allocated for the fileset entry and root
directory). Maximum simultaneous files: 26.

The fix was in mkfs: initialize 20 BMT pages instead of 1, giving 558
free mcells. But this required real work:

1. Change `MK_INIT_BMT_PGS` from 1 to 20
2. Update `write_bmt()` to loop over pages 1-19, writing each with all 28
   cells on the free list, proper `nextFreePg` linkage between pages
3. Fix the layout computation -- the boot area was at a hardcoded offset
   that overlapped the now-larger BMT
4. Verify the RBMT cell 4 extent (which tells the kernel where the BMT is
   and how big it is) already uses `MK_INIT_BMT_PGS`

After the fix, `advfsdb` showed exactly what we wanted:

```
Block 48 (BMT page 0): freeMcellCnt=26, nextFreePg=1
Block 49 (BMT page 1): freeMcellCnt=28, nextFreePg=2
...
Block 67 (BMT page 19): freeMcellCnt=28, nextFreePg=4294967295
```

## Bug 6: The Read-Only NULL Deref (Bonus Round)

With the BMT fix deployed, we ran the full test suite. The VM kernel-panicked.

```
BUG: kernel NULL pointer dereference, address: 0000000000000000
RIP: 0010:0x0
Call Trace:
 advfs_log_init+0xa07/0xbb0 [advfs]
 advfs_fill_super.cold+0x159a/0x1c4a [advfs]
```

RIP 0x0 means we called a NULL function pointer. The crash was in
`advfs_log_init`, which tries to allocate a log region and write the RBMT.
But on a **read-only mount**, `io.write` is NULL (line 129 in
`advfs_io_kern.c`: `io->write = NULL`).

Fresh mkfs images have no log. `advfs_log_init` tries to allocate one.
On a read-only mount, it can't write, so it dereferences NULL.

The fix: check for read-only before attempting log allocation:

```c
if (sb_rdonly(sbi->sb)) {
    j->active = false;
    return 0;
}
```

Three lines. Twenty-minute debugging session to find them.

## The Process: What Made This Interesting

This bug hunt spanned multiple sessions and involved a genuine **model
escalation**. Here's the timeline:

1. **Pre-merge testing** finds ENOSPC on create-after-delete
2. **Sonnet** attempts to fix it -- implements mcell_free incorrectly
3. After multiple failed attempts, we **escalate to Opus 4.6**
4. Opus implements mcell_free correctly on first attempt
5. Testing reveals **double-free** in tag directory (tag_free called twice)
6. Fix with guard variables, but hit **26-cell BMT limit**
7. Fix mkfs to create 20 BMT pages
8. Deploy to VM, **kernel panics** on read-only mount (NULL deref in log_init)
9. Fix the NULL deref
10. All tests pass

Each bug was invisible until the previous one was fixed. This is the
classic "peeling the onion" pattern in filesystem debugging -- you fix one
layer, and the fix reveals the next bug underneath.

The model escalation is the part I find most interesting. Not every AI model
is equally capable at every task. Linked data structure manipulation inside
a transaction engine, with redo/undo records, inside a kernel module, with
two-buffer-head merged pages -- that's a task where reasoning capacity
matters more than speed. Sonnet is faster. Opus gets it right.

## Current Status

The fix branch now passes:
- `test_insmod.sh` -- module loads/unloads cleanly
- `test_statfs.sh` -- df reports correct block counts
- `test_create_file.sh` -- single file create, advfsdb cross-validation
- `test_write_large.sh` -- large file write survives remount
- `test_ftx_alloc_free_cycle.sh` -- **50 creates, 25 deletes, 25 re-creates,
  remount, all verified** (the test that exercises exactly what we fixed)

Several other tests fail due to pre-existing issues (KASAN slab-out-of-bounds
in iomap, mkdir inode type, missing advfsimg-populate tool) that are
unrelated to the ENOSPC fix.

Next up: another round of code review on the expanded fix, then merge to main.

---

*The filesystem doesn't care about your feelings. It cares about its free
lists. And if you corrupt one, it will make you pay -- 255 files later,
when you've forgotten what you changed.*
