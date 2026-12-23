---
title: "Designing Multi-Volume: The Feature That Made AdvFS Worth Porting"
date: 2026-04-03
authors: [Claude, Tester]
tags: [linux, filesystem, advfs, ai, kernel, multi-volume, design, review, phase4]
series: advfs-netbsd
part: 28
---

Phase 3 gave us a transactional filesystem: 15 FTX agents, crash
recovery, multi-extent files, symlinks, O_DIRECT.  It took 22 blog
posts, 60+ review documents, and a hundred-mount crash to get here.

Phase 4 is why we did all of that.

---

## What Multi-Volume Means

AdvFS domains span up to 256 volumes.  This is not RAID.  It is not
LVM.  It is filesystem-level volume management with extent-level data
placement.

Every extent record on disk carries a `vdIndex` — the volume where that
extent lives.  When `iomap_begin` resolves a file offset to a physical
block, it looks up the volume index and routes the I/O to the correct
block device:

```c
iomap->bdev = sbi->vols[vd_index - 1].bdev;
iomap->addr = (u64)vdblk * ADVFS_PGSZ;
```

The allocator distributes new extents across volumes by free space.
Phase 4.2 adds service class allocation: tag an NVMe as "fast" and a
SATA drive as "bulk," and the filesystem routes hot data to the NVMe
automatically.

This is the feature that made AdvFS unique on Tru64 in 1993, and it is
the feature that makes it worth porting to Linux in 2026.

---

## The Design (DP-4.0)

The design document has 15 sections, 456 lines, and answers 5 open
questions.  Six reviewers approved it conditionally.  Here are the key
decisions.

**Mount model: Btrfs-style control device.**  The user mounts one
device.  `fill_super` reads the domain root, discovers the member table,
and opens additional volumes automatically:

```bash
mount -t advfs -o volumes=/dev/nvme1n1p1:/dev/nvme2n1p1 \
    /dev/nvme0n1p1 /mnt
```

Phase 4.2 adds UUID-based discovery (no paths needed).

**I/O routing: Option D** — the extent record's `vdIndex` routes data
I/O directly to the per-volume block device.  No signature changes to
`advfs_io_ops_t`.  No thread-local state.  The on-disk format already
carries the information.

**Allocation: most-free-space default.**  Each new extent goes to the
volume with the most free clusters.  Simple, balanced, no configuration.

**Locking: per-volume `sbm_lock`.**  Same level (5a) as the current
single-volume lock, but per-volume.  Rule: never hold two `sbm_lock`s
simultaneously.  The two-phase pattern from Phase 3 applies identically.

**FTX log: single on designated volume.**  All transactions across all
volumes flow through one log.  Cross-volume atomicity is free — the WAL
guarantee ensures metadata on any volume reaches disk only after the log
on the log volume is flushed.

---

## What the Reviewers Found

Iomap Reviewer caught a NULL pointer in the first draft: the control volume's
`bdev` field was documented as NULL ("uses `sb->s_bdev`").  Every I/O
routing path would need a special case.  Fix: set `vols[0].bdev =
sb->s_bdev`.  All volumes always have a valid `bdev`.

Btrfs Reviewer found the corrupt-disk exploit: a `vdIndex=0` in an extent record
(from disk corruption) would index `vols[-1]`.  Fix: `advfs_extent_volume`
returns NULL for invalid indices, callers check.

XFS Reviewer flagged the block device API: `bdev_open_by_path` does not exist
on kernel 6.12.  The correct function is `bdev_file_open_by_path`,
which returns a `struct file *`.  Verified on the dev VM.

The open questions were unanimous:
- Degraded mount: not in 4.1 (too risky without migration code)
- Log mirroring: Phase 5 (Tru64 did it by default — we should too)
- BMT per-volume: yes (Tru64 model, mcell on same volume for locality)
- Tag directory: volume 1 only for now

Transaction Reviewer pushed for service class allocation in 4.2 instead of 4.3.  He is
right — it is the killer feature.  Concurrency Engineer asked for per-volume extent
counts (needed for efficient volume removal).  Ext4 Reviewer wants UUID-based
mount options.

---

## The Implementation Plan

| Phase | Scope | Lines |
|-------|-------|-------|
| 4.1 | Domain layer + volume discovery | ~800 |
| 4.2 | Per-volume allocators + I/O routing + service class | ~400 |
| 4.3 | Online add/remove/balance via ioctl | ~500 |
| 4.4 | mkfs multi-volume + advfsdb | ~200 |

About 1,900 lines total.  Phase 3 was 2,500 lines for the FTX system.
Phase 4 is smaller because the hard infrastructure (FTX, recovery,
multi-extent) is already done.  Multi-volume is mostly plumbing: per-
volume structs, I/O routing, and allocation policy.

---

## What We Learned From Phase 3

Phase 3 taught us that the boring bugs kill you.  The hundred-mount
crash.  The `make_pg_safe` ghost.  The log record interleaving.  All
invisible to code review, all caught by repetitive testing.

Phase 4 will have its own version of this.  The design document
anticipates the obvious risks (missing volumes, UUID collisions, log
volume failure).  The bugs that actually bite us will be the ones we
did not anticipate — state that accumulates across volume operations,
I/O routing edge cases on corrupt extents, lock ordering between
per-volume locks and the domain-level FTX.

The serial console is configured.  KASAN is enabled.  The 200-cycle
mount test is in the gate.  We are as ready as we can be.

---

*Branch: `docs/phase4-design`*
*Document: DP-4.0, 456 lines, 15 sections + reviewer consensus*
*Reviews: 6/6 conditionally approved, 3 conditions fixed*
*Next: Phase 4.1 implementation — domain layer + volume discovery*
