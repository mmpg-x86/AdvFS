# DP-4.0: Multi-Volume Domain Design Document

**Status:** Revised — 11 review fixes applied (R1-R11)
**Authors:** Claude, Tester
**Prerequisite:** Phase 3 complete (FTX engine, recovery, multi-extent)
**Scope:** Volumes 1-256 per domain, extent-level data placement, online add/remove

---

## 1. Executive Summary

AdvFS domains span up to 256 volumes with filesystem-level volume management.
Unlike LVM or mdraid, data placement is at extent granularity: each extent
record carries a `vdIndex` identifying its volume. The allocator distributes
new extents across volumes by free-space or service class (SSD vs HDD). A
single FTX operational log on a designated volume provides crash recovery
across all volumes atomically. Online volume add, remove, and balance are
first-class operations. This is the architecture that made AdvFS unique on
Tru64 and is the primary differentiator for the NVMe production target.

---

## 2. Architecture Overview

```
mount -t advfs /dev/nvme0n1p1 /mnt     <-- control volume (vdIndex=1)

Domain (in memory)
 +-- struct advfs_volume vols[ADVFS_MAX_VDI]  /* 256, preallocated (R8) */
 |    +-- vols[0]: /dev/nvme0n1p1  vdIndex=1  SBM, RBMT, BMT, FTX log
 |    +-- vols[1]: /dev/nvme1n1p1  vdIndex=2  SBM, RBMT, BMT
 |    +-- vols[2]: /dev/nvme2n1p1  vdIndex=3  SBM, RBMT, BMT
 |
 +-- Domain root (on vol 1): member table with UUID of each volume
 +-- Tag directory (on vol 1, designated)
 +-- FTX log (on vol 1, designated log volume)
 |
 +-- Allocation: new extents -> volume with most free space
     (or by service class: "fast" NVMe vs "bulk" SATA)
```

**I/O routing (data path):**
```
advfs_iomap_begin(inode, pos)
  -> kern_extent lookup: { bfPage=0, vdBlk=500, vdIndex=2 }
  -> vol = advfs_extent_volume(sbi, 2)  -- returns &vols[1] (bounds-checked)
  -> iomap->bdev = vol->bdev
  -> iomap->addr = (u64)500 * ADVFS_PGSZ
  -> iomap returns, VFS does I/O to the correct device
```

**I/O routing (metadata path):**
```
advfs_bmt_read_page(vols[vd-1].io, bmt_blk + pg, buf)
  -> routes to per-volume io.read via volume's io_ops
```

---

## 3. Volume Management Interface (DP-4.0)

**Decision: Btrfs-style control device (Option C from roadmap).**

**Mount:**
```bash
mount -t advfs /dev/nvme0n1p1 /mnt
```

The user mounts ONE device. `fill_super` discovers and opens additional
volumes automatically from the domain root's member table. No device list
on the command line (unlike Btrfs `device=/dev/sdb`). The domain root is
the single source of truth for membership.

**Discovery challenges and recommendations:**

| Challenge | Recommendation |
|-----------|---------------|
| Volume missing at mount | **Fail mount** (Phase 4.1). Degraded mode in Phase 4+. Partial domains risk silent data loss. |
| Volume appears later | Not supported in Phase 4. Hot-add via ioctl only. |
| UUID mismatch | Verify `domain_id` + `vdMntId` match. Reject on mismatch with `-EUCLEAN`. |
| UUID collision across domains | `domain_uuid` (128-bit) makes collision astronomically unlikely. |

**Device discovery mechanism:**

Scan `/sys/block/` or use `bdev_file_open_by_path` with paths from a
mount option. Phase 4.1 requires explicit paths via mount option:

```bash
mount -t advfs -o volumes=/dev/nvme1n1p1:/dev/nvme2n1p1 /dev/nvme0n1p1 /mnt
```

Phase 4.2 adds automatic discovery via domain UUID scanning (like Btrfs
`btrfs device scan`).

---

## 4. Per-Volume Data Structures

```c
/* Volume states (DP-4.0-R6/R7): */
enum advfs_vd_state {
    ADVFS_VD_UNUSED   = 0,  /* slot empty (removed or never populated) */
    ADVFS_VD_MOUNTED  = 1,  /* normal operation */
    ADVFS_VD_MISSING  = 2,  /* not found at mount (Phase 4+ degraded) */
    ADVFS_VD_DRAINING = 3,  /* migration in progress, no new allocs (R7) */
    ADVFS_VD_REMOVING = 4,  /* removal in progress, drain complete */
};

struct advfs_volume {
    uint32_t            vd_index;       /* 1-based, matches on-disk */
    uint32_t            state;          /* enum advfs_vd_state */

    /* Block device. S1 fix (Iomap Reviewer): control volume sets
     * bdev = sb->s_bdev (NOT NULL). All volumes have a valid bdev
     * so I/O routing never needs a special case for vdIndex=1.
     * Q5 fix (XFS Reviewer): kernel 6.12 uses bdev_file_open_by_path. */
    struct file *bdev_file;             /* NULL for control vol (VFS owns it) */
    struct block_device *bdev;          /* always valid — sb->s_bdev for vol 1 */

    /* Per-volume I/O context */
    advfs_io_ops_t      io;
    struct advfs_kern_ctx kern_ctx;

    /* Per-volume SBM allocator */
    struct mutex        sbm_lock;       /* lock level 5 (same as current) */
    struct rb_root      sbm_tree;
    uint32_t            sbm_blk;        /* SBM start (ADVFS page units) */
    uint32_t            sbm_pg_count;
    uint32_t            stg_cluster;
    uint32_t            total_clusters;
    atomic_t            free_clusters;  /* R6: atomic for lockless allocator read */

    /* Per-volume BMT */
    uint32_t            bmt_blk;        /* BMT start (ADVFS page units) */
    uint32_t            bmt_pg_count;
    struct mutex        bmt_alloc_lock; /* lock level 5 */

    /* Per-volume RBMT */
    uint32_t            rbmt_blk;       /* always MSFS_RESERVED_BLKS (32) */
};
```

**Updated `advfs_sb_info`:**

```c
struct advfs_sb_info {
    /* Domain-level (shared across volumes) */
    advfs_tag_t         root_tag;
    uint32_t            ods_version;
    advfs_uuid_t        domain_uuid;

    /* Volume table (DP-4.0-R8: preallocated, not krealloc'd)
     * Fixed-size array indexed by vdIndex-1. 256 entries = ~25 KiB.
     * Eliminates use-after-free from krealloc during online volume add
     * while iomap readers hold pointers into the array.
     * Unused slots have state == ADVFS_VD_UNUSED.
     * Concurrency Engineer: "preallocate, don't RCU" for small fixed-max arrays. */
    uint32_t            vd_count;       /* active (MOUNTED) volumes */
    uint32_t            max_vd_index;   /* highest valid vdIndex (R9: sparse) */
    struct advfs_volume vols[ADVFS_MAX_VDI]; /* ADVFS_MAX_VDI = 256 */

    /* Designated volumes */
    uint32_t            log_vd;         /* vdIndex of FTX log volume */
    uint32_t            tagdir_vd;      /* vdIndex of tag directory volume */

    /* Domain-level locks */
    struct mutex        domain_lock;    /* protects volume table changes */

    /* Tag directory (on designated volume) */
    uint32_t            tagdir_blk;
    struct mutex        tagdir_lock;

    /* FTX engine (domain-level) */
    struct advfs_ftx_state ftx;
    struct advfs_journal journal;       /* log on designated volume */

    /* Scratch buffer (domain-level, for fill_inode BMT reads) */
    struct mutex        scratch_lock;
    advfs_bmt_page_t   *scratch_buf;

    /* Statistics */
    atomic64_t          stat_kern_reads;
    atomic64_t          stat_io_errors;
};
```

**Volume accessor (single entry point, DP-4.0-R5):**

~~`ADVFS_VD` macro removed~~ — it had no bounds check and produced
out-of-bounds access for `vdIndex=0` (→ `vols[-1]`). Use
`advfs_extent_volume()` everywhere. One accessor, one validation point.
The branch predictor eliminates the cost of the bounds check.

```c
/* S2 fix (Btrfs Reviewer): corrupt vdIndex=0 in extent → NULL deref.
 * R5 fix: ADVFS_VD macro removed. This is the ONLY way to index vols[].
 * Returns NULL for invalid vdIndex; callers MUST check:
 *   vol = advfs_extent_volume(sbi, vd_index);
 *   if (!vol) return -EUCLEAN;
 */
static inline struct advfs_volume *
advfs_extent_volume(struct advfs_sb_info *sbi, uint32_t vd_index)
{
    if (vd_index == 0 || vd_index > sbi->max_vd_index)
        return NULL;
    if (sbi->vols[vd_index - 1].state == ADVFS_VD_UNUSED)
        return NULL;
    return &sbi->vols[vd_index - 1];
}
```

**Sparse vdIndex after volume removal (DP-4.0-R9):**

Tru64 did NOT renumber vdIndex values when a volume was removed. If a
3-volume domain has volumes {1, 2, 3} and volume 2 is removed, the
remaining volumes are {1, 3} with `max_vd_index = 3`. The `vols[]`
array is indexed by `vdIndex - 1`, so `vols[1]` has `state =
ADVFS_VD_UNUSED` (a "hole").

Key design rules:
- `max_vd_index` (from on-disk `advfs_domain_attr_t.maxVds`) is the
  bounds check limit, NOT `vd_count`
- `vd_count` tracks only active (MOUNTED) volumes, used for "all
  volumes full?" checks and statistics
- `advfs_extent_volume()` returns NULL for UNUSED slots — callers
  MUST check (returns `-EUCLEAN` for corrupt on-disk vdIndex)
- New volume add can reuse a UNUSED slot (vdIndex 2 in the example
  above), keeping the array dense over time

**In-memory extent record (DP-4.0-R2):**

The on-disk `advfs_extent_t` is `{bfPage, vdBlk}` (8 bytes). The `vdIndex`
comes from the mcell chain segment header, not individual extent records.
For I/O routing, we need the `vdIndex` available per-extent in memory.

```c
/*
 * In-memory extent with volume index.
 * On-disk, vdIndex lives in the mcell chain (BSR_XTNTS chainVdIndex / BSR_SHADOW_XTNTS).
 * During fill_inode mcell chain walk, we flatten this into per-extent records.
 *
 * 12 bytes per extent (vs 8 on-disk). For a file with 1000 extents,
 * this costs 4 KiB extra — acceptable for eliminating the separate vdIndex lookup.
 */
typedef struct {
    uint32_t    bfPage;     /* starting file-relative page */
    uint32_t    vdBlk;      /* starting volume-relative block */
    uint32_t    vdIndex;    /* 1-based volume index (from mcell chain segment) */
} advfs_kern_extent_t;

/*
 * Populated during fill_inode:
 *   for each mcell in chain:
 *     cur_vd = mcell->chainVdIndex  (or primary mcell vdIndex for first)
 *     for each extent in mcell's BSR_XTNTS:
 *       kern_xt[i] = { .bfPage = xt->bfPage, .vdBlk = xt->vdBlk, .vdIndex = cur_vd }
 *
 * Stored in advfs_inode_info:
 *   advfs_kern_extent_t  *xt;       /* replaces advfs_extent_t *xt */
 *   uint32_t              xt_count;
 */
```

This eliminates the nonexistent `advfs_extent_vd_lookup()` function. Volume
index is now a direct field read: `ii->xt[i].vdIndex`.

---

## 5. I/O Routing

**Decision: Option D (extent vdIndex routes to per-volume bdev).**

Data I/O uses the extent record's `vdIndex` to select the volume's block
device. Metadata I/O uses per-volume `io_ops` selected by the caller.
The `advfs_io_ops_t` read/write signature is UNCHANGED.

**Data path (iomap_begin):**
```c
static int advfs_iomap_begin(struct inode *inode, ...)
{
    /* Extent lookup returns kern_extent with embedded vdIndex */
    advfs_kern_extent_t *kxt = advfs_kern_extent_lookup(ii->xt, ii->xt_count, fob);

    struct advfs_volume *vol = advfs_extent_volume(sbi, kxt->vdIndex);
    if (!vol)
        return -EUCLEAN;            /* corrupt vdIndex on disk */

    iomap->bdev = vol->bdev;            /* route to correct device */
    iomap->addr = (u64)kxt->vdBlk * ADVFS_PGSZ;
}
```

**Metadata path (BMT reads):**
```c
/* fill_inode reads BMT from the volume where the mcell lives */
struct advfs_volume *vol = advfs_extent_volume(sbi, ii->primary_vd);
if (!vol)
    return -EUCLEAN;
err = advfs_bmt_read_page(&vol->io, vol->bmt_blk + mcid.page, buf);
```

**FTX pin page — multi-volume routing (DP-4.0-R3):**

The Phase 3 `advfs_ftx_pin_page` uses `sb_bread(sb, blk)` which routes
all I/O through `sb->s_bdev` (the control volume). Multi-volume metadata
on volumes 2+ will silently read from the wrong device.

```c
/*
 * Phase 3 (single-volume, BROKEN for multi-volume):
 *   bh = sb_bread(sb, blk);          // always reads from sb->s_bdev
 *
 * Phase 4 fix: accept explicit bdev for multi-volume routing:
 */
struct buffer_head *
advfs_ftx_pin_page(struct advfs_ftx *ftx, struct block_device *bdev,
    sector_t blk, size_t size)
{
    struct buffer_head *bh = __bread(bdev, blk, size);
    if (!bh)
        return ERR_PTR(-EIO);
    /* ... pin logic unchanged ... */
    return bh;
}

/* Callers resolve bdev from volume before pinning: */
struct advfs_volume *vol = advfs_extent_volume(sbi, vd_index);
if (!vol)
    return -EUCLEAN;
bh = advfs_ftx_pin_page(&ftx, vol->bdev, sbm_blk, ADVFS_PGSZ);
```

Same fix applies to `advfs_kern_ctx`: the `kern_read`/`kern_write`
callbacks must accept or resolve `bdev` per-volume rather than
assuming `sb->s_bdev`. The `advfs_kern_ctx` already carries a
`struct super_block *sb`; add `struct block_device *bdev` alongside
it, set per-volume during `advfs_volume` initialization.

**Rationale:** The on-disk extent format already carries `vdIndex` in the
BSR_XTNTS `chainVdIndex` field and in the primary mcell. Option D is the
natural mapping — no API changes to `advfs_io_ops_t` (the `io_ops` are
per-volume and already route through the correct volume's `kern_ctx`).

---

## 6. Volume Discovery at Mount Time

```
advfs_fill_super(sb, fc):
  1. sb_set_blocksize(sb, ADVFS_PGSZ or PAGE_SIZE)
  2. Read domain root from sb->s_bdev (control volume)
  3. vd_count = dr->vd_count; max_vd_index = dr->maxVds
  4. vols[] is embedded in sbi (preallocated, R8). Init vols[0] from sb->s_bdev
  5. Parse mount option "volumes=" for additional device paths
  6. For each additional volume (vdIndex 2..max_vd_index):
     a. bdev_file = bdev_file_open_by_path(path, BLK_OPEN_READ|BLK_OPEN_WRITE,
                                           sb->s_type, NULL)
        vol->bdev_file = bdev_file
        vol->bdev = file_bdev(bdev_file)
     b. Read fake-superblock from the device (via __bread(vol->bdev, ...))
     c. Verify domain_uuid matches control volume
     d. Read RBMT -> discover SBM, BMT for this volume
     e. advfs_sbm_init for this volume's SBM
  7. If any volume missing -> -EINVAL (Phase 4.1: no degraded)
  8. Init FTX engine (domain-level)
  9. Register agents
  10. advfs_log_init (on designated log volume)
  11. advfs_recovery (if dirty)
  12. Look up root inode, d_make_root
```

**Error handling:**
- Step 6a fails: `advfs_err("volume %u: device %s not found")`, fail mount
- Step 6c fails: `advfs_err("volume %u: domain UUID mismatch")`, close device, fail
- Step 6d fails: `advfs_err("volume %u: RBMT read failed")`, close, fail
- Step 6e fails: `advfs_err("volume %u: SBM init failed")`, close, fail

**Unmount (`advfs_kill_sb`):**
```
  1. advfs_ftx_destroy
  2. advfs_log_shutdown (on log volume)
  3. For each additional volume (vdIndex 2..max_vd_index):
     a. advfs_sbm_destroy
     b. fput(vol->bdev_file)            /* kernel 6.12: fput releases bdev */
  4. kill_block_super (releases control volume's bdev)
  5. kfree(sbi)                         /* vols[] is embedded, no separate kfree */
```

---

## 7. Allocation Policy

**Phase 4.1: Most-free-space (default).**

```c
/*
 * Pick the volume with the most free space for a new extent allocation.
 *
 * R6 fix: free_clusters is atomic_t. The racy read is intentional —
 * exact accuracy is not needed for allocation balancing, and avoiding
 * a lock on every allocation is critical for multi-volume throughput.
 * KCSAN annotation: data_race(atomic_read(...)) is benign.
 *
 * R6 fix: skip volumes not in MOUNTED state (draining, removing, missing).
 * R6 fix: return ERR_PTR(-ENOSPC) when all volumes are full.
 */
static struct advfs_volume *
advfs_alloc_pick_volume(struct advfs_sb_info *sbi)
{
    uint32_t i;
    int32_t best = -1;
    uint32_t best_free = 0;

    for (i = 0; i < sbi->max_vd_index; i++) {
        struct advfs_volume *v = &sbi->vols[i];
        uint32_t fc;

        if (v->state != ADVFS_VD_MOUNTED)
            continue;

        fc = atomic_read(&v->free_clusters);
        if (fc > best_free) {
            best_free = fc;
            best = i;
        }
    }
    if (best < 0 || best_free == 0)
        return ERR_PTR(-ENOSPC);
    return &sbi->vols[best];
}
```

Simple, balanced, no configuration. Each new extent goes to the mounted
volume with the most free space. This naturally load-balances across
volumes. The `atomic_read` is a deliberate racy read — documented as
intentional for KCSAN.

**Phase 4.2: Service class matching.**

Each volume has `serviceClass` from `advfs_vol_attr_t`. Files can request
a class via xattr (`advfs.service_class=fast`). Allocator prefers volumes
matching the requested class, falls back to most-free-space if no match.

This is a unique AdvFS feature — SSD tiering at the filesystem level.

---

## 8. Per-Volume SBM and Locking

**Updated lock hierarchy (DP-4.L):**

```
Level  Lock                            Type      Protects
-----  -----                           ------    --------
  1    sb->s_umount                    rwsem     mount/umount
  1.5  sbi->domain_lock               mutex     volume table changes (R11)
  2    inode->i_rwsem                  rwsem     file data, dir entries
  3    sbi->ftx.ftx_lock               mutex     txn slot alloc (brief)
  4    sbi->journal.log_lock           mutex     log page writes
  5a   sbi->vols[N].sbm_lock          mutex     per-volume SBM
  5b   sbi->vols[N].bmt_alloc_lock    mutex     per-volume BMT free list
  6    sbi->tagdir_lock                mutex     tag directory
  7    sbi->scratch_lock               mutex     BMT scratch buffer
  8    folio lock                      bit lock  page cache
  9    buffer_head lock                spinlock  block I/O
```

**`domain_lock` usage (DP-4.0-R11):**
- Held during: mount volume discovery, `ADVFS_IOC_ADD_VOLUME`,
  `ADVFS_IOC_REMOVE_VOLUME` (state transitions only)
- **Never held on the data path.** I/O routing reads `vols[]` without
  locking because the array is preallocated (R8) and volume state
  transitions are atomic word writes visible to concurrent readers.
- Nesting: always acquired AFTER `s_umount` (level 1), BEFORE any
  per-inode or per-volume lock. This is the same pattern as Btrfs
  `fs_info->chunk_mutex`.

**Rule: never hold two sbm_locks simultaneously.** Allocate on one volume
at a time. The two-phase pattern (rb-tree under sbm_lock, FTX commit after
release) applies per-volume identically to Phase 3.

**Exception: volume migration** (remove volume) needs source sbm_lock to
read extents and dest sbm_lock to allocate. Solution: release source lock
between read and dest alloc (copy extent data to temp buffer first).

**Migration TOCTOU protection (DP-4.0-R7):**

The "release source lock, copy data, acquire dest lock" pattern has a
race: between releasing the source sbm_lock and committing the FTX that
updates the mcell chain, the allocator could hand out the source blocks
to another file. Protection:

```
advfs_migrate_volume(sbi, src_vd):
  1. mutex_lock(&sbi->domain_lock)
  2. sbi->vols[src_vd - 1].state = ADVFS_VD_DRAINING
     — advfs_alloc_pick_volume() now skips this volume (R6)
  3. mutex_unlock(&sbi->domain_lock)
  4. For each file with extents on src_vd:
     a. Allocate destination extent on another volume
     b. Copy data (source blocks are still valid — DRAINING prevents
        reallocation but does NOT free blocks yet)
     c. FTX: atomically update mcell chain + free source SBM bits
  5. When all extents migrated:
     mutex_lock(&sbi->domain_lock)
     sbi->vols[src_vd - 1].state = ADVFS_VD_REMOVING
     mutex_unlock(&sbi->domain_lock)
  6. Remove volume from domain root (FTX-protected)
  7. sbi->vols[src_vd - 1].state = ADVFS_VD_UNUSED
```

Key invariant: while `state == ADVFS_VD_DRAINING`, the allocator will
not allocate new blocks on this volume, but existing blocks remain
readable. SBM frees happen atomically inside the per-extent FTX in
step 4c, so there is no window where freed blocks could be reallocated
on the draining volume.

---

## 9. FTX Log on Multi-Volume

**Decision: single log on designated volume (Tru64 model).**

All transactions across all volumes flow through one FTX log on
`sbi->vols[sbi->log_vd - 1]`. The log volume is recorded in the domain
root (typically volume 1).

**Single point of failure:** If the log volume dies, the domain cannot
recover. This is the Tru64 model. Mitigations:

1. **Phase 4.1:** No mitigation. Log volume loss = domain loss. Document.
2. **Phase 4+:** Log mirroring. Write log records to 2 volumes
   simultaneously. Recovery reads whichever mirror is valid.
3. **Phase 5:** Tru64 mirrored the log by default. We should too.

**Cross-volume atomicity:** A single `ftx_done` commits records from
operations on multiple volumes. The WAL guarantee ensures all metadata
pages (on any volume) reach disk only after the log (on the log volume)
is flushed. Cross-device ordering requires an explicit protocol because
`mark_buffer_dirty` provides no ordering guarantee across block devices —
metadata on volume 2 can reach disk before the log record on volume 1 is
flushed, breaking recovery.

### 9.1 WAL Write Ordering Protocol

**Problem:** Linux buffer cache `mark_buffer_dirty` provides no
cross-device ordering. Metadata buffers on non-log volumes can be written
back to disk before the corresponding log records on the log volume are
stable, violating the write-ahead invariant and making crash recovery
impossible.

**Protocol (modeled on XFS AIL / jbd2 commit ordering):**

```
ftx_done(ftx):
  Phase 1 — Write log records:
    1. Append undo/redo records to FTX log (on log volume)
    2. Write log commit record

  Phase 2 — Flush log to stable storage:
    3. blkdev_issue_flush(sbi->vols[sbi->log_vd - 1].bdev, GFP_NOFS)
       — barrier: log records are on persistent media before proceeding

  Phase 3 — Release pinned metadata for writeback:
    4. For each pinned buffer (on ANY volume):
         mark_buffer_dirty(bh)
         advfs_ftx_unpin(bh)
       — metadata may now be written back in any order

  Phase 4 — Complete transaction:
    5. Release FTX slot
```

**Invariant:** No metadata buffer modified by a transaction may be
visible to the block layer's writeback until `blkdev_issue_flush` on the
log volume has returned successfully. This is enforced by holding pin
references on metadata buffers throughout Phases 1-2.

**Implementation notes:**
- Pinned buffers use `get_bh()` / `put_bh()` to prevent premature
  writeback. The pin prevents the buffer from being submitted to the
  block layer even if the VM triggers writeback pressure.
- `blkdev_issue_flush` is a synchronous barrier. On NVMe this is a
  single RTT (~20µs). On SATA it triggers a cache flush (~2-5ms).
- Group commit: multiple transactions can share a single flush by
  batching log writes before issuing one flush per commit window.
  This amortizes the flush cost (same technique as jbd2 `JBD2_BARRIER`).
- Recovery correctness: if a crash occurs between Phase 2 and Phase 3,
  the log records are stable and recovery replays them. If a crash
  occurs before Phase 2, the log commit record is missing and recovery
  ignores the incomplete transaction.

---

## 10. Online Volume Operations

**Add volume:** `ioctl(fd, ADVFS_IOC_ADD_VOLUME, &vol_info)`
1. Validate `new_vd_index <= ADVFS_MAX_VDI` and slot is `ADVFS_VD_UNUSED`
2. Open new block device via `bdev_file_open_by_path`
3. Format: write RBMT, SBM (all free), empty BMT
4. Update domain root member table (FTX-protected)
5. Under `domain_lock`: populate `vols[new_vd_index - 1]`, set `state = MOUNTED`,
   update `max_vd_index` if needed, increment `vd_count`
   (R8: no krealloc — slot was preallocated)
6. New allocations can use the volume immediately

**Remove volume:** `ioctl(fd, ADVFS_IOC_REMOVE_VOLUME, &vol_info)`
1. Set `state = ADVFS_VD_DRAINING` under `domain_lock` (R7: prevents
   TOCTOU — allocator skips draining volumes, no new blocks allocated)
2. Walk all inodes, find extents on this volume
3. For each extent: allocate on another volume, copy data, atomically
   update mcell chain + free source SBM bits (single FTX per extent)
4. Set `state = ADVFS_VD_REMOVING` under `domain_lock`
5. Remove from domain root member table (FTX-protected)
6. `fput(vol->bdev_file)`, set `state = ADVFS_VD_UNUSED`
See Section 8 "Migration TOCTOU protection" for the detailed protocol.

**Balance:** `ioctl(fd, ADVFS_IOC_BALANCE)`
- Background thread moves extents from over-utilized to under-utilized
- Interruptible, resumable after crash (FTX-protected per extent)

---

## 11. mkfs Changes

Phase 4.1: single-volume mkfs unchanged. Add volume online after mount.

Phase 4.2: multi-volume mkfs:
```bash
mkfs_advfs -s 10g -d mydomain -f default /dev/sda1 /dev/sdb1
```
- Writes domain root on first device with `vd_count=2`
- Fills member table with both volumes
- Formats RBMT + SBM + BMT on each volume

---

## 12. advfsdb Changes

- `advfsdb /dev/sda1 domain` -- shows all volumes from member table
- `advfsdb /dev/sda1 volume 2 sbm` -- shows volume 2's SBM
- `advfsdb /dev/sda1 verify` -- verifies ALL volumes (reads member table, opens each)

---

## 13. Implementation Phases

| Phase | Scope | Est. Lines |
|-------|-------|-----------|
| 4.1 | Domain layer + volume discovery + remove vd_count>1 rejection | ~800 |
| 4.2 | Per-volume allocators + I/O routing via vdIndex + most-free-space | ~400 |
| 4.3 | Online add/remove/balance via ioctl + extent migration | ~500 |
| 4.4 | mkfs multi-volume + advfsdb volume-aware navigation | ~200 |

**Total: ~1,900 lines** (comparable to Phase 3's ~2,500 lines for FTX).

---

## 14. Risk Assessment

| Risk | Impact | Probability | Mitigation |
|------|--------|-------------|------------|
| Volume missing at mount | Mount fails | Low (hardware) | Phase 4+ degraded mode |
| Volume UUID collision | Wrong device opened | Astronomically low | 128-bit UUID |
| Log volume failure | Domain unrecoverable | Low | Phase 5 log mirroring |
| Migration crash mid-move | Extent on 2 volumes | Medium | FTX atomicity |
| Per-volume lock contention | Serialized allocation | Low | One alloc per volume at a time |
| bdev API changes (6.12+) | Build failure | Low (verified) | Using `bdev_file_open_by_path` + `fput` per kernel 6.12.76 |

---

## 15. Open Questions for Reviewers

**Q1: Degraded mount?**
Should we mount with missing volumes (Btrfs `-o degraded` style)?
If yes: reads to missing-volume extents return -EIO. Writes go to present
volumes only. This is complex but useful for data recovery.
**Recommendation:** No for 4.1. Yes for 4.3 (after migration code exists).

**Q2: Log mirroring?**
Tru64 mirrored the FTX log by default across 2 volumes.
**Recommendation:** Phase 5. Single log is correct for 4.1-4.3.

**Q3: BMT per-volume?**
The Tru64 model: each volume has its own BMT. `advfs_mcell_alloc` must
know which volume to allocate on (same volume as the file's extents for
locality, or any volume for flexibility).
**Recommendation:** Per-volume BMT (matches Tru64). Allocate mcell on the
same volume as the file's primary extent for locality.

**Q4: Tag directory placement?**
Volume 1 only (simplest) or distributable (Tru64 allowed per-fileset
placement)?
**Recommendation:** Volume 1 only for Phase 4. Per-fileset placement in
Phase 5 (when clone filesets are implemented).

**Q5: Block device open API — VERIFIED on kernel 6.12.76.**
Linux 6.12 uses `bdev_file_open_by_path` (NOT the older `bdev_open_by_path`):
```c
struct file *bdev_file_open_by_path(const char *path, blk_mode_t mode,
    void *holder, const struct blk_holder_ops *hops);
```
Returns a `struct file *`. Get the `struct block_device *` via
`file_bdev(f)`. Release via `fput(f)`. The `advfs_volume` struct
should store `struct file *bdev_file` (not `bdev_handle`).

Update to `advfs_volume`:
```c
struct file *bdev_file;     /* from bdev_file_open_by_path; NULL for vol 1 */
struct block_device *bdev;  /* file_bdev(bdev_file) or sb->s_bdev for vol 1 */
```

---

## 16. Reviewer Consensus (6/6 Conditionally Approved)

**Conditions (fixed in original revision):**
- S1 (Iomap Reviewer): `vols[0].bdev = sb->s_bdev`, never NULL — fixed in Section 4
- S2 (Btrfs Reviewer): Guard `advfs_extent_volume` NULL return — fixed in Section 4
- Q5 (XFS Reviewer): Verified `bdev_file_open_by_path` on kernel 6.12.76 — fixed in Section 15

**Review fixes applied in this revision (R1-R11):**

| Fix | Severity | Section(s) | Summary |
|-----|----------|------------|---------|
| R1  | Critical | §9.1 (new) | WAL write ordering protocol: flush log before releasing metadata pins |
| R2  | Critical | §4, §5 | `advfs_kern_extent_t` with embedded vdIndex, eliminates `advfs_extent_vd_lookup` |
| R3  | Critical | §5 | `advfs_ftx_pin_page` accepts `bdev`, uses `__bread` instead of `sb_bread` |
| R4  | High | §6, §10, §14 | All bdev API calls updated to `bdev_file_open_by_path`/`fput` (kernel 6.12) |
| R5  | High | §4 | `ADVFS_VD` macro removed; `advfs_extent_volume()` is sole accessor |
| R6  | High | §4, §7 | `free_clusters` → `atomic_t`; allocator skips non-MOUNTED volumes; ENOSPC on empty |
| R7  | High | §4, §8, §10 | `ADVFS_VD_DRAINING` state prevents migration TOCTOU double-allocation |
| R8  | High | §4, §6, §10 | `vols[ADVFS_MAX_VDI]` preallocated (no krealloc, no use-after-free) |
| R9  | High | §4 | Sparse vdIndex: bounds-check `max_vd_index`, UNUSED slots for removed volumes |
| R10 | High | §5 | NULL check after every `advfs_extent_volume()` call → `-EUCLEAN` |
| R11 | High | §8 | `domain_lock` at level 1.5 in lock hierarchy, never on data path |

**Open question consensus (unanimous):**
- Q1 Degraded mount: No for 4.1, yes for 4.3 (after migration code)
- Q2 Log mirroring: Phase 5
- Q3 BMT per-volume: Yes (Tru64 model, mcell on same volume as primary extent)
- Q4 Tag directory: Volume 1 only (track `tagdir_vd` for future)

**Notable reviewer suggestions (incorporated):**
- Transaction Reviewer: Service class allocation in Phase 4.2, not 4.3 — "it's the killer feature"
- Concurrency Engineer: Per-volume extent count in `advfs_volume` for efficient volume removal
- Concurrency Engineer: Preallocate `vols[]` instead of RCU for small fixed-max arrays (R8)
- Ext4 Reviewer: Mount option should accept UUIDs in addition to paths (Phase 4.2)

---

*Document: DP-4.0 Multi-Volume Domain Design*
*Status: Revised with 11 review fixes (R1-R11). Ready for Phase 4.1 implementation.*
