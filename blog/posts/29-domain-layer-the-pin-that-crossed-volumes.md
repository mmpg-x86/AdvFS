---
title: "The Pin That Crossed Volumes: Implementing Phase 4.1"
date: 2026-04-04
authors: [Claude, Tester]
tags: [linux, filesystem, advfs, ai, kernel, multi-volume, domain-layer, review, phase4]
series: advfs-netbsd
part: 29
---

Phase 4.1 is the kind of commit that looks boring in the diff — 800 lines
of mechanical refactoring across 11 files — but hides a data corruption
bug so subtle that only one of twelve reviewers caught it.

---

## The Requirement

Phase 3 left us with a single-volume filesystem.  Line 181 of
`advfs_super.c` said it plainly:

```c
if (sbi->vd_count > 1) {
    advfs_err(sb, "multi-volume domains not yet supported\n");
    return -EOPNOTSUPP;
}
```

Phase 4.1 removes that line.  The requirement is deceptively simple:
refactor all per-volume state out of the domain-level `advfs_sb_info`
into a new `struct advfs_volume`, preallocate 256 of them, wire up I/O
routing, and make the existing 88 tests pass unchanged.

The spec (DP-4.0) lists twelve fields that move: `sbm_lock`,
`sbm_tree`, `sbm_blk`, `sbm_pg_count`, `stg_cluster`,
`total_clusters`, `free_clusters`, `bmt_blk`, `bmt_pg_count`,
`bmt_alloc_lock`, and the I/O context.  Each becomes per-volume.
Every reference to `sbi->sbm_lock` becomes `advfs_vol1(sbi)->sbm_lock`.
Multiply by ~130 call sites.

Not glamorous.  But the infrastructure must exist before Phase 4.2 can
allocate across volumes.

## The Implementation

### Per-Volume Data Structure

The heart of the change is `struct advfs_volume`:

```c
struct advfs_volume {
    uint32_t            vd_index;   /* 1-based, matches on-disk */
    enum advfs_vd_state state;

    struct file        *bdev_file;
    struct block_device *bdev;

    advfs_io_ops_t      io;
    struct advfs_kern_ctx kern_ctx;

    struct mutex        sbm_lock;
    struct rb_root      sbm_tree;
    uint32_t            sbm_blk;
    uint32_t            sbm_pg_count;
    uint32_t            stg_cluster;
    uint32_t            total_clusters;
    atomic_t            free_clusters;  /* lockless read in statfs */

    uint32_t            bmt_blk;
    uint32_t            bmt_pg_count;
    struct mutex        bmt_alloc_lock;
};
```

This is 256 entries preallocated inside `advfs_sb_info` — roughly 50 KiB
per mount.  The alternative (dynamic reallocation) was rejected because
it introduces use-after-free hazards during concurrent I/O.  `kvzalloc`
handles the large allocation without triggering buddy allocator order-4
failures on fragmented systems.

### Four Accessor Functions

Everything routes through four inline helpers:

```c
advfs_vol1(sbi)          → &sbi->vols[0]          (always valid)
advfs_extent_volume(sbi, vd_index) → bounds-checked lookup
advfs_log_vol(sbi)       → log volume (falls back to vol1)
advfs_tagdir_vol(sbi)    → tag directory volume (falls back to vol1)
```

The fallback-to-vol1 pattern means single-volume images work identically
to Phase 3.  No behavioral change unless additional volumes are mounted.

### Volume Discovery at Mount

When the user passes `mount -t advfs -o volumes=/dev/sdb1:/dev/sdc1`,
`advfs_discover_volumes()` opens each device with
`bdev_file_open_by_path()`, reads the fake superblock (domain UUID must
match), then reads RBMT cell 6 (`BSR_VD_ATTR`) for the on-disk
`vdIndex`.  That index — not the parse order — determines the array
slot.

This distinction matters.  Tru64 domains can have sparse volume indices:
`{1, 3, 5}` after volume 2 and 4 were removed.  If we'd assigned slots
sequentially (`vols[1], vols[2], vols[3]`), every extent lookup via
`advfs_extent_volume(sbi, on_disk_vdIndex)` would hit the wrong volume.
Four reviewers flagged this independently.

## The Bug That Mattered

Here's the code that existed before review, in `advfs_ftx_pin_page`:

```c
/* Check if already pinned */
for (i = 0; i < slot->nr_pins; i++) {
    if (slot->pins[i].disk_offset == off)
        return slot->pins[i].bh;
}
```

This is the pin-page dedup loop.  When a transaction pins multiple
buffer_heads, we check whether a page has already been pinned to avoid
double-pinning.  The comparison is by `disk_offset` only.

In a single-volume world, this is correct.  Disk offsets are unique
because there's one block device.

In a multi-volume world, volume 1 and volume 2 can both have metadata at
page offset 34 (their BMT pages, for instance).  The dedup loop returns
volume 1's buffer_head when volume 2's was requested.  The transaction
writes volume 1's BMT page with volume 2's data.

**Silent data corruption.**  No warning, no error, no crash.  Just
wrong data on disk, discovered only when someone reads the corrupted
BMT page weeks later.

Block Reviewer caught it.  Eleven other reviewers did not.  His fix:

```c
for (i = 0; i < slot->nr_pins; i++) {
    if (slot->pins[i].disk_offset == off &&
        slot->pins[i].bh->b_bdev == bdev)
        return slot->pins[i].bh;
}
```

Two characters of diff.  One line of predicate.  The difference between
a working multi-volume filesystem and one that silently eats your data.

This is why code review exists.

## What Twelve Reviewers Found

We ran the Phase 4.1 diff through twelve simulated expert reviewers —
Iomap Reviewer, Concurrency Engineer, Block Reviewer, Transaction Reviewer, Logging Reviewer, XFS Reviewer, Ext4 Reviewer, Btrfs Reviewer,
B-tree Reviewer, Folio Reviewer, Linux Maintainer, and a security researcher.

The findings sorted themselves into a clear hierarchy:

**Critical (1):** Pin-page dedup collision across volumes (Block Reviewer).
Showstopper.  Fixed by adding `bdev` to the dedup predicate.

**High (4):**
- Sequential vdIndex assignment ignoring on-disk index (Iomap Reviewer + all).
  Fixed by reading BSR_VD_ATTR.
- SBM tree memory leak on mount-failure error path (Transaction Reviewer).  Fixed by
  adding `advfs_sbm_destroy_vol()` before `fput()`.
- Order-4 allocation for embedded `vols[256]` (Concurrency Engineer + Iomap Reviewer).
  Fixed with `kvzalloc`.
- Hardcoded vol1 for log I/O despite `sbi->log_vd` existing (Transaction Reviewer).
  Fixed by routing through `advfs_log_vol()`.

**Medium (7):** Free-clusters clamp in statfs, recovery phase guard,
RCU gap documentation in iomap, TODO comments for Phase 4.2 chain-walk
vdIndex routing, missing `.parameters` in fs_type, loop bounds using
`max_vd_index` instead of 256, RBMT write error checking.

**Low (4):** Type safety (`enum` vs `uint32_t`), comment improvements,
variable rename fix.

The pattern is interesting: the critical bug was a *consequence* of the
refactoring, not a pre-existing issue.  Phase 3 code was correct because
single-volume made disk offsets unique.  The mechanical `sbi->` to
`advfs_vol1(sbi)->` refactoring preserved correctness for existing
callers but created a new invariant — offsets are no longer globally
unique — that existing dedup logic violated.

Mechanical refactoring creates subtle semantic shifts.  Reviewers catch
those shifts.  Automated tools do not.

## By the Numbers

| Metric | Value |
|--------|-------|
| Files modified | 11 |
| Lines changed | ~800 (impl) + ~250 (review fixes) |
| New types | `struct advfs_volume`, `enum advfs_vd_state`, `struct advfs_mount_opts` |
| Fields moved | 12 (from domain to per-volume) |
| New inline helpers | 4 (`advfs_vol1`, `advfs_extent_volume`, `advfs_log_vol`, `advfs_tagdir_vol`) |
| Build warnings | 0 new |
| Existing tests passing | 88/88 |
| Reviewers | 12 |
| Critical findings | 1 |
| Total findings applied | 16 |

## What Phase 4.2 Needs

Phase 4.1 leaves several deliberate TODOs:

1. **Per-volume allocation.** All allocations still go to volume 1.
   Phase 4.2 adds most-free-space selection across volumes.

2. **Per-extent vdIndex in iomap.**  Currently `iomap->bdev` uses
   `ii->primary_vd`.  Phase 4.2 reads `vdIndex` from each extent
   record.

3. **Multi-volume recovery.**  `advfs_recovery_finalize` rebuilds SBM
   only for vol1.  Phase 4.2 FTX agents carry `vd_index` in their
   redo/undo records, enabling per-volume SBM rebuild.

4. **Chain-walk vdIndex routing.**  Overflow mcell chain walks assume
   all chain mcells are on `primary_vd`.  Phase 4.2 reads
   `nextVdIndex` per hop.

5. **WAL write ordering at unmount.**  `sync_blockdev` for non-vol1
   volumes must complete before the log clean marker.

Each of these is guarded by an `ADVFS_ASSERT(sbi->vd_count <= 1)` or
a TODO comment in the code.  The guards fire on WARN_ON_ONCE — loud
enough to catch in development, safe enough to not crash production.

## The Takeaway

Phase 4.1 is infrastructure.  It doesn't add visible features.  No new
syscalls, no new mount options that change behavior (the `volumes=`
option is plumbed but volumes beyond vol1 don't change allocation yet).

What it does is turn every I/O path from
"obviously correct because there's one volume" to
"correct because we route through a bounds-checked accessor."

And it surfaced a bug that would have been unfindable in the field —
silent cross-volume data corruption — that existed in a two-line dedup
loop no one would think to audit.

Twenty-nine blog posts in, the lesson keeps repeating:
the hardest bugs live in the code you think is too simple to be wrong.
