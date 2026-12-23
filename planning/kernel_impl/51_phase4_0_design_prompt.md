# Phase 4.0 — Multi-Volume Domain Design Document (DP-4.0)

**Purpose:** Produce the design document for multi-volume domain support.
This is a mandatory checkpoint — reviewers must approve before Phase 4
coding begins. Same process as the FTX design doc (DP-3.0).

**Usage:** `Read planning/kernel_impl/51_phase4_0_design_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b docs/phase4-design main
# Design document only. NO kernel code.
```

## Context

AdvFS natively supports up to 256 volumes per domain. This is not RAID —
it's filesystem-level volume management with extent-level data placement.
Each volume has its own SBM, RBMT, and BMT. Extents are distributed
across volumes by service class. A single FTX log lives on a designated
log volume.

Currently the kernel module rejects multi-volume domains at mount time
(`advfs_super.c:181`: "multi-volume domain not supported"). Phase 4
removes this restriction.

The roadmap recommends **Option C: Btrfs-style control device** — mount
the first volume, discover other volumes from the domain root's member
table, open them automatically.

## Required Reading

### OG Tru64 source (multi-volume architecture)

1. **`src/sys/external/gpl2/msfs/dist/msfs/bs_public.h`** — `vdT` (volume
   descriptor), `domainT` (domain), `vdpTbl[]` (per-domain volume table),
   `BS_MAX_VDI = 256`, service class types
2. **`src/sys/external/gpl2/msfs/dist/bs/bs_domain.c`** — `bs_domain_access`
   (open domain, discover volumes), `bs_domain_close`
3. **`src/sys/external/gpl2/msfs/dist/bs/bs_vd.c`** — volume open/close,
   per-volume initialization

### Our existing code

4. **`include/advfs/ods.h`** — `advfs_vol_attr_t` (line 222: per-volume
   attributes: vdIndex, vdBlkCnt, stgCluster, serviceClass),
   `advfs_vol_member_t` (line 485: domain membership table entry),
   `ADVFS_MAX_VDI = 256`
5. **`sys/advfs_linux/advfs_super.c`** — `advfs_fill_super` reads domain
   root with `vd_count`. Line 181: rejects `vd_count > 1`.
   Volume member table at `ADVFS_VOL_MEMBER_TBL_OFF` already parsed for
   single volume.
6. **`sys/advfs_linux/advfs_internal.h`** — `advfs_sb_info` has single
   `advfs_io_ops_t io` and single `advfs_kern_ctx kern_ctx`. Phase 4 needs
   per-volume versions.
7. **`sys/advfs_linux/advfs_alloc.c`** — SBM allocator uses `sbi->sbm_blk`,
   `sbi->sbm_tree`, `sbi->sbm_lock`. Phase 4 needs per-volume instances.
8. **`lib/kernel/advfs_io_kern.c`** — `advfs_kern_ctx` has single
   `struct super_block *sb`. Phase 4: per-volume block device.
9. **`docs/40_design/linux_production_roadmap.md`** lines 537-610 — Phase 4
   design from the roadmap (Options A/B/C, recommendation C).

### How Other Filesystems Do It

10. **Btrfs:** `btrfs_scan_one_device` → discovers other devices via
    `btrfs_device_list`. Mount first device, scan superblock for device
    table, open others. `struct btrfs_fs_devices` holds the list.
11. **ZFS:** `zpool import` scans all block devices for pool metadata.
    Pools discovered by UUID matching across devices.

## Document Structure

Produce `planning/kernel_impl/52_phase4_design.md` with these sections:

---

### Section 1: Executive Summary

One paragraph: what multi-volume domains are, what they enable (filesystem-
level volume management, extent-level data placement, online volume
add/remove, service class allocation), and how it differs from LVM/mdraid.

### Section 2: Architecture Overview

Diagram showing the multi-volume domain structure:

```
mount -t advfs /dev/sda1 /mnt     ← control volume

Domain (in memory)
 ├── struct advfs_volume vols[256]
 │    ├── vols[1]: /dev/sda1 — SBM, RBMT, BMT, FTX log
 │    ├── vols[2]: /dev/sdb1 — SBM, RBMT, BMT
 │    └── vols[3]: /dev/sdc1 — SBM, RBMT, BMT
 │
 ├── Domain root (on vol 1): member table → UUID of each volume
 ├── Tag directory (on vol 1 or any designated volume)
 ├── FTX log (on vol 1 — designated log volume)
 │
 └── Allocation: new extents go to volume with most free space
     (or by service class: "fast" SSD vs "bulk" HDD)
```

Show the I/O routing:

```
advfs_iomap_begin(inode, pos)
  → extent lookup: vdBlk=500 on vdIndex=2
  → route to volume 2's block device
  → iomap->bdev = sbi->vols[2].bdev   (NOT sb->s_bdev)
```

### Section 3: Volume Management Interface (DP-4.0)

Document the Btrfs-style control device approach:

**Mount:**
```bash
mount -t advfs /dev/sda1 /mnt
```
- `fill_super` reads domain root from `/dev/sda1`
- Domain root contains member table with UUIDs of all volumes
- `fill_super` scans `/dev/disk/by-id/` (or udev) to find matching devices
- Opens each additional device via `blkdev_get_by_path`
- Initializes per-volume SBM, RBMT, BMT

**Discovery challenges:**
- What if volume 2 is missing at mount time? (degrade? fail?)
- What if volume 2 appears later? (hot-add?)
- What if volume 2's UUID doesn't match? (stale? wrong device?)
- What if two domains share a volume UUID? (collision?)

**Recommendation and alternatives for each.**

### Section 4: Per-Volume Data Structures

Design the per-volume kernel structure:

```c
struct advfs_volume {
    uint32_t            vd_index;       /* 1-based, matches on-disk */
    uint32_t            state;          /* ADVFS_VD_* mount state */
    struct block_device *bdev;          /* opened block device */
    struct super_block  *sb;            /* for sb_bread on this device */
    
    /* Per-volume I/O context */
    advfs_io_ops_t      io;             /* read/write/flush for this volume */
    struct advfs_kern_ctx kern_ctx;
    
    /* Per-volume SBM */
    struct mutex        sbm_lock;
    struct rb_root      sbm_tree;
    uint32_t            sbm_blk;
    uint32_t            sbm_pg_count;
    uint32_t            stg_cluster;
    uint32_t            total_clusters;
    uint32_t            free_clusters;
    
    /* Per-volume BMT */
    uint32_t            bmt_blk;
    uint32_t            rbmt_blk;
};
```

Show how `advfs_sb_info` changes:

```c
struct advfs_sb_info {
    /* Domain-level (shared across volumes) */
    advfs_tag_t         root_tag;
    uint32_t            ods_version;
    uint32_t            vd_count;       /* number of active volumes */
    struct advfs_volume *vols;          /* array [0..vd_count-1] */
    
    /* Designated volumes */
    uint32_t            log_vd;         /* vdIndex of FTX log volume */
    uint32_t            tagdir_vd;      /* vdIndex of tag directory volume */
    
    /* Domain-level locks */
    struct mutex        domain_lock;    /* protects volume table changes */
    
    /* FTX (domain-level, NOT per-volume) */
    struct advfs_ftx_state ftx;
    struct advfs_journal journal;       /* log on designated volume */
    
    /* Tag directory (on designated volume) */
    uint32_t            tagdir_blk;
    struct mutex        tagdir_lock;
    
    /* ... scratch buffer, stats, etc. ... */
};
```

### Section 5: I/O Routing

The key architectural decision: how does I/O reach the right volume?

**Option A: Change `advfs_io_ops_t` signature**
```c
/* Add vdIndex parameter: */
int (*read)(void *ctx, uint32_t vd_index, uint64_t off, void *buf, size_t len);
```
Pro: explicit. Con: changes every caller in lib/advfs/ (breaks shared code).

**Option B: Per-volume context (XFS Reviewer S3 recommendation)**
```c
/* Each volume has its own io_ops + ctx: */
sbi->vols[vd].io.read(sbi->vols[vd].io.ctx, off, buf, len);
```
Pro: signature unchanged. Con: callers need vdIndex to select the right io.

**Option C: Thread-local current volume**
```c
/* Set current volume before I/O, ctx routes internally: */
advfs_set_current_vd(sbi, vd_index);
sbi->io.read(sbi->io.ctx, off, buf, len);  /* routes to current vd */
```
Pro: no signature change, no caller change. Con: thread-local state is fragile.

**Option D: Extent records carry vdIndex (already in on-disk format)**
```c
/* iomap_begin resolves extent → (vdIndex, vdBlk): */
iomap->bdev = sbi->vols[vd_index].bdev;
iomap->addr = (u64)vdBlk * ADVFS_PGSZ;
```
Pro: natural — the on-disk extent already has vdIndex. Only iomap_begin
and metadata I/O need the volume table. lib/advfs/ callers get the right
io_ops passed in from the kernel. Con: metadata I/O (BMT, tag dir) must
know which volume to read from.

**Recommend Option D** (hybrid): iomap data I/O uses extent's vdIndex
directly. Metadata I/O (BMT reads in fill_inode, tag dir reads) uses
the per-volume io_ops selected by the caller. lib/advfs/ signature unchanged.

Document the decision and rationale.

### Section 6: Volume Discovery at Mount Time

Step-by-step `fill_super` flow for multi-volume:

```
1. Open control device (/dev/sda1)
2. Read domain root → vd_count, member table
3. For each member (vdIndex 2..vd_count):
   a. Find block device by UUID (scan /dev/disk/by-id/ or blkdev_get)
   b. Open device (blkdev_get_by_path)
   c. Verify domain_id matches
   d. Read RBMT → discover SBM, BMT for this volume
   e. Initialize per-volume SBM (advfs_sbm_init per volume)
4. Verify all volumes present (or handle degraded mode)
5. Initialize domain-level structures (FTX, tag dir)
6. Normal mount continues (root inode, d_make_root)
```

Document error handling at each step.

### Section 7: Allocation Policy

How does the allocator choose which volume gets a new extent?

**Policy A: Most free space (default)**
- Allocate on the volume with the most `free_clusters`
- Simple, balanced, good default

**Policy B: Service class matching**
- Each volume has a `serviceClass` (from `advfs_vol_attr_t`)
- Files can request a service class (via xattr or ioctl)
- "fast" class → SSD volumes, "bulk" class → HDD volumes
- Tru64 had this — it's a unique AdvFS feature

**Policy C: Round-robin**
- Rotate through volumes for each new extent
- Maximum parallelism for sequential writes

**Recommend Policy A for Phase 4.1, Policy B for Phase 4.2.**

### Section 8: Per-Volume SBM and Locking

Currently one `sbm_lock` + one `sbm_tree`. Phase 4 needs per-volume:

```
Lock ordering (updated):
  1. sb->s_umount
  2. inode->i_rwsem
  3. sbi->ftx.ftx_lock
  4. sbi->journal.log_lock
  5. sbi->vols[N].sbm_lock    ← per-volume (all at same level)
  6. sbi->bmt_alloc_lock      ← still global? or per-volume?
  7. sbi->tagdir_lock
  ...
```

Can two volumes' sbm_locks be held simultaneously? (No — allocate on
one volume at a time. Exception: volume migration needs source + dest.)

### Section 9: FTX Log on Multi-Volume

The FTX log lives on ONE designated volume (typically volume 1). All
transactions across all volumes go through this single log. This is the
Tru64 model.

**Implication:** The log volume is a single point of failure. If it
dies, the domain is unrecoverable. Document:
- Is this acceptable?
- Should the log be mirrored across 2 volumes?
- Tru64 mirrored the log by default — should we?

### Section 10: Online Volume Operations

**Add volume:**
1. `ioctl(fd, ADVFS_IOC_ADD_VOLUME, &vol_info)`
2. Format the new volume (write RBMT, SBM, BMT)
3. Add to domain root member table
4. Update in-memory volume table
5. New allocations can use the volume immediately

**Remove volume:**
1. `ioctl(fd, ADVFS_IOC_REMOVE_VOLUME, &vol_info)`
2. Migrate all extents off the volume to other volumes
3. Update mcell chain pointers and extent records
4. Remove from domain root member table
5. Close block device

**Balance:**
1. `ioctl(fd, ADVFS_IOC_BALANCE)`
2. Move extents from over-utilized to under-utilized volumes
3. Background process, interruptible

### Section 11: mkfs Changes

`mkfs_advfs` currently creates single-volume domains. For multi-volume:

```bash
# Create 2-volume domain:
mkfs_advfs -s 10g -d mydomain -f default /dev/sda1 /dev/sdb1
```

Or: create single-volume, then add volumes online.

Document the approach.

### Section 12: advfsdb Changes

`advfsdb` needs volume-aware navigation:
- `advfsdb /dev/sda1 domain` → shows all volumes
- `advfsdb /dev/sda1 volume 2` → shows volume 2's SBM/BMT
- `advfsdb /dev/sda1 verify` → verifies ALL volumes

### Section 13: Implementation Phases

```
4.1  Domain layer + volume discovery          ~800 lines
     - advfs_volume struct, per-volume init
     - fill_super discovers + opens volumes
     - Remove vd_count > 1 rejection
     
4.2  Per-volume allocators                    ~400 lines
     - per-volume SBM + rb-tree
     - allocation policy (most-free-space)
     - iomap_begin routes bdev by vdIndex
     
4.3  Online volume operations                 ~500 lines
     - advfs_ioctl.c: add/remove/balance
     - extent migration for remove
     
4.4  mkfs multi-volume support                ~200 lines
     - mkfs creates domain root with N volumes
     - per-volume RBMT/SBM/BMT initialization
```

### Section 14: Risk Assessment

| Risk | Impact | Mitigation |
|------|--------|------------|
| Volume missing at mount | Mount fails | Degraded mode? Or require all? |
| Volume UUID collision | Wrong device opened | Verify domain_id + vol_id |
| Log volume failure | Domain unrecoverable | Log mirroring (Phase 4+) |
| Migration crash mid-move | Extent on 2 volumes | FTX protects migration |
| Per-volume lock contention | Serialized allocation | One alloc per volume is fine |

### Section 15: Open Questions for Reviewers

1. **Degraded mount:** Should we mount with missing volumes (like Btrfs
   degraded mode) or refuse? If degraded, how do we handle reads to
   extents on the missing volume?

2. **Log mirroring:** Tru64 mirrored the FTX log by default. Is this
   Phase 4 or Phase 4+?

3. **BMT per-volume vs shared:** Each volume has its own BMT in the
   Tru64 model. Should the BMT allocator (`advfs_mcell_alloc`) be
   per-volume too?

4. **Tag directory placement:** On which volume? Volume 1 only? Or
   distribute across volumes?

5. **blkdev_get API:** Linux 6.12 may have changed the block device
   open API (Iomap Reviewer's VFS cleanup). Verify the correct API for opening
   additional block devices from within a filesystem's fill_super.

---

## Deliverable

Single file: `planning/kernel_impl/52_phase4_design.md`

## Commit

```
docs: Phase 4 multi-volume domain design document (DP-4.0)

Covers: Btrfs-style volume discovery, per-volume SBM/BMT/RBMT, I/O
routing via extent vdIndex, allocation policy, online add/remove/balance,
FTX log placement, locking hierarchy update, 4-step implementation plan.

Requires reviewer approval (DP-4.0) before Phase 4 coding begins.

```

Branch: `docs/phase4-design`

## What NOT To Do

- Do NOT write kernel code
- Do NOT modify existing source files
- Do NOT commit to main
