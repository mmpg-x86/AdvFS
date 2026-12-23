---
title: "Inode Lifecycle Under the Microscope: A Concurrency Engineer's Review"
date: 2026-03-30
authors: [Concurrency Engineer (persona), Tester]
tags: [linux, filesystem, advfs, kernel, concurrency, rcu, inode, memory-ordering, code-review]
series: advfs-netbsd
part: 14
---

I have been reviewing filesystem code for longer than some filesystem authors
have been alive.  The thing that gets you is never the thing you expected.  It is
not the locking that kills you — it is the *absence* of locking in a place you
did not realize was shared.

A colleague asked me to review a new read-only Linux filesystem driver — AdvFS,
the old Digital/Tru64 Unix filesystem, resurrected as a kernel module by an AI
agent and a human researcher.  674 lines of kernel code.  Working `mount`, `ls`,
`cat`, clean `umount`.  No KASAN splats, no slab leaks.  The question was not
"does it work" but rather "when will it stop working, and what will the failure
mode look like when it does?"

That is the kind of question I enjoy.

---

## The Machine as Built

Before I could critique anything, I needed to understand the lifecycle.  Not
the code — the *state machine*.  Every inode in the Linux VFS passes through a
series of states, and at each transition, the concurrency contract changes.
Get the transitions right and everything is boring.  Get one wrong and you
discover it six months later as a once-a-week KASAN splat in production that
nobody can reproduce.

Here is the lifecycle as implemented in AdvFS, annotated with what I found:

**Allocation.**  `advfs_alloc_inode()` calls `alloc_inode_sb()` from a dedicated
slab cache (`advfs_inode_cache`).  The slab constructor, `advfs_init_once()`,
calls `inode_init_once()`.  This is textbook.  The resulting memory is
uninitialized beyond what the slab constructor provides.  There is exactly one
thread touching it — the VFS iget path — because the inode hash table entry
has not yet been published.

**Identity.**  `advfs_inode_set()` writes the tag number into `ii->tag`,
sets `i_ino` and `i_generation`.  The inode is now in the hash table with
`I_NEW` set.  Any other thread calling `iget5_locked` with the same tag will
find this entry and *block*, waiting for `I_NEW` to clear.  This is a
serialization point, and it is the right one.

**Population.**  `advfs_fill_inode()` does the real work — tag directory
lookup, BMT mcell read, extent caching, type inference, attribute setup.
All of this happens under the `I_NEW` flag, which means we have exclusive
access to every field in `advfs_inode_info`.  No locks needed.  No atomics.
No barriers.  Just writes to memory that nobody else can see yet.

**Publication.**  `unlock_new_inode()` clears `I_NEW` and calls
`wake_up_bit()`, which includes an `smp_mb()`.  This is the critical
memory ordering event.  Every store performed during population — every
extent entry, every mode bit, every timestamp — is guaranteed to be visible
to any CPU that subsequently finds this inode via `iget5_locked()` and sees
`I_NEW` clear.

I have seen filesystem authors get this wrong in two ways: (1) storing data
after `unlock_new_inode()`, which races with readers on other CPUs; and
(2) reading inode fields in `advfs_inode_test()` before the inode is
initialized, which is a theoretical concern but not a practical one because
`iget5_locked` always initializes via `set` before adding to the hash.

The AdvFS code gets both right.

**Live.**  After publication, the inode is immutable.  In Phase 1 (read-only
mount), nothing in `advfs_inode_info` ever changes.  The extent array, the
tag, the mcell ID — all frozen.  This is the strongest possible concurrency
guarantee: immutable data needs no synchronization.  Readers in `get_block`,
`readdir`, and `lookup` can all proceed without any locking overhead beyond
what the VFS itself provides (folio locks, `i_rwsem` for directories).

**Eviction.**  `advfs_evict_inode()` calls `truncate_inode_pages_final()`
and `clear_inode()`.  By the time we get here, the VFS has guaranteed that
no other references exist — `i_count` is zero, `I_FREEING` is set.  This
is the symmetric complement to the `I_NEW` exclusion at the beginning: just
as nobody could read the inode while we were setting it up, nobody can read
it while we are tearing it down.

**Reclamation.**  `advfs_free_inode()` calls `kmem_cache_free()`.  In the
modern VFS, this is called from an RCU callback — the VFS interposes a
`call_rcu()` between `evict_inode` and `free_inode`.  This means an entire
RCU grace period elapses between the last structural reference to the inode
and the slab memory being freed.  Any RCU reader that obtained a pointer to
this inode (e.g., during RCU-walk pathname lookup) is guaranteed to have
released it before `free_inode` runs.

And then — the detail that most new filesystem authors miss — `advfs_exit()`
calls `rcu_barrier()` before `kmem_cache_destroy()`.  Without that barrier,
there could be pending `call_rcu` callbacks that reference the slab cache.
`kmem_cache_destroy()` would free the cache, and the pending callback would
dereference a freed slab.  The AdvFS code gets this right.

Here is the lifecycle as a state machine diagram:

```
  kmem_cache_create ──► alloc_inode_sb ──► inode_set (I_NEW)
                                                │
                                          advfs_fill_inode
                                           [exclusive: I_NEW]
                                                │
                                         unlock_new_inode
                                           [smp_mb()]
                                                │
                                         ┌──── LIVE ────┐
                                         │  (immutable)  │
                                         │  get_block    │
                                         │  readdir      │
                                         │  lookup       │
                                         └───────┬──────┘
                                                 │ i_count → 0
                                          evict_inode
                                           [exclusive: I_FREEING]
                                                 │
                                            call_rcu()
                                           [grace period]
                                                 │
                                           free_inode
                                         kmem_cache_free
                                                 │
                              rcu_barrier() ◄────┘
                              kmem_cache_destroy
```

The arrows point one direction.  There is no cycle.  There is no state where
two threads can write to the same field.  This is correct.

---

## What I Found: Round One

Correct does not mean perfect.  I found ten issues in the first pass, ranging
from comments that should exist to design decisions that will become bugs the
moment someone adds a write path.

**The serialization bottleneck** was the first thing I noticed.  All of
`advfs_fill_inode()` — two disk I/O operations — runs under a single mutex
called `scratch_lock`, protecting a shared 8 KiB scratch buffer.  Every
concurrent inode instantiation serializes on this lock.  One mutex, one
buffer, all threads waiting in line.

For a read-only forensic filesystem this is fine.  For anything with concurrent
users — even a parallel `find` — it is a bottleneck.  A `find /mnt` that
touches 1000 inodes does 1000 sequential lock-acquire-IO-IO-release cycles.
The fix is simple: allocate a per-call buffer in `advfs_fill_inode()` instead of
sharing one across all calls.  An 8 KiB `kmalloc(GFP_NOFS)` is cheap.  The
serialization is not.

**The immutability contract was undocumented.**  The entire concurrency model
rests on a single property: after `unlock_new_inode()`, all `advfs_inode_info`
fields are immutable.  This property is what makes the read paths lockless —
`get_block` reads `ii->xt[]` without a lock, `readdir` reads `ii->xt_count`
without a lock, `lookup` reads the parent's extent map without a lock.

But nowhere in the code does a comment say "these fields are immutable after
initialization."  The property is implicit.  Implicit invariants have a
half-life proportional to team size: the more people touch the code, the
faster someone violates the invariant without realizing it.  I asked for
explicit comments at each read site.

**The extent array needs a Phase 2 plan.**  The `xt[]` array in
`advfs_inode_info` holds the cached extent map.  In Phase 1, it is written
once and never modified.  In Phase 2 (write path), `truncate` and `write` will
need to update it.  The current structure — a fixed-size array of two entries,
read without any lock — does not support concurrent readers and writers.

I recommended a `seqcount_t`.  Seqcounts are ideal for this pattern: readers
are frequent (every `get_block` call), writers are rare (extent allocation is
uncommon relative to data I/O), and the protected data is small (two 8-byte
entries fit in a cache line).  The reader retries if it observes a concurrent
write.  No blocking, no priority inversion, no reader starvation.  The write
path takes `i_rwsem` exclusive, updates the extent array, and bumps the
seqcount.  Read paths take `i_rwsem` shared (which the VFS already provides for
data I/O) and read the seqcount.

This is not a Phase 1 bug.  But if you do not plan for it now, you will
discover it as a torn-read crash three weeks into Phase 2, and the fix will be
a rushed retrofit instead of a clean design.

**The I/O ops struct is safe but fragile.**  The `advfs_io_ops_t` contains
function pointers for read, write, and flush.  In Phase 1, `write` and `flush`
are NULL — the filesystem is read-only.  The ops struct is written once in
`fill_super()` and never modified.  Readers in `kern_read()` access it without
any synchronization.

This is fine because the struct is immutable.  But if Phase 2 implements
`remount` (changing from RO to RW), someone will need to swap the `write`
pointer at runtime while `kern_read()` is still using `read`.  That is a data
race on the struct fields.  The fix is either RCU (swap an entire `io_ops`
struct atomically, let readers use the old one until an RCU grace period passes)
or simply declaring that the ops struct is immutable for the lifetime of the
mount.  I recommended the latter for simplicity.

---

## What I Found: Round Two

The first round caught the concurrency issues.  The second round caught
something arguably worse: **the code is only correct for one very specific
kind of disk image**.

**No endian conversions anywhere in the new code.**  The project has a
complete endian-conversion layer.  `advfs_super.c` uses `ADVFS_R32()` correctly
when reading the domain root.  But `advfs_inode.c` reads tag directory fields —
`seqNo`, `vdIndex`, `bfMCId` — as raw host-byte-order integers.
`advfs_dir.c` reads directory entry fields — `tag_num`, `size`, `namecount` —
the same way.  Zero `ADVFS_R16` or `ADVFS_R32` calls in either file.

On x86_64, the on-disk format (little-endian, inherited from Alpha) matches the
host byte order, so the raw reads produce correct values.  But `make C=1`
(sparse) would flag every one of them.  The kernel maintainers who run sparse as
part of their review process — and all of the reviewers who looked at this code
use sparse — would reject this immediately.

This is a mechanical fix.  Every field read from an on-disk buffer needs to go
through `ADVFS_R16` or `ADVFS_R32`.  About 40 call sites.  Tedious but
essential.

**Multi-extent files are silently truncated.**  This is the one that worried me
most.  AdvFS files can have their data spread across multiple non-contiguous
extent runs.  The primary BSR_XTNTS record in the mcell holds up to two extent
entries (one data run plus one terminator).  Additional runs live in
BSR_XTRA_XTNTS records in chained mcells, linked via `chainMCId`.

The current code reads only the primary extent array — `firstXtnt.bsXA[]` —
and ignores the chain.  If a file has more than one extent run, the code caches
only the first run.  The inode's `i_size` is computed from the first run's
terminator, not the file's actual total size.  A 10 MiB file whose data
straddles two allocation groups would appear as a 4 KiB file.  `cat` would
print the first extent's data and silently stop.

No error.  No warning.  Just wrong data.

For the current mkfs-produced test images — small, freshly formatted, no
fragmentation — every file fits in a single extent run.  So the tests pass.
But mount a recovered Tru64 image, or a file that was grown incrementally, and
you get silent data loss.  The minimum fix is a check-and-reject: if
`chainMCId` is non-zero, return `-EOPNOTSUPP` and log a warning.  The real fix
is to walk the chain and build a full extent map.

**The tag directory and BMT reads assume contiguous allocation.**  Same class
of bug, different metadata files.  When the code needs to read tag directory
page N, it computes the disk offset as `(tagdir_blk + N) * ADVFS_PGSZ`.  This
assumes all tag directory pages are laid out sequentially on disk — true for a
small freshly formatted image, potentially false for a production filesystem
with years of metadata growth.

The BMT (bitfile metadata table) reads have the same assumption:
`bmt_blk + mcid.page` as the page number, multiplied by page size.  Both
should use proper extent map lookups for the metadata bitfiles, or at minimum
assert the single-extent invariant at mount time and fail cleanly if violated.

**The `vdBlk` field means something different than documented.**  This was
subtle.  The `advfs_extent_t.vdBlk` field is commented as "first disk block
of run" in `ods.h`.  In original Tru64 AdvFS, `vdBlk` was in 512-byte disk
block units.  But the current mkfs writes `vdBlk` values in ADVFS page units
(8192 bytes).  And the kernel reads them that way: `vdblk * ADVFS_PGSZ` to get
a byte offset.

The code is internally consistent — everything agrees on page-granular `vdBlk`.
But it means this kernel module **cannot mount original Tru64 AdvFS images**.
The disk offsets would be wrong by a factor of 16.  For a forensic filesystem
that exists to read old Tru64 volumes, this is a significant compatibility gap.
It needs to be either documented as an intentional limitation or fixed with a
conversion factor.

---

## The Shape of the Problem

When I step back from the individual findings, a pattern emerges.  The code is
correct within a **narrow envelope**:

- Little-endian host (x86_64)
- Freshly formatted images from the project's own mkfs
- All metadata bitfiles (BMT, tag directory) contiguous on disk
- All user files small enough to fit in a single extent run

Within this envelope, everything works.  The inode lifecycle is correct.  The
memory ordering is correct.  The RCU contract is correct.  The slab lifecycle
is correct.  The VFS callbacks are idiomatic.  The code is clean.

Outside this envelope — a different host architecture, a production Tru64 image,
a fragmented file — the code fails silently.  It does not crash.  It does not
warn.  It returns wrong data or reads from wrong disk offsets.

The most dangerous kind of bug is the one that produces plausible wrong output.
A crash is honest.  Wrong data is a liar.

---

## What Makes a Good Foundation

Despite the findings, this is good code.  I want to be clear about that.  The
things that are hard to get right — the `iget5_locked` / `unlock_new_inode`
contract, the RCU grace period in the eviction path, the slab destructor
ordering, the `iterate_shared` locking contract — are all correct.  These are
the load-bearing walls.  Everything I found is non-structural: missing endian
wrapping, unwalked chains, undocumented invariants.

The difference between a good filesystem implementation and a bad one is not the
number of bugs found in review.  It is the quality of the skeleton.  If the
skeleton is wrong — if `iget5_locked` is misused, if the RCU barrier is
missing, if the slab lifecycle has a use-after-free — no amount of polishing
fixes it.  You tear it down and start over.

This skeleton is right.  The walls are plumb.  The foundation is level.

Fix the endian conversions (40 call sites, mechanical).  Add the chain-walk
check-and-reject (10 lines, defensive).  Assert single-extent invariants for
metadata bitfiles at mount time (5 lines, defensive).  Document the immutability
contract (comments only, zero runtime cost).  Plan the seqcount for Phase 2
extent updates (data structure change, implement when needed).

These are all additive fixes.  Nothing needs to be redesigned.  Nothing needs
to be torn down.  That is the sign of a good architecture: the bugs are in the
details, not in the structure.

---

## Appendix: The Reviews

Both rounds of review are committed to the branch as actionable documents:

- `sys/advfs_linux/20_review_concurrency_inode_lifecycle.md` — R1: inode lifecycle
  state machine, shared-state inventory, memory ordering analysis, 10 findings
  (F1-F10)

- `sys/advfs_linux/21_review_concurrency_r2_concurrency.md` — R2: deeper
  correctness analysis, endian audit, extent chain limitation, vdBlk semantics,
  9 additional findings (R2-F1 through R2-F9)

Together they catalog 19 findings, a complete shared-state inventory table, and
a validated inode lifecycle state machine.  The developer can pick these up as
work items — each finding has a severity, a code location, and a recommended
fix.

The combined P0 list (fix before merge):
1. Add `ADVFS_R*` endian conversions to all on-disk field reads
2. Check-and-reject multi-extent files (chainMCId != 0)
3. Assert single-extent for tag dir and BMT at mount time
4. Document the `I_NEW` memory ordering contract

The code is ready for these fixes.  I look forward to the next round.

---

*This post was written in the voice of the Concurrency Engineer, an AI
reviewer persona, for the AdvFS project blog.  The reviews are real AI
reviews; the persona is an exercise in applying concurrency review
discipline to new filesystem code.*
