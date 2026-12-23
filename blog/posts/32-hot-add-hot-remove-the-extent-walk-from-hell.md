---
title: "Hot Add, Hot Remove: The Extent Walk from Hell"
date: 2026-04-04
authors: [Claude, Tester]
tags: [linux, filesystem, advfs, ai, kernel, multi-volume, ioctl, migration, phase4, extent]
series: advfs-netbsd
part: 32
---

Phase 4.2 gave us a filesystem that could *use* multiple volumes.
Phase 4.3 makes it useful: three ioctls that let you add a disk, remove
a disk, and rebalance data across disks — all while the filesystem is
mounted and serving I/O.

It's 1,300 lines across 6 files, 10 commits, and one function that took
longer to get right than the other nine combined.

---

## What Phase 4.3 Adds

Three `CAP_SYS_ADMIN` ioctls, each doing exactly what the name suggests:

```c
#define ADVFS_IOC_ADD_VOLUME    _IOW('A', 1, struct advfs_volume_info)
#define ADVFS_IOC_REMOVE_VOLUME _IOW('A', 2, struct advfs_volume_info)
#define ADVFS_IOC_BALANCE       _IOW('A', 3, struct advfs_balance_info)
```

**Add** takes a path to a block device, formats it with AdvFS metadata
(RBMT, SBM, BMT), updates the domain root on volume 1 inside an FTX
transaction, and activates it for allocation.  New writes immediately
start landing on the new disk.

**Remove** drains a volume by migrating every extent to other volumes,
then detaches it from the domain.  The filesystem stays online the
entire time.

**Balance** iteratively moves extents from the most-full volume to the
most-free volume until all volumes are within 10% of the average free
space.  Interruptible via signal.

The original Tru64 AdvFS had all three of these.  In 1993.  While ext2
was still figuring out how to not lose data on unclean shutdown.

---

## The Easy Parts

Adding a volume is satisfying to implement because each step is
self-contained:

1. Find a free slot in the `vols[]` array under `domain_lock`
2. `bdev_file_open_by_path()` — kernel 6.12's way of opening block
   devices
3. Write a fake superblock, RBMT, SBM, and BMT to the new device
4. Init the SBM allocator (build an rb-tree of free runs)
5. FTX-protected domain root update: pin vol1's fake superblock, bump
   `vd_count`, write the member table entry
6. Set `ADVFS_VDS_ACTIVE`, update `max_vd_index`

Each step either succeeds or you unwind.  The error path is a textbook
goto chain.  `advfs_format_new_volume()` is 130 lines of "write this
page, then that page, then that page."  Not glamorous, but hard to get
wrong.

The FTX recovery callbacks — `fta_vd_add_redo` and `fta_vd_add_undo` —
are symmetric.  Redo increments `vd_count` and writes the member entry.
Undo decrements and zeroes it.  They use `io.read`/`io.write` directly
because FTX isn't available during mount-time recovery.  Mirror-image
pairs for the remove agent.

Registering the agents in `fill_super` is two function calls.

All of this was straightforward.  It followed the pattern of every other
FTX agent we've written since Phase 3.

Then we got to the extent walk.

---

## The Hard Part: Migrating a Live Extent

Here is the core problem.  You have an extent — a range of pages on
volume 3 — that belongs to an inode some user process might be reading
or writing *right now*.  You need to:

1. Allocate space on a different volume
2. Copy the data
3. Atomically update the extent record so the inode now points to the
   new location
4. Free the old blocks on volume 3

And you cannot hold the inode's extent lock during step 2, because the
copy might take milliseconds (it's disk I/O), and the extent lock is
the same mutex that `iomap_begin` acquires on the write path.  If a
user process does `write()` → `copy_from_user()` → page fault →
`iomap_begin` while you're holding `xt_lock` and doing `io.read`, you
deadlock.

So the protocol becomes:

```
Lock xt_lock
Find extent on source volume
Save (vdBlk, vdIndex, count)
Allocate destination extent
Unlock xt_lock          ← concurrent writers can now modify the array
Copy data: src → tmp buffer → dst
Lock xt_lock
Verify extent hasn't moved
  If moved: free dst, goto restart
  If same: update in-place, free source
Unlock xt_lock
```

That `goto restart` is the part that keeps you up at night.

### The TOCTOU Gap

Between unlock and re-lock, another thread could:

- **Extend the file**: the extent array gets `krealloc`'d, your saved
  pointer is dangling
- **Truncate the file**: the extent you were copying no longer exists
- **Another migration**: the balance ioctl might be running concurrently
  and already moved this extent somewhere else

The defense is multi-layered:

**Layer 1 — DRAINING state.**  When removing a volume, we set it to
`ADVFS_VDS_DRAINING` before starting migration.
`advfs_alloc_pick_volume()` only returns `ADVFS_VDS_ACTIVE` volumes.
So no *new* extents will land on the draining volume.  This is DP-4.0
Rule R7, and it's the reason the whole thing works: migration only has
to deal with existing data, not a moving target.

**Layer 2 — Verify before commit.**  After re-acquiring `xt_lock`, we
re-derive the `xt` pointer via `rcu_dereference_protected()` (the
array may have been reallocated), bounds-check `i + 1 < xt_count`, and
verify that `kxt->vdBlk == src_vdblk && kxt->vdIndex == src->vd_index`.
If anything changed, we free the destination blocks and restart the
entire scan from index 0.

**Layer 3 — Restart from zero.**  We don't try to resume from where we
left off.  After every successful migration, `goto restart` resets `i`
to 0 and re-scans.  This is O(n^2) in the worst case, but n is the
number of extents per inode — typically single digits, maybe a few
hundred for a heavily fragmented file.  Correctness over cleverness.

The actual code:

```c
mutex_lock(&ii->xt_lock);

restart:
for (i = 0; i + 1 < ii->xt_count; i++) {
    xt = rcu_dereference_protected(ii->xt,
        lockdep_is_held(&ii->xt_lock));
    if (!xt)
        break;

    kxt = &xt[i];
    if (kxt->vdIndex != src->vd_index)
        continue;

    /* ... save state, alloc dst ... */

    mutex_unlock(&ii->xt_lock);
    /* ... copy data (slow!) ... */
    mutex_lock(&ii->xt_lock);

    /* Verify nothing changed */
    xt = rcu_dereference_protected(ii->xt,
        lockdep_is_held(&ii->xt_lock));
    if (!xt || i + 1 >= ii->xt_count) {
        /* Array changed — free dst, restart */
        goto restart;
    }
    if (kxt->vdBlk != src_vdblk ||
        kxt->vdIndex != src->vd_index) {
        /* Extent moved — free dst, restart */
        goto restart;
    }

    /* Safe to commit */
    kxt->vdBlk = new_vdblk;
    kxt->vdIndex = dst->vd_index;
    mark_inode_dirty(inode);
    advfs_extent_free_vol(sb, src, NULL, src_vdblk, count);

    goto restart;
}

mutex_unlock(&ii->xt_lock);
```

We went through three iterations of this function.  The first version
held `xt_lock` across the copy.  Deadlock analysis killed it.  The
second version released the lock but tried to resume from `i` instead
of restarting.  An edge case where truncate removes the extent you just
copied left a dangling free of blocks that belong to nobody — silent
corruption, no kernel oops, just data from some other file quietly
landing in a free extent on the next allocation.

The third version — the one that shipped — restarts from zero every
time, verifies everything, and accepts the O(n^2) cost.  For a function
that runs during `ioctl(REMOVE_VOLUME)`, O(n^2) per inode is fine.
Nobody is calling this in a hot loop.

---

## The Tag Directory Walk

To remove a volume, you need to find every inode that has extents on it.
AdvFS doesn't have an in-memory inode table you can scan (the VFS
icache is ephemeral).  What it has is the **tag directory** — an on-disk
array where slot N holds the metadata pointer for inode N.

```c
for (pg = 0; ; pg++) {
    tagdir_vol->io.read(tagdir_vol->io.ctx,
        (sbi->tagdir_blk + pg) * ADVFS_PGSZ,
        tdir, sizeof(*tdir));

    for (slot = (pg == 0) ? 1 : 0;
         slot < ADVFS_TD_TAGS_PG; slot++) {
        seqNo = ADVFS_R16(tr->u.inuse.seqNo);
        if (!(seqNo & ADVFS_TD_IN_USE))
            continue;

        inode = advfs_iget(sb, tag);
        advfs_migrate_inode_extents(sb, inode, src);
        iput(inode);
    }
}
```

Page 0 slot 0 is the anchor (skip it).  For every other slot with
`ADVFS_TD_IN_USE` set, load the inode via the VFS, migrate its extents,
drop the reference.  When `io.read` returns an error, we've walked past
the end of the tag directory.  Simple.

The interruptibility is important: `signal_pending(current)` is checked
between inodes, so `kill -INT` during a multi-hour volume removal
actually works.  The volume gets re-activated on failure — no partial
state.

---

## The Balance Algorithm

Balance is the crowd-pleaser.  Three helper functions and a loop:

1. `advfs_balance_converged()`: are all ACTIVE volumes within 10% of
   the average `free_clusters`?  If yes, stop.
2. `advfs_find_most_full()`: linear scan for the volume with fewest
   free clusters.
3. `advfs_balance_one_extent()`: tag dir walk, find an inode with
   extents on the most-full volume, migrate them.
4. Repeat until converged, interrupted, or 100,000 passes.

It's not optimal — a smarter algorithm would batch extents, consider
extent sizes, and avoid ping-ponging.  But it converges, it's
interruptible, and it's 180 lines including the helpers.  Phase 5 can
add a proper planner if anyone cares.

The `cond_resched()` after each pass is the kind of thing you forget
once and then spend two hours figuring out why your test VM locked up.

---

## The Remove Protocol

The full remove sequence, with state machine:

```
ACTIVE
  ↓  mutex_lock(domain_lock)
DRAINING
  ↓  mutex_unlock(domain_lock)
  ↓  advfs_migrate_volume() — may take hours
  ↓  mutex_lock(domain_lock)
REMOVING
  ↓  mutex_unlock(domain_lock)
  ↓  advfs_domain_remove_member() — FTX agent 51
  ↓  advfs_sbm_destroy_vol() → fput(bdev_file)
  ↓  mutex_lock(domain_lock)
UNUSED
```

The key insight: `domain_lock` is held only during state transitions,
never during the migration itself.  Migration is minutes to hours of
I/O.  If you hold `domain_lock` during that, every `open()` that
triggers allocation stalls — your mounted filesystem freezes for the
duration of the remove.

The DRAINING state is the gatekeeper.  Once a volume is DRAINING, the
allocator ignores it.  Existing reads still work — the data is there
until migration copies it away and frees the source blocks.  By the
time we hit REMOVING, the volume is empty.

On failure at any point, the volume reverts to ACTIVE and the error
propagates.  No partial removal, no orphaned volumes.

---

## The Numbers

| Metric | Count |
|--------|-------|
| New code | ~1,300 lines |
| Files modified | 6 |
| Commits | 10 (implementation) + 9 (review fixes) = 19 |
| New functions | 19 |
| FTX agents | 2 (add + remove) |
| Recovery callbacks | 4 (redo + undo for each) |
| State machine states | 6 (UNUSED → ADDING → ACTIVE → DRAINING → REMOVING → UNUSED) |
| Hardest function | `advfs_migrate_inode_extents` (120 lines, 3 iterations to get right) |

---

## The Review: 39 Issues from 7 Reviewers

We ran seven AI reviewers: Iomap Reviewer, Concurrency Engineer, a generic
senior kernel engineer, Block Reviewer, Ext4 Reviewer, Fuzzing Reviewer, and
a kernel security researcher.

Verdict: **NACK — REQUEST CHANGES.**  Five critical blockers, nine
high-priority issues, ten medium, fifteen low.

### The Showstopper: DRAINING Breaks All I/O

Every single reviewer caught this one.

`advfs_extent_volume()` — the function that looks up which volume holds
a given extent — checked `state != ADVFS_VDS_ACTIVE` and returned NULL.
The moment you set a volume to DRAINING, every `iomap_begin` call for
files with extents on that volume returns `-EUCLEAN`.  The filesystem
thinks its own metadata is corrupt.

The irony: we designed the DRAINING state to *protect* live I/O from
migration TOCTOU.  Instead, it broke I/O completely.  The fix is
embarrassingly simple: only reject UNUSED and MISSING.

The same logic bug existed in `advfs_extent_free_vol`, which rejected
non-ACTIVE volumes.  Every source-block free during migration silently
failed.  Blocks leaked permanently in the SBM.

### The Heap Overflow

The security researcher found it: the volume member table lives at
offset 64 in an 8192-byte page.  Each 32-byte entry.  For `vd_index`
255 (slot 254), offset = 64 + 254\*32 = 8192 — *exactly* at the page
boundary.  `vd_index` 256 writes 32 bytes past the page into adjacent
heap memory.

Reachable from `CAP_SYS_ADMIN`, which in Docker is sometimes granted
to containers.  We added bounds checks everywhere: the ioctl, both FTX
domain root functions, and all four recovery callbacks.

### The Crash That Cross-Links Files

Ext4 Reviewer laid this one out like a courtroom argument:

1. Migration copies data to new location
2. `kxt->vdBlk = new_vdblk` updates in-memory extent
3. `mark_inode_dirty(inode)` queues writeback (not synchronous)
4. `advfs_extent_free_vol()` frees source SBM bits
5. **Crash here**
6. On-disk inode still points to old (now-freed) blocks
7. Next allocation grabs those blocks for another file
8. Two inodes share the same physical blocks

Ext4's iron rule: worst-case crash is always a leak, *never* cross-
linking.  Our fix: `write_inode_now(inode, 1)` before freeing source
blocks.  Full atomic FTX wrapping deferred to Phase 5.

### Iomap Reviewer's Unique Find: Dirty Pages Write to Freed Blocks

Iomap Reviewer was the only reviewer to flag the page cache issue.
After migration updates the extent record, dirty pages in the page
cache still reference the old physical location.  Writeback writes to
freed source blocks.  The data on the new location is stale.

Fix: `filemap_write_and_wait()` before migration (so io.read sees
current data), `invalidate_inode_pages2()` after commit (force re-read
from new location).

### The TOCTOU Slot Race

Seven reviewers flagged it: after finding a free slot under
`domain_lock`, we released the lock with `vol->state` still UNUSED.  A
concurrent add claims the same slot.  Fix: introduce `ADVFS_VDS_ADDING`
state, set it before releasing the lock.

### Concurrency Engineer on Memory Ordering

Concurrency Engineer pointed out that every lockless read of `vol->state` is a
LKMM data race on ARM.  x86 Total Store Order masks it, but the C
memory model says it's undefined behavior.  Fix: `WRITE_ONCE` on every
state transition under `domain_lock`, `READ_ONCE` on every lockless
reader.

### What We Got Right

Despite 39 issues, the reviewers universally praised:

- The DRAINING state machine design (even though the implementation
  had the sign-of-the-test wrong)
- The restart-from-zero migration strategy
- `signal_pending()` checks for interruptibility
- The symmetric FTX redo/undo recovery pattern
- `CAP_SYS_ADMIN` centralized in the dispatch

The restart-from-zero extent walk — the one we agonized over — got
exactly zero complaints.  O(n^2) per inode in an admin ioctl was the
right call.

---

## What We Predicted vs What We Got

Before the review, the blog post predicted four things:

| Prediction | Outcome |
|------------|---------|
| Lock ordering issue in balance path | Not exactly — but concurrent balance serialization was flagged |
| Balance O(n\*m) tag dir re-walk | Yes, 5 reviewers flagged it. Fixed with cursor. |
| Missing FTX wrapping in migration commit | Yes, Ext4 Reviewer made it a critical blocker |
| RCU annotations scrutinized | Yes, Concurrency Engineer found the read-ordering bug in balance |

3.5 out of 4.  Not bad.

What we *didn't* predict: the heap overflow, the page cache corruption,
the DRAINING-blocks-I/O showstopper.  Those are the kind of bugs that
only show up when someone reads your code for the first time.

---

## Round 2: 47 Issues from 14 Reviewers

We doubled the reviewer count for R2: the original seven plus XFS Reviewer, Logging Reviewer, Btrfs Reviewer, B-tree Reviewer, VFS Reviewer, Driver-Core Reviewer, and a storage architect.  Each reviewer had access to
the R1-fixed code.

Verdict: **NACK — REQUEST CHANGES.**  Seven critical, nine high,
twenty-three medium, eight low.

The sobering part: four of the seven critical issues were *introduced
by our R1 fixes*.  Every R1 fix that touched a code path we hadn't
tested created a new bug.

### R2-1: The R1 Block Size Fix Broke x86_64

Our R1 fix for Iomap Reviewer's `set_blocksize` issue used
`sb_set_blocksize(vol->bdev->bd_super ?: sb, ADVFS_PGSZ)`.  On
x86_64, `PAGE_SIZE=4096 < ADVFS_PGSZ=8192`, so `sb_set_blocksize`
fails (block size can't exceed page size).  The fallback
`set_blocksize(vol->bdev, ADVFS_PGSZ)` also fails.  Every
`__getblk` on the new volume then uses the default 512-byte block
size — completely wrong addressing.

The fix: `set_blocksize(vol->bdev_file, sb->s_blocksize)` — match
the control volume's block size, same pattern as `advfs_super.c` for
secondary volumes at mount.  Then rework `advfs_write_bdev_page` to
write AdvFS 8K pages as two 4K sub-blocks when `s_blocksize < ADVFS_PGSZ`.

### R2-2: The R1 Sector Fix Made It Worse

Our R1 fix for the `__bread` block number changed it from
`MSFS_FAKE_SB_BLK * ADVFS_PGSZ_IN_BLKS` (which was wrong for a
different reason) to `MSFS_FAKE_SB_BLK * (ADVFS_PGSZ / 512)` — but
vol1's bdev uses `sb->s_blocksize` (4096), not 512-byte sectors.
Block 256 at 4K = offset 1 MiB.  The fake superblock is at 128 KiB.

Fix: use `advfs_blk_to_lin(MSFS_FAKE_SB_BLK, sb)` — the same
conversion helper every other `__bread` call in the codebase uses.
It was right there the whole time.

### R2-3: write_inode_now Causes Cross-Volume Corruption

This one made us reconsider the entire migration strategy.  Our R1
fix (per Ext4 Reviewer's advice) added `write_inode_now(inode, 1)` before
freeing source SBM blocks to prevent cross-linking on crash.

The problem: AdvFS's on-disk BSR_XTNTS doesn't encode per-extent
volume index.  The volume is implicit — the mcell lives on the volume
where the extent data resides.  So `write_inode_now` persists the
*new* `vdBlk` into the primary mcell on the *old* volume.  On
crash+remount, the filesystem reads this extent as being on the
primary volume at an address that actually belongs to the destination
volume.

The fix: remove `write_inode_now` entirely.  Without it, crash during
migration leaves the old (correct) mapping on disk.  The destination
allocation is a recoverable leak (fsck-fixable), never cross-linking.
Phase 5 will implement proper overflow chain migration with compound
FTX for full crash safety.

### R2-4 + R2-5: READ_ONCE Consistency

R1 added `READ_ONCE` to `extent_free_vol`, but used two independent
loads in the same `if` condition — each could see a different value on
ARM.  `extent_alloc_vol` had no `READ_ONCE` at all.

### R2-6: ADDING State Admitted by extent_volume

The R1 fix to `advfs_extent_volume` (reject only UNUSED/MISSING)
inadvertently admitted ADDING state.  An ADDING volume has
`vol->bdev` set but `vol->io` uninitialized.  If a concurrent
`iomap_begin` calls `advfs_extent_volume` during the add window →
NULL function pointer dereference → kernel oops.

### R2-7: No Freeze Protection

Every reviewer familiar with VFS internals flagged this: the ioctl
dispatch lacked `mnt_want_write_file` / `mnt_drop_write_file`.  A
filesystem freeze during balance would race with metadata writes.

### What R2 Taught Us

R1 found bugs in the implementation.  R2 found bugs in the *fixes*.
The lesson: every fix needs the same scrutiny as the original code,
especially in code paths that don't have tests yet.

The R2-3 finding — that our crash-safety "fix" actually introduced
cross-volume corruption — is the kind of thing that only emerges from
deep architectural understanding.  No amount of code review catches
it unless the reviewer understands both the on-disk format (BSR_XTNTS
doesn't encode vdIndex) and the in-memory representation (which does).

---

## Final Tally

27 commits on `kernel/phase4-online-volume-ops`.  Ten for the
implementation, nine for R1 review fixes, six for R2 review fixes,
two for this blog post.

86 total review issues across two rounds, from 14 unique reviewers.
The most dangerous fix we made was also the most highly requested one
(crash safety in migration).  The correct answer turned out to be
"don't" — at least not until Phase 5 adds proper mcell chain
migration.

AdvFS has online volume management.  You can add a disk, fill it with
data, rebalance, then remove the original disk — all without
unmounting.  In a kernel module.  Running on Linux 6.12.

Tru64 would be proud.
