# AdvFS Linux Kernel Module — Production Roadmap

**Version:** 1.0
**Date:** 2026-03-31
**Target:** Production-quality Linux filesystem, commercial-grade reliability
**Strategy:** Linux-first, prove technical value, backport to NetBSD

---

## Executive Summary

AdvFS is a transactional, multi-volume, extent-based filesystem from DEC's
Tru64 UNIX. We're implementing it as a Linux kernel module to prove commercial
viability before backporting to NetBSD.

Phase 1 (read-only mount) is ~85% complete. This roadmap covers Phases 1-3
(RO, RW, journal + recovery), then benchmarks, containers, multi-volume, and
the NetBSD backport. Each phase has explicit design decision checkpoints where
the implementation pauses for architectural review before proceeding.

**End goal:** A filesystem that can be used for container storage with RAID
backing, offering transactional metadata consistency, snapshots via fileset
clones, and online volume management — capabilities that require ext4+LVM or
Btrfs/ZFS today but were native to AdvFS in 1993.

---

## Architecture Overview

```
┌───────────────────────────────────────────────────────────────────┐
│ VFS Layer (Linux)                                                  │
│   mount, lookup, readdir, read, write, fsync, stat                │
└────────────────────────┬──────────────────────────────────────────┘
                         │ sys/advfs_linux/ (VFS glue)
┌────────────────────────▼──────────────────────────────────────────┐
│ FS Layer (POSIX semantics)                                         │
│   BMTR_FS_STAT (mode/uid/gid/timestamps)                          │
│   Directory entries (name → tag mapping)                           │
│   Symlinks, special files, hard links                              │
└────────────────────────┬──────────────────────────────────────────┘
                         │ lib/advfs/ (shared userspace + kernel)
┌────────────────────────▼──────────────────────────────────────────┐
│ BS Layer (Bitfile Storage)                                         │
│   BMT/RBMT (mcell chains, typed records)                           │
│   Extent maps (BSR_XTNTS, BSR_XTRA_XTNTS)                        │
│   Tag directory (tag → mcell mapping)                              │
│   SBM (storage bitmap, per-volume free space)                      │
│   FTX (fault-tolerant transactions, write-ahead log)               │
└────────────────────────┬──────────────────────────────────────────┘
                         │ advfs_io_ops_t (I/O abstraction)
┌────────────────────────▼──────────────────────────────────────────┐
│ Volume Layer                                                       │
│   Phase 1-2: single volume via Linux block device (LVM/dm/mdraid) │
│   Phase 4: native multi-volume domain (vdT, service class alloc)  │
└───────────────────────────────────────────────────────────────────┘
```

---

## Phase 1: Read-Only Mount (current — ~85% complete)

### Status

| Component | Status | Lines | Tests |
|-----------|--------|-------|-------|
| Module skeleton + fs_context | Done | ~150 | test_insmod, test_reload_cycle |
| advfs_io_kern.c (sb_bread backend) | Done | ~80 | test_compat_build |
| fill_super (magic, RBMT, domain attrs) | Done | ~200 | test_mount_ro, test_statfs |
| iget5_locked + fill_inode | Done | ~250 | test_stat_inode |
| advfs_dir.c (lookup, readdir) | Done | ~200 | test_ls_root, test_readdir_large |
| advfs_file.c (block_read_full_folio) | Done | ~100 | test_cat_file, test_cat_large |
| Truncated/corrupt image rejection | Done | ~50 | test_mount_truncated, test_mount_corrupt |
| BMTR_FS_STAT (real mode/uid/gid/timestamps) | In progress | ~50 | test_real_mode, test_real_timestamps |
| Endian conversion sweep | In progress | ~40 sites | — |
| xfstests P0 gate | Pending | — | test_xfstests_p0 |

### Remaining for Phase 1 Gate

1. BMTR_FS_STAT pipeline finishes (running now)
2. All 27 kernel tests pass
3. xfstests `-g quick` with exclusion list: zero FAILs
4. Zero KASAN/LOCKDEP/UBSAN reports in serial log
5. Tru64 reference image validation (mount `clean_64m.img`, verify)

### Design Decision Checkpoint: DP-1

Before declaring Phase 1 complete, reviewers must confirm:

- [ ] `advfs_fs_stat_t` divergence from OG Tru64 documented (int64_t timestamps
      vs int32_t); kernel rejects smaller OG records via bCnt check, fallback activates
- [ ] Reference Tru64 images (`tests/images/clean_*.img`) mount correctly
      (BMTR_FS_STAT absent → legacy fallback path; no crash, no corruption)
- [ ] Endianness handling is correct for all multi-byte on-disk fields
- [ ] `statfs` reports accurate free/used from domain attributes
- [ ] No memory leaks after 100x mount/umount cycle (kmemleak)

---

## Phase 2: Read-Write Mount

### 2.0 Design Phase (before any code)

**DECISION CHECKPOINT DP-2.0: Data Path Architecture**

The most consequential design decision of the entire project. Two options:

**Option A: buffer_head + FTX (faithful port)**

Follow the Tru64 model. Metadata writes go through FTX with page pinning
(`rbf_pinpg` equivalent). Data writes use `block_write_full_folio` + `get_block`.
FTX handles metadata atomicity; data is write-ordered via Linux writeback.

```
write(2)
  → generic_file_write_iter
    → write_begin: advfs_get_block maps or allocates block
    → write_end: mark_buffer_dirty
    → writeback: block_write_full_folio → submit_bio
  metadata:
    → FTX transaction wraps: extent allocation, SBM update, BMTR_FS_STAT update
    → ftx_done writes redo/undo to log
```

Pro: Simpler. Reuses Phase 1 `get_block`. FTX is bounded (11 nest levels, 30 slots).
Con: buffer_head is legacy. No large folio support for writes. Performance ceiling.

**Option B: iomap + FTX (modern path)**

Use the iomap framework for all data I/O. FTX still handles metadata atomicity.
iomap provides `write_begin`/`write_end`, `writepages`, `direct_IO`, `fiemap`,
and large folio support in one framework.

```
write(2)
  → generic_file_write_iter
    → iomap_write_begin: advfs_iomap_begin resolves extent or allocates
    → iomap_write_end: mark folio dirty
    → writeback: iomap_writepages coalesces dirty folios → advfs_iomap_begin
    → submit_bio with extent-sized bios
  metadata:
    → FTX transaction (same as Option A)
```

Pro: Modern. Large folio support. Better write coalescing. `direct_IO` comes free.
Con: More upfront work. iomap_begin must handle allocation under write context.

**DECISION (post-review, v2): Option B — iomap for data writes from day one.**

All six reviewers (XFS Reviewer, Iomap Reviewer, Ext4 Reviewer, Transaction Reviewer, Btrfs Reviewer, Concurrency Engineer) rejected
Option A. Starting with buffer_head then migrating to iomap writes the data
path twice. The iomap `iomap_begin` callback is structurally identical to
`get_block` but gives writepages, direct_IO, fiemap, and large folios for
free. Buffer_head remains for metadata I/O (BMT, tag directory) under the
journal — this is independent of the data path.

Hybrid approach (Ext4 Reviewer):
- Keep Phase 1 `block_read_full_folio` for reads (working, don't touch)
- Add `iomap_file_buffered_write` + `iomap_writepages` for writes (Phase 2)
- Metadata uses buffer_head + journal (Phase 2.5)

**NEW CHECKPOINT: DP-2.L — Locking design review (Concurrency Engineer)**

Before ANY Phase 2 code, produce a locking hierarchy document covering:
- Lock ordering for all Phase 2 operations (write, allocate, create, rename)
- Journal lock / transaction reservation model (what happens when log is full?)
- Interaction between iomap callbacks and filesystem locks
- How `alloc_lock` interacts with journal commit thread
Reviewers must sign off on DP-2.L before DP-2.0 implementation begins.

**REORDERING (XFS Reviewer): Journal BEFORE directory mutation.**

Original: 2.1 write → 2.2 alloc → 2.3 extents → 2.4 dir → 2.5 journal
Revised:  2.1 iomap write → 2.2 alloc → 2.3 journal → 2.4 dir → 2.5 extents

File creation requires 5 atomic steps (tag alloc, mcell alloc, write records,
dir entry, nlink update). Without journal, crash mid-create leaves orphans.
Never ship unprotected multi-step metadata operations.

### 2.1 Write I/O Backend

```
lib/kernel/advfs_io_kern.c:
  + kern_write(ctx, offset, buf, len)
    → sb_getblk(sb, blk)
    → memcpy to bh->b_data
    → mark_buffer_dirty(bh)
    → brelse(bh)
    → returns ADVFS_E_OK

sys/advfs_linux/advfs_super.c:
  - Remove SB_RDONLY enforcement
  + Accept rw mount (with explicit -o rw)
  + advfs_sync_fs: flush dirty buffers + FTX log
```

**Gate 2.1:** `mount -t advfs /dev/vdb /mnt && echo test > /mnt/existingfile` works.
File content updated on remount.

### 2.2 SBM and Extent Allocation

**DECISION CHECKPOINT DP-2.2: Allocator Data Structure**

The Tru64 SBM uses a flat bitmap with a linear free-list (`stgDescT` linked
list sorted by cluster number). This is O(n) for allocation where n = number
of free runs.

Options for the Linux port:

**Option A: Faithful bitmap + free list (Tru64 compatible)**
- Same on-disk format, linear scan
- Pro: On-disk compatible with Tru64 images, simple implementation
- Con: O(n) allocation degrades on fragmented volumes

**Option B: Bitmap + in-memory red-black tree index**
- On-disk SBM unchanged (bitmap)
- In-memory: `struct rb_root` indexing free runs by (size, offset)
- Pro: O(log n) allocation, best-fit or first-fit selectable
- Con: Memory overhead per free run (~48 bytes per `rb_node`)

**Option C: Bitmap + block group structure (ext4-style)**
- Divide volume into block groups (e.g., 128MB each)
- Per-group free count, per-group buddy allocator
- Pro: O(1) group selection, good locality, parallelizable
- Con: Changes allocation semantics vs Tru64; new on-disk metadata

**Recommendation: Option B.** On-disk compatible with Tru64. In-memory tree
is rebuilt from SBM at mount time (or lazily). Fits the "faithful format,
modern implementation" strategy. The rb-tree can be replaced with block groups
in Stage B (NVMe-optimized format) without changing the on-disk format.

```
lib/advfs/advfs_sbm.c (new, shared):
  advfs_sbm_scan()      — rebuild free-run tree from bitmap
  advfs_sbm_alloc()     — find free run of N clusters, mark allocated
  advfs_sbm_free()      — mark clusters free, coalesce adjacent runs
  advfs_sbm_summary()   — return total/free/used for statfs

sys/advfs_linux/advfs_alloc.c (new):
  advfs_extent_alloc()  — allocate extent, update SBM + mcell + extent map
  advfs_extent_free()   — return extent to SBM (deferred delete list)
  Protected by sbi->alloc_lock (mutex) — single allocator per mount
  Phase 4 adds per-volume allocators for parallelism
```

**Gate 2.2:** File write that grows the file (new extent allocated). `df` shows
reduced free space. `advfsdb verify` confirms SBM consistency.

### 2.3 Extent Map Updates

```
Extend lib/advfs/advfs_extents.c:
  advfs_extent_insert() — add new extent to in-memory map
  advfs_extent_remove() — remove extent (truncation)
  advfs_extent_split()  — split extent at offset (COW preparation)

Kernel writes updated extent records back to mcell via FTX (Phase 2.5).
Until FTX exists: direct buffer writes with fsync ordering.
```

**DECISION CHECKPOINT DP-2.3: Extent Map In-Memory Structure**

Current: flat array in `advfs_inode_info` (binary search, O(log n) lookup).
Write path needs insert/delete/split.

Options:
- **Array with memmove** — simple, cache-friendly, O(n) insert/delete
- **Red-black tree** — O(log n) all ops, standard kernel `struct rb_root`
- **Radix tree / XArray** — O(log n), kernel-native, good for sparse files

**Recommendation: Start with array for Phase 2 (files have <1000 extents
typically). Migrate to rb-tree in Phase 3 if profiling shows bottleneck.
Premature optimization of extent lookup is the wrong fight — FTX journal
correctness is the hard problem.**

### 2.4 Directory Mutation

```
sys/advfs_linux/advfs_dir.c — extend with:
  advfs_create()    — allocate tag, allocate mcell, write BSR_XTNTS +
                      BMTR_FS_STAT, add directory entry
  advfs_mkdir()     — same as create + . and .. entries + nlink updates
  advfs_unlink()    — remove dir entry, decrement nlink, defer extent free
  advfs_rmdir()     — verify empty, remove dir entry, free mcell
  advfs_rename()    — atomic cross-directory rename (one FTX txn)
  advfs_link()      — add dir entry pointing to existing tag, increment nlink
  advfs_symlink()   — create tag, write target as file data, set S_IFLNK
  advfs_truncate()  — shrink: split extents, free SBM, update size (FTX)
                      grow: allocate extents or create holes (Transaction Reviewer R2)
  advfs_setattr()   — chmod/chown/utimes: update BMTR_FS_STAT under FTX

sys/advfs_linux/advfs_file.c:
  advfs_page_mkwrite() — iomap_page_mkwrite wrapper; ensures block
                         allocation before mmap write fault (Transaction Reviewer R2)

Tag directory operations (new lib/ module):
  lib/advfs/advfs_tagdir.c:
    advfs_tagdir_alloc()  — find free tag slot, mark in-use
    advfs_tagdir_free()   — increment seq, mark free
    advfs_tagdir_lookup() — tag.num → mcell_id (already used in fill_inode)
```

**DECISION CHECKPOINT DP-2.4: Directory Entry Format**

AdvFS directories are bitfiles containing variable-length entries. The format
(from `fs_dir.h`): `{tag_num, entry_size, name_count, name_bytes}`. No d_type
field in the original format.

For the Linux port, should we:
- (A) Keep the original format (no d_type in readdir, return DT_UNKNOWN) — Tru64 compatible
- (B) Add d_type to a reserved byte in the entry — breaks Tru64 compat
- (C) Derive d_type from tag lookup during readdir — extra I/O per entry

**Recommendation: (A) for Phase 2. d_type optimization is Phase 3 work.
Keep the original format byte-compatible. The performance impact of DT_UNKNOWN
is real but bounded (one extra stat per readdir entry), and correctness
matters more than ls -l speed at this stage.**

**Gate 2.4:** `touch /mnt/newfile`, `mkdir /mnt/newdir`, `rm /mnt/file`,
`mv /mnt/a /mnt/b` all work. `advfsdb verify` clean after each operation.

### 2.5 FTX Journal — Write-Ahead Logging

**DECISION CHECKPOINT DP-2.5: FTX Implementation Strategy**

This is the hardest component. The Tru64 FTX system has:
- 156 registered agent types (on-disk constants, can never be renumbered)
- 11-level transaction nesting
- 3-pass recovery (META_META, META, DATA)
- Operational redo/undo (not physical page images)
- Bounded log space (30-100 round-robin transaction slots)

**Option A: Full FTX port (faithful)**
- Implement all agent callbacks for the record types we use
- Port recovery passes from ftx_recovery.c
- Port log page format including safe-page protocol (LSN overwrite for torn page detection)
- Pro: Crash recovery from any state. Compatible with Tru64 journal images.
- Con: ~5000 lines of recovery code. 3-6 months of work.

**Option B: Simplified journal (jbd2-style)**
- Log physical before-images of modified metadata pages
- Recovery: replay logged pages to restore consistent state
- Ignore FTX nesting, agent callbacks, operational redo/undo
- Pro: ~1000 lines. 2-4 weeks. jbd2 is proven technology.
- Con: Larger log (full pages vs operation records). Not Tru64 compatible.
  Cannot recover partially-completed multi-step operations.

**Option C: Staged approach (B then A)**
- Phase 2: Implement Option B (physical journal). Get crash recovery working.
- Phase 3: Migrate to Option A (operational FTX). Required for clones and
  multi-volume where operational recovery is necessary.
- Pro: Working journal in weeks, not months. Correctness first, optimization second.
- Con: Phase 3 is a partial rewrite of the journal layer.

**Recommendation: Option C.** Ship Phase 2 with a working physical journal.
The operational FTX system is Phase 3 scope and needs its own design document.
This matches the reviewer feedback (Transaction Reviewer: "Phase 3 needs its own planning
round as thorough as Phase 1").

```
sys/advfs_linux/advfs_journal.c (new):
  Phase 2 (physical journal):
    advfs_journal_init()      — open/create log bitfile
    advfs_journal_start()     — begin transaction, reserve log space
    advfs_journal_log_page()  — write before-image of metadata page
    advfs_journal_commit()    — flush log, then allow metadata writeback
    advfs_journal_abort()     — discard transaction
    advfs_journal_replay()    — on dirty mount: replay logged pages

  Phase 3 (operational FTX — separate design doc):
    advfs_ftx_start()
    advfs_ftx_done_u()
    advfs_ftx_fail()
    advfs_ftx_register_agent()
    advfs_ftx_recovery() — 3-pass recovery with agent callbacks
```

**Gate 2.5:** Kill VM mid-write → remount → filesystem consistent.
`advfsdb verify` passes after crash recovery.

### 2.6 Sync and Fsync

```
sys/advfs_linux/advfs_super.c:
  advfs_sync_fs()  — flush all dirty metadata via journal commit,
                     then sync block device

sys/advfs_linux/advfs_file.c:
  advfs_fsync()    — flush file's dirty pages, flush journal to disk,
                     ensure file's metadata is persistent
```

**Gate 2.6:** `fsync` + power-fail → data persists. xfstests generic/321+ (fsync tests).

### 2.7 Phase 2 Gate

- xfstests `-g quick` + `generic/001-200`: zero FAILs
- `fsstress -d /mnt -n 10000 -p 4` for 60 seconds + `advfsdb verify` = clean
- dm-log-writes crash consistency test: replay partial writes at every
  point, verify filesystem integrity
- Zero KASAN/LOCKDEP/UBSAN reports
- Performance: within 2x of ext4 on sequential write, 3x on random write (Transaction Reviewer R2: 5x = broken)

---

## Phase 3: Operational FTX and Production Hardening

### 3.0 FTX Design Document

Before any Phase 3 code, produce `planning/kernel_impl/10_ftx_design.md`:

1. **Agent inventory:** Which of the 156 FTX agents do we implement?
   Minimum set for RW single-volume:
   - BMT agents (5-10): mcell alloc/free/update
   - Extent agents (16-22): extent add/remove
   - SBM agents (33, 36): bitmap alloc/free
   - Tag directory agents (40-42): tag alloc/free
   - FS agents (43-48): dir entry add/remove, stat update
   - Clone agent IDs (31-32, 68-69, 73-74): **reserved, not implemented**
   Total: ~25 active agents, each ~50-200 lines = ~2500-5000 lines

   **COW-extensibility requirement (Transaction Reviewer R2):** Each agent's redo/undo
   record format must include a version field and reserve space for
   clone-related fields (source fileset tag, COW allocation flag). Agents
   that modify extents or SBM must have a documented extension path for
   shared-extent refcounting. The clone COW agents from DP-4.2 must be
   included in the agent ID reservation table even if not implemented
   in Phase 3. This ensures Phase 4 clone work extends agents rather
   than redesigning them.

2. **Recovery pass mapping:** Which agents run in which pass?
   - META_META (3): RBMT updates (agent 75-78)
   - META (1): BMT, extent, SBM, tagdir
   - DATA (2): directory entries, BMTR_FS_STAT

3. **Log format:** Physical (before-image) vs operational (agent records)?
   If Phase 2 shipped physical journal, this is the migration plan.

4. **Nesting model:** Which operations nest? Maximum depth?
   file_create: tagdir_alloc → bmt_alloc → sbm_alloc → extent_add (4 levels)
   rename: unlink_src + link_dst under single root (2 sub-txns)

5. **Log-full prevention:** How many concurrent transactions? Slot count?
   What happens when log is full? (Block until space available.)

**DECISION CHECKPOINT DP-3.0:** Reviewers approve FTX design before coding.

### 3.1 Operational Redo/Undo Implementation

```
sys/advfs_linux/advfs_ftx.c (new, ~2000 lines):
  Transaction handle lifecycle:
    advfs_ftx_start(parent, &handle, domain)
    advfs_ftx_done(handle, agent_id, undo_rec, redo_rec)
    advfs_ftx_fail(handle)

  Agent registration (at module_init):
    advfs_ftx_register_agent(id, undo_fn, redo_fn, rootdone_fn)

  Page pinning (replacement for rbf_pinpg):
    advfs_ftx_pin_page(handle, bh)
    → logs before-image (or operation record) before modification
    → bh cannot be written back until txn commits

  Recovery entry point:
    advfs_ftx_recover(sb)
    → called from fill_super on dirty mount
    → backward scan for incomplete txns → undo
    → three forward passes → redo agents
```

### 3.2 Log Replay on Mount

```
sys/advfs_linux/advfs_log.c (new, ~800 lines):
  advfs_log_open()      — find log bitfile, validate header
  advfs_log_read_page() — read + safe-page restore (LSN overwrite protocol)
  advfs_log_scan()      — find last valid record (end of log)
  advfs_log_replay()    — invoke recovery passes

Safe-page protocol implementation:
  Each 8K log page has LSN overwritten into first word of each 512-byte sector.
  Original words saved in trailer. On read: restore originals from trailer.
  On write: overwrite with LSN. Detects torn pages (partial sector writes).
```

### 3.3 Dirty Mount Detection

```
advfs_fill_super():
  After reading domain attributes:
  if (domain_mattr.vd_state != ADVFS_VD_DISMOUNTED || ods_version >= 4):
    → dirty mount detected
    if (sb->s_flags & SB_RDONLY):
      pr_warn("advfs: dirty filesystem, mounting read-only")
      → skip replay, mount RO
    else:
      pr_info("advfs: replaying journal...")
      → advfs_ftx_recover(sb)
      → advfs_log_replay(sb)
      → if recovery fails: return -EUCLEAN, refuse mount
```

### 3.4 Phase 3 Gate

- Crash injection at every journal commit point (dm-log-writes)
- `fsstress` 300 seconds + kill -9 → remount → `advfsdb verify` = clean
- xfstests `generic/` crash tests (475, 482, log-writes group)
- Journal replay time < 5 seconds for a 512-page log
- Zero data loss for fsync'd files after crash

---

## Phase 4: Container and Production Integration (moved from Phase 5)

**REORDERING (Btrfs Reviewer): Containers before multi-volume.**

Containers need xattrs (SELinux labels), snapshots (overlay2), and quotas.
They don't need native multi-volume — LVM/dm handles that. Ship what the
stated goal requires first. Multi-volume moves to Phase 5.

**NEW CHECKPOINT: DP-4.2 — Clone/COW design (Transaction Reviewer, Btrfs Reviewer)**

Clone subsystem needs its own design document before any COW code. The
extent allocator, extent maps, and FTX agents must be COW-aware from
the start. Retrofitting COW caused years of Btrfs bugs. Topics:
- Who keeps original extents? (AdvFS: original keeps, clone gets copies)
- Refcounting for shared extents
- Page-granularity locking for concurrent writes + COW
- Clone deletion (walking all COW'd extents)
- Interaction with FTX transactions

See original Phase 5 content below for implementation details.

---

## Phase 5: Multi-Volume Domains (Native RAID) (moved from Phase 4)

### Architecture

AdvFS natively supports up to 256 volumes per domain. This is not a
kernel-level RAID — it's filesystem-level volume management with
extent-level data placement.

```
Domain
 ├── Volume 1 (/dev/sda1) — SBM, RBMT, BMT
 ├── Volume 2 (/dev/sdb1) — SBM, RBMT, BMT
 └── Volume 3 (/dev/sdc1) — SBM, RBMT, BMT
     Extents distributed across volumes by service class
     Single FTX log (on designated log volume)
     Single tag directory (per fileset, any volume)
```

### Implementation

**DECISION CHECKPOINT DP-4.0: Volume Management Interface**

How does the user specify multiple volumes?

**Option A: mount option**
```bash
mount -t advfs -o volumes=/dev/sda1:/dev/sdb1:/dev/sdc1 none /mnt
```

**Option B: domain config file (Tru64-style)**
```bash
advfs domain create mydomain /dev/sda1 /dev/sdb1
mount -t advfs mydomain /mnt
```

**Option C: control device (Btrfs-style)**
```bash
mount -t advfs /dev/sda1 /mnt   # first volume is "control"
# other volumes discovered from domain metadata on sda1
```

**Recommendation: Option C.** The domain root block on volume 1 lists all
member volumes. `fill_super` reads the member table, opens additional block
devices, and builds the multi-volume domain in memory. This matches user
expectations from Btrfs/ZFS.

```
sys/advfs_linux/advfs_domain.c (new):
  advfs_domain_init()        — read domain root, discover volumes
  advfs_domain_add_volume()  — open additional block device
  advfs_domain_io()          — route I/O to correct volume by vdIndex

Extend advfs_io_ops_t (per XFS Reviewer S3: do NOT change read/write signature):
  Current: io->read(ctx, byte_offset, buf, len)  — single device
  Phase 5: ctx becomes volume-aware (advfs_domain_ctx wraps per-volume
    contexts). Callers set current_vd before I/O. Signature unchanged.
  Alternative: add io->set_volume(ctx, vdIndex) callback.
  lib/advfs/ callers are NOT modified — volume routing is inside the ctx.
```

### Online Volume Operations

```
sys/advfs_linux/advfs_ioctl.c (new):
  ADVFS_IOC_ADD_VOLUME    — hot-add a volume to running domain
  ADVFS_IOC_REMOVE_VOLUME — migrate data off, then remove
  ADVFS_IOC_BALANCE       — rebalance extents across volumes
  ADVFS_IOC_VOL_INFO      — query per-volume stats
```

**Gate 4.0:** Domain with 3 volumes. Files distributed across volumes.
Remove volume 2 → data migrated to 1 and 3. Add volume 4 → new allocations
use it. `advfsdb verify` clean after each operation.

---

## Phase 5: Container and Production Integration

### 5.1 Overlay Filesystem Support

Containers (Docker, Kubernetes) use overlayfs on the backing filesystem.
Requires `s_export_ops` (encode_fh/fh_to_dentry) — already implemented
in Phase 1. Additional requirements:

- **Stable inode numbers** across mount/umount (tag.num is stable)
- **d_type support in readdir** (optimization, not required)
- **xattr support** for SELinux/AppArmor labels (new)

```
sys/advfs_linux/advfs_xattr.c (new):
  advfs_xattr_get() / advfs_xattr_set()
  Store xattrs as additional mcell records (new type BMTR_FS_XATTR)
  Or as a separate xattr bitfile (like ext4 xattr blocks)
```

**DECISION CHECKPOINT DP-5.1:** xattr storage: inline in mcell vs separate
xattr bitfile. Inline is faster for small xattrs (SELinux labels are ~30
bytes). Separate bitfile needed for large xattrs (user.* namespace).

### 5.2 Fileset Clones (Snapshots)

AdvFS filesets support 1:1 clones with copy-on-write:

```
sys/advfs_linux/advfs_clone.c (new):
  advfs_clone_fileset()  — create COW snapshot of fileset
  advfs_clone_cow()      — on write: copy original page to clone, then modify

ioctl interface:
  ADVFS_IOC_CLONE_CREATE  — snapshot current fileset
  ADVFS_IOC_CLONE_DELETE  — remove clone
  ADVFS_IOC_CLONE_LIST    — list clones

Mount interface:
  mount -t advfs -o fileset=snap1 /dev/sda1 /mnt/snapshot
```

Clone semantics: clone shares all extents with original at creation time.
First write to any page in original triggers COW (copy page to clone's
private extent, then modify original in place). Clone is independently
mountable, independently deletable.

### 5.3 Quota Support

```
sys/advfs_linux/advfs_quota.c (new):
  Implement Linux generic quota interface (dquot_*)
  Store quota data in reserved bitfile (BFM_QUOTA_U, BFM_QUOTA_G)
```

### 5.4 POSIX ACLs

```
sys/advfs_linux/advfs_acl.c (new):
  Store ACLs as xattr records (system.posix_acl_access, system.posix_acl_default)
  Integrate with VFS ACL framework
```

**Gate 5.x:** Docker overlay2 storage driver works on AdvFS. Container
create/start/stop/delete cycle. Kubernetes pod lifecycle with persistent
volumes.

---

## Phase 6: Performance and Benchmarks (Stage 12)

### 6.1 Benchmark Suite

```
Sequential read:   fio --rw=read --bs=128k --size=1G
Sequential write:  fio --rw=write --bs=128k --size=1G
Random read:       fio --rw=randread --bs=4k --size=1G
Random write:      fio --rw=randwrite --bs=4k --size=1G
Metadata:          create/delete 100K files, stat 100K files
Mixed workload:    fio --rw=randrw --rwmixread=70 --bs=4k
OLTP simulation:   sysbench fileio --file-test-mode=rndrw
```

Compare against: ext4, XFS, Btrfs on same hardware.

### 6.2 Performance Targets

| Workload | Target vs ext4 | Notes |
|----------|---------------|-------|
| Sequential read | 0.9x-1.0x | block_read_full_folio, should be close |
| Sequential write | 0.7x-0.9x | FTX overhead on metadata |
| Random 4K read | 0.8x-0.9x | Extent lookup via cached array |
| Random 4K write | 0.7x-0.9x | FTX + SBM update per write; <0.7x = investigate (Transaction Reviewer R2) |
| Metadata ops | 0.7x-0.9x | FTX transaction per create/delete; <0.7x = investigate (Transaction Reviewer R2) |
| Large dir listing | 0.7x-0.9x | Linear dir scan (no htree) |

### 6.3 Optimization Roadmap

After benchmarks identify bottlenecks:

1. ~~iomap migration~~ **(done in Phase 2 — DP-2.0 decided iomap from day one)**
2. **Extent tree** — replace flat array with rb-tree for files with >1000 extents
3. **Directory indexing** — B-tree directory index (BMTR_FS_DIR_INDEX_FILE, agent 151)
4. **Readahead for mcell chains** — `sb_breadahead` during BMT walks
5. **Per-CPU SBM caching** — reduce alloc_lock contention
6. **Large folio support** — via iomap, reduces TLB pressure

---

## Phase 7: NetBSD Backport (Stage 10)

### Strategy

The `lib/advfs/` shared library is the bridge. All on-disk format parsing,
validation, extent resolution, directory scanning, and tag directory lookup
works identically on NetBSD. Only the VFS glue changes.

```
Linux                           NetBSD
─────                           ──────
sys/advfs_linux/advfs_super.c   sys/advfs/advfs_vfsops.c
  fs_context API                  vfs_mount/vfs_unmount
  iget5_locked                    vcache_get
  block_read_full_folio           bread/bwrite
  kill_block_super                vfs_destroy

sys/advfs_linux/advfs_inode.c   sys/advfs/advfs_vnops.c
  struct inode                    struct vnode + bfNode
  i_op / i_fop                    vnodeops table
  ADVFS_I(inode)                  VTOA(vp)

sys/advfs_linux/advfs_dir.c     sys/advfs/advfs_lookup.c
  iterate_shared                  VOP_READDIR
  d_splice_alias                  cache_enter

Shared (identical):
  lib/advfs/*                     lib/advfs/* (same code)
  include/advfs/*                 include/advfs/* (same headers)
```

**Estimated effort:** ~1500 lines of NetBSD VFS glue (vs 1349 lines for Linux).
The OG port in `sys/advfs/CLAUDE.md` already documents the NetBSD VFS
adaptations (vrecycle vs vgone, vcache_get vs getnewvnode, etc.).

---

## Decision Checkpoint Summary

**Updated post-review v2. Added DP-2.L and DP-4.2. Reordered to reflect phase swap.**

| Checkpoint | Phase | Decision | Status | When |
|-----------|-------|----------|--------|------|
| DP-1 | 1 | BMTR_FS_STAT layout + Tru64 divergence documented | Pending | Before Phase 1 gate |
| **DP-2.L** | 2 | **Locking hierarchy for all Phase 2 operations** (NEW, Concurrency Engineer) | Not started | Before DP-2.0 |
| DP-2.0 | 2 | ~~buffer_head vs iomap~~ **DECIDED: iomap for data writes** (6/6 reviewers) | **Decided** | Before Phase 2 code |
| DP-2.2 | 2 | SBM allocator: ~~flat list vs~~ **rb-tree** (unanimous) + lazy init (Transaction Reviewer) | **Decided** | Before alloc code |
| DP-2.3 | 2 | Extent map: array first, rb-tree trigger at >500 extents (Btrfs Reviewer) | **Decided** | Before write path |
| DP-2.4 | 2 | Directory entry format: preserve Tru64, no d_type (unanimous) | **Decided** | Before dir mutation |
| DP-2.5 | 2 | Journal: **physical first, operational second** (6/6 reviewers) | **Decided** | Before journal code |
| DP-3.0 | 3 | FTX agent inventory and recovery pass mapping | Not started | Before Phase 3 code |
| **DP-4.2** | 4 | **Clone/COW design** (NEW, Transaction Reviewer + Btrfs Reviewer: needs own design doc) | Not started | Before clone code |
| DP-4.3 | 4 | xattr storage: inline mcell + separate bitfile for large (Btrfs Reviewer) | **Decided** | Before xattr code |
| DP-5.0 | 5 | Multi-volume mount interface: auto-discover from vol 1 (unanimous) | **Decided** | Before domain code |

**Resolved decisions:** DP-2.0, DP-2.2, DP-2.3, DP-2.4, DP-2.5, DP-4.3, DP-5.0 (7 of 11)
**Pending:** DP-1, DP-2.L, DP-3.0, DP-4.2 (4 of 11)

Each checkpoint pauses implementation for architectural review. No code is
written past a checkpoint until reviewers approve.

### Missing Production Requirements (identified by reviewers)

| Requirement | Phase | Identified by |
|-------------|-------|--------------|
| FITRIM/discard for SSD/thin-provisioned | 2 | Iomap Reviewer, XFS Reviewer |
| errors=continue\|remount-ro\|panic mount option | 2 | Transaction Reviewer |
| RENAME_EXCHANGE / RENAME_WHITEOUT (overlay2) | 2.4 | Ext4 Reviewer |
| fallocate (space preallocation) | 2 | Ext4 Reviewer |
| SEEK_HOLE / SEEK_DATA (free with iomap) | 2 | XFS Reviewer |
| fsck tool updates per phase | 2+ | Btrfs Reviewer |
| Online fsck/scrub | 4+ | Transaction Reviewer, XFS Reviewer |
| Defragmentation | 5+ | Transaction Reviewer |
| I/O error handling policy document | 2 | Transaction Reviewer, Btrfs Reviewer |
| Journal migration path (physical → operational) | 3 | Ext4 Reviewer |
| SBM lazy-build at mount (don't scan full bitmap) | 2 | Transaction Reviewer, Ext4 Reviewer |

---

## Timeline Estimate (Engineering Effort)

**Updated post-review. Original estimate was 8-12 months. All six reviewers
flagged this as significantly optimistic. Revised based on reviewer consensus.**

| Phase | Scope | Original | Revised (post-review) | Prerequisite |
|-------|-------|----------|----------------------|-------------|
| 1 | Read-only mount | 2 weeks | ~1 week remaining | — |
| 2.1-2.3 | iomap writes + alloc + journal | 4-6 weeks | 8-12 weeks | Phase 1 gate + DP-2.L + DP-2.0 |
| 2.4-2.7 | Dir mutation + sync + gate | 4-6 weeks | 6-10 weeks | DP-2.5 approved |
| 3a | FTX agent framework | 4 weeks | 6-8 weeks | DP-3.0 approved |
| 3b | Recovery passes | 4 weeks | 8-10 weeks | 3a working |
| 3c | Nested transactions + stress | 4 weeks | 6-8 weeks | 3b working |
| 4 | Containers (xattr, clones, quotas) | 6-8 weeks | 8-12 weeks | Phase 3 gate + DP-4.2 |
| 5 | Multi-volume domains | 4-6 weeks | 6-8 weeks | Phase 4 gate |
| 6 | Benchmarks + optimization | 2-4 weeks | 3-4 weeks | Phase 5 gate |
| 7 | NetBSD backport | 3-4 weeks | 4-6 weeks | Phase 2+ stable |

**Total: 14-20 months** with AI-assisted development.

Btrfs Reviewer: "Filesystem development has a brutal ratio of 'works on happy path' to
'handles every edge case.'" Ext4 Reviewer: "Phase 3 is 5-8 months, not 2-3."
Transaction Reviewer: "Timeline optimistic by ~40%."

The revised timeline accounts for:
- Journal integration complexity (reordered before dir mutation)
- FTX split into 3 sub-phases (framework → recovery → nesting)
- Clone COW design complexity (Btrfs Reviewer: "architecturally as complex as the journal")
- fsck tool updates per phase (Btrfs Reviewer: "don't ship a writable FS with read-only fsck")

---

## Risk Register (Production)

| Risk | Impact | Mitigation |
|------|--------|------------|
| FTX complexity exceeds estimate | Phase 3 delayed 2-3x | Option C (physical journal first) de-risks |
| On-disk format incompatibility with Tru64 images | Can't validate against reference | Byte-level struct verification at each DP |
| SBM allocator doesn't scale to large volumes | Slow allocation on >1TB volumes | rb-tree index (DP-2.2) scales to millions of free runs |
| Lock contention on single alloc_lock | Write throughput limited | Phase 4 adds per-volume allocators |
| iomap write path has subtle VFS contract issues | Phase 2 regression | Extensive xfstests; keep read path on buffer_head as known-good baseline |
| Container workload reveals VFS contract violations | Overlay2 failures | s_export_ops from Phase 1; xattr in Phase 5 |
| Kernel API changes between 6.12 and future kernels | Module doesn't compile | Pin to LTS kernel; test on each new release |
| Clone COW correctness under concurrent access | Data corruption in snapshots | Extensive fsstress + clone + concurrent-write testing |
