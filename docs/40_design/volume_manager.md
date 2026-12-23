# AdvFS Volume Manager Design

This document describes how AdvFS manages physical storage through its volume manager
layer.  Sources: `bs_vd.h`, `bs_domain.h`, `bs_service_classes.h`, `bs_sbm.h`,
`bs_ods.h`, and `bs_public.h` in
`src/sys/external/gpl2/msfs/dist/msfs/`.
Port-side on-disk types are in `include/advfs/ods.h`.

---

## 1. Domain as a Storage Pool Spanning Multiple Volumes

An AdvFS *domain* is a named storage pool that aggregates up to 256 block devices
(virtual disks, vd) into a single flat address space of 512-byte blocks.  Files
(bitfiles) are striped across volumes by the extent allocator; there is no RAID or
mirroring at this layer.

```
Domain "work"
┌─────────────────────────────────────────────────────────┐
│  vdpTbl[1] → vdT   vdpTbl[2] → vdT   vdpTbl[3] → vdT  │
│  /dev/sd0          /dev/sd1           /dev/sd2           │
│  ┌──────────┐      ┌──────────┐       ┌──────────┐      │
│  │ RBMT/BMT │      │ RBMT/BMT │       │ RBMT/BMT │      │
│  │ SBM      │      │ SBM      │       │ SBM      │      │
│  │ FTX Log* │      │ user data│       │ user data│      │
│  │ user data│      │          │       │          │      │
│  └──────────┘      └──────────┘       └──────────┘      │
│  *log lives on exactly one volume (logVdRadId)           │
└─────────────────────────────────────────────────────────┘
  domainT.totalBlks = sum of all vdT.vdSize
  domainT.freeBlks  = sum of all vdT.freeClust * vdT.stgCluster
```

The kernel-side domain descriptor (`domainT`, `bs_domain.h`) holds:

```
domainT.vdpTbl[BS_MAX_VDI]   -- array of vdT pointers, 1-indexed
domainT.vdCnt                -- number of volumes currently active
domainT.maxVds               -- maximum vdIndex ever written (from bsDmnAttrT)
domainT.totalBlks            -- total 512-byte blocks across all volumes
domainT.freeBlks             -- total free 512-byte blocks
domainT.scTbl                -- service class table (pointer, heap)
```

`BS_MAX_VDI` is 256 (`bs_public.h`).  Indices are 1-based; `vdpTbl[0]` is always
NULL.  The domain is identified by `bfDomainIdT` — a `struct timeval` used as a
UUID (seconds + microseconds of creation time).

---

## 2. Volume Descriptor (bsVdAttrT / advfs_vol_attr_t) Fields Explained

Each volume writes its attributes into an mcell record of type `BSR_VD_ATTR` (= 3)
in that volume's own RBMT/BMT (page 0, cell 0).

### On-disk structure (advfs_vol_attr_t, 36 bytes)

```
Byte offset  Size  Field           OG name         Description
-----------  ----  -----           -------         -----------
0            8     vdMntId         vdMntId         Domain ID at last mount
                                                   (bsIdT = struct timeval)
8            4     state           state           ADVFS_VD_* state code
12           2     vdIndex         vdIndex         1-based index in domain
14           2     jays_new_field  jays_new_field  Reserved; must be zero
16           4     vdBlkCnt        vdBlkCnt        Volume size in 512-byte blocks
20           4     stgCluster      stgCluster      512-byte blocks per SBM bit
24           4     maxPgSz         maxPgSz         Largest page size on volume
28           4     bmtXtntPgs      bmtXtntPgs      BMT pages per BMT extent
32           4     serviceClass    serviceClass    Service class (uint32)
```

C definition: `advfs_vol_attr_t` in `include/advfs/ods.h` (was `bsVdAttrT`).

### State codes

```
ADVFS_VD_VIRGIN      0   -- volume slot allocated but not yet written
ADVFS_VD_MOUNTED     1   -- volume is mounted (or was left mounted on crash)
ADVFS_VD_DISMOUNTED  2   -- volume was cleanly unmounted
ADVFS_VD_DMNT_INPROG 3   -- dual-mount in progress (CFS, not ported)
ADVFS_VD_ZOMBIE      4   -- volume is being removed (rmvol in progress)
```

A state of `ADVFS_VD_MOUNTED` at mount time means the previous session did not
complete a clean unmount.  The kernel runs FTX crash recovery before activating
the domain.  `ADVFS_VD_DISMOUNTED` means the log was flushed and the state record
was updated transactionally before the last unmount.

### Key fields explained

**stgCluster** — the allocation granularity.  Each bit in the Storage Bitmap (SBM)
represents `stgCluster` 512-byte blocks.  `mkfs` sets this based on volume size
so that the SBM bitfile remains a manageable size.  Typical values are 16 (8 KB,
fine-grained) to 64 (32 KB, coarse-grained).  This field cannot change after domain
creation.

**bmtXtntPgs** — controls how many 8192-byte pages are allocated at once when
extending the BMT.  A larger value reduces metadata fragmentation but requires a
proportionally larger log (see `BMT_EXT_REQUEST_DEFAULT` in `bs_ods.h`).

**vdMntId** — copied from `domainT.domainId` at mount time.  Used during recovery
to detect volumes that were mounted by a different domain instance.

---

## 3. Service Classes: What They Are and How Storage Is Selected

### Concept

A *service class* (`serviceClassT` = `uint32_t`) is an opaque bitmask that
describes the I/O capabilities of a volume.  The allocator uses service classes
to constrain which volumes can satisfy a given allocation request.

Two special values are defined in `bs_public.h`:

```
nilServiceClass  -- "no service class" (zero)
defServiceClass  -- default class assigned to all volumes by mkfs
```

Every volume has a `serviceClass` field in both `bsVdAttrT` (on-disk) and `vdT`
(in-memory).  The domain's `scTbl` (`serviceClassTblT`, `bs_service_classes.h`)
indexes volumes by class.

### Service class table layout

```
serviceClassTblT
  .numClasses              -- number of distinct classes currently registered
  .classes[BS_SC_ENTRIES]  -- up to 128 entries (BS_SC_ENTRIES)
      scEntryT
        .serviceClass      -- the class value
        .numVds            -- number of volumes in this class
        .nextVd            -- round-robin cursor for next mcell allocation
        .vdLst             -- linked list of volume indices (vdLstSgmntT)
```

Each `vdLstSgmntT` segment holds up to 32 volume indices (`BS_MAX_LIST_SEG_VDS`).

### Volume selection

Two selection functions are exported (`bs_service_classes.h`):

**`sc_select_vd_for_mcell()`** — selects a volume for a new mcell allocation.
Round-robins across all volumes in the required service class.  The `nextVd`
cursor advances on each call.

**`sc_select_vd_for_stg()`** — selects a volume for data extent allocation.
Parameters:
```
reqServices    -- required service class bits (must all be present)
optServices    -- optional service class bits (prefer, but not required)
preferVd       -- preferred volume index (locality hint)
skip_vd_list   -- 256-bit bitmask of volumes to skip (NEW_VD_SKIP macro)
desiredBlks    -- ideal number of 512-byte blocks to allocate
minDesiredBlks -- minimum acceptable blocks (triggers fallback to other volumes)
```

The skip list is a four-element `unsigned long` array indexed by `SET_VD_SKIP` /
`NOT_VD_SKIP` macros.  Because `BS_MAX_VDI` ≤ 256, four 64-bit words suffice.

### Adding/removing a volume from the service class table

```
sc_add_vd(dmnp, vdSvc, vdIndex)    -- called during volume add (bs_vd_add_active)
sc_remove_vd(dmnp, vdSvc, vdIndex) -- called during rmvol
```

The `scLock` reader-writer lock in `domainT` (`SC_TBL_LOCK` / `SC_TBL_UNLOCK`)
protects the table.  Writers hold write, readers hold read.

---

## 4. Free Space Management: Storage Bitmap (SBM)

### Purpose

Each volume has a dedicated SBM bitfile (reserved tag `BFM_SBM` = 1 in ODS v4,
`BFM_SBM_V3` = 1 in ODS v3).  The SBM is a flat array of bits, one bit per
*cluster* of `stgCluster` 512-byte blocks.  Bit = 0 means free; bit = 1 means
allocated.

### SBM page format (bsStgBmT, 8192 bytes)

```
Byte offset  Size           Field    Description
-----------  ----           -----    -----------
0            4              lgSqNm   Log sequence number (from last SBM update)
4            4              xor      XOR of all mapInt[] words (ODS v4 only)
8            8176           mapInt[] Bitmap: 2046 uint32 words = 65472 bits
```

Constants from `bs_ods.h`:

```
SBM_LONGS_PG  = (8192 - 2*4) / 4 = 2046    (uint32 words of bitmap per page)
SBM_BITS_LONG = 32                          (bits per uint32)
SBM_BITS_PG   = 2046 * 32 = 65472          (bits per SBM page)
```

The XOR field (`bsStgBmT.xor`) was introduced in ODS v4
(`FIRST_VALID_SBM_XOR_VERSION` = 4).  On ODS v3 it is zero.

### Coverage per SBM page

With `stgCluster` = 16 (the minimum, equal to one 8 KB AdvFS page):

```
Disk covered per SBM page = SBM_BITS_PG * stgCluster * 512 bytes
                           = 65472 * 16 * 512
                           = 536,346,624 bytes (~512 MB)
```

The macro `SBM_ADVFS_PGS(clsz)` gives the number of 8192-byte AdvFS pages
represented by one SBM page:

```
SBM_ADVFS_PGS(clsz) = SBM_BITS_PG / (ADVFS_PGSZ_IN_BLKS / clsz)

stgCluster = 16: SBM_ADVFS_PGS = 65472 / 1  = 65472 AdvFS pages per SBM page
stgCluster = 64: SBM_ADVFS_PGS = 65472 / 4  = 16368 AdvFS pages per SBM page
                 (each bit covers 4 AdvFS pages; coarser granularity)
```

Larger `stgCluster` reduces the number of SBM pages needed, at the cost of
allocation granularity (internal fragmentation up to `stgCluster * 512 - 1` bytes
per extent tail).

### In-memory free space cache

The kernel maintains a sorted doubly-linked list of `stgDescT` structures in
`vdT.freeStgLst`, one node per contiguous free run:

```
stgDescT
  .start_clust   -- first free cluster number
  .num_clust     -- number of consecutive free clusters
  .prevp / nextp -- doubly-linked list pointers
```

`vdT.freeClust` tracks the total free cluster count.
`vdT.scanStartClust` is a roving pointer; the next `sbm_find_space()` scan starts
here, implementing an approximate next-fit policy.
`vdT.numFreeDesc` counts list nodes; a large count signals fragmentation.

### SBM operations

```
sbm_init()                -- build freeStgLst from SBM bitfile at mount
sbm_find_space()          -- locate a free run, reserve it in the cache
sbm_remove_space()        -- mark bits allocated, log the change via FTX
sbm_return_space_no_sub_ftx() -- mark bits free (no sub-transaction)
sbm_alloc_bits()          -- set specific bits allocated (BMT bootstrap)
sbm_total_free_space()    -- sum all freeClust for accounting
sbm_clear_cache()         -- invalidate in-memory cache (rmvol path)
```

All permanent SBM changes go through FTX so they are atomic and recoverable.

---

## 5. Volume Index and How Extents Reference Volumes

### Index assignment

Volume indices are 1-based integers in the range `[1, ADVFS_MAX_VDI]` (= 256).
Index 0 is reserved as a nil/invalid sentinel.  Each volume stores its own index
in `bsVdAttrT.vdIndex` (on-disk) and `vdT.vdIndex` (in-memory).

The domain's permanent attributes record (`bsDmnAttrT.maxVds`) records the largest
index ever assigned; indices are not reused after `rmvol`.

### How extents encode the volume

Every extent descriptor (`bsXtntT`) stores only a disk block offset:

```
bsXtntT
  .bfPage   -- page number within the bitfile
  .vdBlk    -- 512-byte block number on the volume (or -1 for a hole)
```

The volume is identified by the *mcell* that contains the extent record, not by the
extent itself.  The mcell ID (`bfMCIdT`) encodes a page/cell pair within the BMT
of a specific volume.  The shadow extent record (`bsShadowXtntT`) adds:

```
bsShadowXtntT
  .allocVdIndex  -- volume on which storage is allocated
```

This `allocVdIndex` tells the allocator which volume's SBM to update when extending
or truncating the bitfile.

### Volume lookup path

```
extent record → owning mcell → mcell is on vd[N].BMT → use vd[N].SBM
```

The kernel resolves `allocVdIndex` to a `vdT *` via `dmnp->vdpTbl[allocVdIndex]`
under `vdpTblLock`.

### The `TEST_BLOCK` macro

Before any extent is trusted, `bs_vd.h` provides:

```c
TEST_BLOCK(blk, pgsz, vdp)
```

Returns `E_RANGE` if `blk >= vdp->vdSize`, `EBAD_PARAMS` if `blk % pgsz != 0`,
else `EOK`.  The port-side equivalent is `advfs_vol_attr_validate()` in
`include/advfs/ods_validate.h`.

---

## 6. Adding a Volume to a Domain (Online Expand)

Online volume addition is handled by `bs_vd_add_active()` (`bs_public.h`):

```c
bs_vd_add_active(
    char *domain,          /* path to domain table */
    char *vdName,          /* block special device name */
    serviceClassT *vdSvc,  /* service class (in/out) */
    uint32T vdSize,        /* volume size in 512-byte blocks */
    uint32T bmtXtntPgs,    /* BMT pages per extent */
    ...
)
```

The sequence of operations (reconstructed from bs_domain.h and bs_sbm.h):

```
1. Allocate a vdT, assign the next available vdIndex
2. Write BSR_VD_ATTR mcell record to the new volume (state = VIRGIN)
3. Initialize RBMT (ODS v4) or BMT (ODS v3) on the new volume
4. Initialize SBM bitfile on the new volume (all bits = 0 = free)
5. Call sbm_init() to build the in-memory freeStgLst
6. Update bsDmnMAttrT.vdCnt under FTX (moved to new volume's log if needed)
7. Call sc_add_vd() to register volume in service class table
8. Set state = MOUNTED in BSR_VD_ATTR (transactional)
9. Insert vdT into dmnp->vdpTbl[vdIndex] under vdpTblLock
```

The `BFD_RMVOL_IN_PROGRESS` flag in `domainT.dmnFlag` blocks concurrent rmvol
during addvol.  The `rmvolTruncLk` reader-writer lock in `domainT` serializes
volume removal against file truncation.

### On-disk membership record

The domain root page (port-specific, at the `advfs_domain_root_t` offset defined
in `ods.h`) contains a membership table of `advfs_vol_member_t` entries, one per
volume.  Each entry (32 bytes) records:

```
advfs_vol_member_t (was: subset of bsVdParamsT in bs_public.h)
  .vdIndex    -- 1-based index
  .state      -- ADVFS_VD_* state
  .vdBlkCnt   -- volume size in 512-byte blocks
  .stgCluster -- allocation cluster size
  .vdMntId    -- domain ID at last mount
```

The table offset within the domain root page is `ADVFS_VOL_MEMBER_TBL_OFF` = 64.
`ADVFS_MAX_VDI` × `sizeof(advfs_vol_member_t)` = 256 × 32 = 8192 bytes, fitting
exactly one AdvFS page.

---

## 7. RBMT (Reserved BMT) Introduced in ODS v4

### Motivation

In ODS v3, all metadata (including the BMT, SBM, and log extent maps) was stored in
the BMT itself.  This created a bootstrapping problem: extending the BMT required
allocating SBM space, which required reading the SBM extent map from the BMT.

ODS v4 (`FIRST_RBMT_VERSION` = 4, `bs_ods.h`) introduces the *Reserved BMT*
(RBMT): a separate small metadata table whose extent map is stored in the RBMT
page 0 itself (self-referential).  The RBMT is pre-allocated at `mkfs` time and
never needs to grow during normal operation.

### RBMT reserved bitfile slots (ODS v4)

```
Slot  bfdBfMetaT enum   Purpose
----  ---------------   -------
0     BFM_RBMT          Reserved BMT itself
1     BFM_SBM           Storage BitMap
2     BFM_BFSDIR        Bitfile-set directory (fileset tag directory)
3     BFM_FTXLOG        FTX transaction log
4     BFM_BMT           Regular BMT (user metadata)
5     BFM_MISC          Miscellaneous (fake superblock, domain root, etc.)
6     BFM_RBMT_EXT      Overflow/extension mcells for BFM_RBMT
```

### ODS v3 reserved slots (no RBMT)

```
Slot  bfdBfMetaT_v3 enum   Purpose
----  -----------------    -------
0     BFM_BMT_V3           Bitfile Metadata Table
1     BFM_SBM_V3           Storage BitMap
2     BFM_BFSDIR_V3        Bitfile-set directory
3     BFM_FTXLOG_V3        FTX transaction log
4     BFM_BMT_EXT_V3       Extension mcells for BMT
5     BFM_MISC_V3          Miscellaneous
```

### RBMT access in the kernel

The `vdT` structure holds two separate `bfAccessT` pointers:

```
vdT.rbmtp   -- access structure for the RBMT  (ODS v4 only)
vdT.bmtp    -- access structure for the BMT
vdT.sbmp    -- access structure for the SBM
```

The `RBMT_THERE(dp)` macro (`bs_ods.h`) tests whether the domain is v4:

```c
#define RBMT_THERE(dp)  (((dp)->dmnVersion) >= FIRST_RBMT_VERSION)
```

RBMT extension is guarded by `vdT.rbmt_mcell_lk` and the
`RBMT_EXTENSION_IN_PROGRESS` flag in `vdT.rbmtFlags`.

### ODS version range

```
FIRST_VALID_FS_VERSION = 3   (bs_ods.h)
LAST_VALID_FS_VERSION  = 4
FIRST_RBMT_VERSION     = 4
```

The port targets ODS v4 exclusively.  Read-only support for v3 images is gated
on `RBMT_THERE()`.

---

## 8. Multi-Volume Extent Allocation Strategy

### Allocation flow

When a bitfile needs new storage, the allocation path:

```
1. Identify the required and optional service classes from the fileset/inode
2. Call sc_select_vd_for_stg() with:
     preferVd       = current allocVdIndex (locality)
     desiredBlks    = requested extent size
     minDesiredBlks = minimum acceptable (triggers cross-volume fallback)
3. Call sbm_find_space() on the selected vdT
4. If no space found on preferred volume, mark it in skip_vd_list
5. Retry sc_select_vd_for_stg() excluding skip_vd_list
6. Repeat until minDesiredBlks satisfied or all volumes exhausted
7. Call sbm_remove_space() to commit the allocation under FTX
8. Write a new bsXtntT / bsXtraXtntRT record to the BMT mcell
```

### Locality preference

The `preferVd` hint allows the allocator to keep extents of the same file on the
same volume when there is space, reducing seeks.  Cross-volume allocations are
normal and fully supported: a single file's extent chain can span all volumes in
the domain.

### MCells vs. storage allocation

MCells (metadata cells) and data blocks are allocated independently:

```
sc_select_vd_for_mcell()  -- picks volume for a new mcell (round-robin by service class)
sc_select_vd_for_stg()    -- picks volume for data blocks (space-aware, locality hint)
```

This means the mcell holding an extent record may live on a different volume than
the data blocks it describes.

### Balancing

AdvFS does not actively rebalance data across volumes after it is written.  The
SmartStore (`vfast`) subsystem (`ssVolInfoT ssVolInfo` in `vdT`) can migrate extents
between volumes online to equalize free space, but that is a background policy
layer on top of the basic volume manager described here.

### Free space accounting

```
vdT.freeClust          -- free clusters on this volume (protected by stgMap_lk)
domainT.freeBlks       -- domain-wide free 512-byte blocks (protected by domain mutex)
```

`domainT.freeBlks` is updated atomically with the SBM change inside the same FTX
so that `statfs()` always reflects committed state.

---

## C Type Reference

| On-disk type (ods.h)       | OG type (bs_ods.h)    | Record type         | Size   |
|----------------------------|-----------------------|---------------------|--------|
| `advfs_vol_attr_t`         | `bsVdAttrT`           | `ADVFS_BSR_VD_ATTR` (3) | 36 B |
| `advfs_domain_attr_t`      | `bsDmnAttrT`          | `ADVFS_BSR_DMN_ATTR` (4) | 20 B |
| `advfs_domain_mattr_t`     | `bsDmnMAttrT`         | `ADVFS_BSR_DMN_MATTR` (15) | 48 B |
| `advfs_vol_member_t`       | subset of `bsVdParamsT` | domain root table | 32 B |
| `advfs_extent_t`           | `bsXtntT`             | embedded in xtnt records | 8 B |

Kernel-only (not on-disk):

| Kernel type    | Source        | Purpose                        |
|----------------|---------------|--------------------------------|
| `vdT`          | `bs_vd.h`     | Per-volume in-memory descriptor |
| `domainT`      | `bs_domain.h` | Domain in-memory descriptor    |
| `stgDescT`     | `bs_vd.h`     | Free run in freeStgLst cache   |
| `serviceClassTblT` | `bs_service_classes.h` | Service class index |
| `scEntryT`     | `bs_service_classes.h` | One service class entry |
| `bsStgBmT`     | `bs_ods.h`    | SBM page (8192 B)              |

---

## 9. Linux Kernel Module Volume State Machine (Stage 11)

*Added 2026-04-10. Source: `sys/advfs_linux/advfs_internal.h`,
`sys/advfs_linux/advfs_ioctl.c`. Verified against commits through R6
review round (kernel/fix-enospc-cascade).*

### 9.1 State Enum

```c
enum advfs_vd_state {
    ADVFS_VDS_UNUSED   = 0,   /* slot empty -- no volume data */
    ADVFS_VDS_ACTIVE   = 1,   /* normal operation -- can allocate/deallocate */
    ADVFS_VDS_MISSING  = 2,   /* not found at mount (future: degraded mode) */
    ADVFS_VDS_DRAINING = 3,   /* extent migration in progress */
    ADVFS_VDS_REMOVING = 4,   /* drain complete, removal pending */
    ADVFS_VDS_ADDING   = 5,   /* Phase 4.3: online volume add in progress */
};
```

### 9.2 State Transitions

```
                    ┌──────────────────────────────────────┐
                    │                                      │
                    ▼                                      │
    ┌─────────┐   add_volume    ┌──────────┐              │
    │ UNUSED  │ ──────────────► │ ADDING   │              │
    │  (0)    │                 │  (5)     │              │
    └─────────┘                 └────┬─────┘              │
         ▲                          │ success             │
         │                          ▼                     │
         │                    ┌──────────┐                │
         │                    │ ACTIVE   │                │
         │                    │  (1)     │                │
         │                    └────┬─────┘                │
         │                         │ remove_volume        │
         │                         ▼                      │
         │                    ┌──────────┐                │
         │                    │ DRAINING │                │
         │                    │  (3)     │                │
         │                    └────┬─────┘                │
         │                         │ all extents migrated │
         │                         ▼                      │
         │                    ┌──────────┐                │
         └────────────────────│ REMOVING │                │
           domain root updated│  (4)     │                │
                              └──────────┘                │
                                                          │
    Mount-time (not found):                               │
    ┌─────────┐   volume absent   ┌──────────┐           │
    │ (mount) │ ─────────────────►│ MISSING  │───────────┘
    └─────────┘                   │  (2)     │  (future: recover)
                                  └──────────┘
```

### 9.3 Transition Details

**UNUSED to ADDING (ioctl add_volume):**
1. Caller provides block device path
2. ioctl formats the new device (fake superblock, RBMT, SBM, BMT)
3. State set to ADDING during format + domain root update
4. Held under `domain_lock` (level 5) to exclude concurrent operations

**ADDING to ACTIVE:**
1. Domain root page updated under FTX (`FTA_BS_VD_ADD_V1`)
2. `vd_count` incremented, `vol_member` entry written (state=ACTIVE)
3. SBM allocator initialized (`advfs_sbm_init`)
4. Volume available for extent allocation

**ACTIVE to DRAINING (ioctl remove_volume):**
1. **R7 TOCTOU fix:** state set to DRAINING **before** extent scan
2. While DRAINING: no new extent allocations on this volume
3. Extent migration: scan all files, reallocate extents off this volume
4. Each migration is its own FTX (`FTA_BS_XTNT_UPD_REC_V1`)

**DRAINING to REMOVING:**
1. All extents confirmed migrated (no file references this volume)
2. State set to REMOVING

**REMOVING to UNUSED:**
1. Domain root updated under FTX (`FTA_BS_VD_REMOVE_V1`)
2. `vd_count` decremented, `vol_member` entry zeroed
3. Block device closed (`bdev_file`)
4. SBM allocator destroyed
5. Slot marked UNUSED, available for reuse

### 9.4 Crash Safety

| Crash point | Recovery |
|------------|----------|
| During ADDING (before FTX commit) | Add never happened; device formatted but not in domain |
| During ADDING (after FTX commit) | Volume is in domain; mount rediscovers it |
| During DRAINING (mid-migration) | Volume still in domain; files may have extents on both volumes |
| During REMOVING (before FTX commit) | Volume still in domain; treated as ACTIVE on remount |
| During REMOVING (after FTX commit) | Volume removed from domain; its data is inaccessible |

### 9.5 Volume Stability and `advfs_extent_volume()`

The helper `advfs_extent_volume(sbi, vd_index)` returns a `struct
advfs_volume *` if the volume is in a usable state (`state != UNUSED`).
Callers in the I/O path use this to resolve extent records to their
owning volume.

**Phase 4.1 guarantee:** Volumes don't change after mount. All volume
pointers remain valid for the mount lifetime.

**Phase 4.3 guarantee:** DRAINING prevents new allocations but existing
extent reads remain valid. The volume's `bdev`, `io`, `sbm_tree`, and
`bmt_alloc_lock` remain valid until state reaches UNUSED.

---

## See Also

- `include/advfs/ods.h` — on-disk struct definitions
- `include/advfs/ods_validate.h` — `advfs_vol_attr_validate()`, `advfs_vol_member_validate()`
- `docs/10_ods/on_disk_layout.md` — physical layout of RBMT, BMT, SBM per volume
- `docs/40_design/filesystem_design.md` — how filesets consume domain storage
- `docs/40_design/ftx_transactions.md` — how SBM changes are made atomic
- `sys/advfs_linux/advfs_ioctl.c` — Linux kernel module volume add/remove implementation
