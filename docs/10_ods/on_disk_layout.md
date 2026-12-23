# AdvFS On-Disk Layout Reference

**Ground-truth header:** [`include/advfs/ods.h`](../../include/advfs/ods.h)
**Original OG definitions:** [`bs_ods.h`](../../src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h),
[`bs_public.h`](../../src/sys/external/gpl2/msfs/dist/msfs/bs_public.h)
**Validation functions:** [`include/advfs/ods_validate.h`](../../include/advfs/ods_validate.h)

All multi-byte fields are **little-endian** (Tru64/Alpha native).
All pages are **8192 bytes** (`ADVFS_PGSZ`).
All disk block addresses use **512-byte blocks** (`ADVFS_BS_BLKSIZE`).

---

## 1. Disk Block Map

Every AdvFS volume reserves the first 32 blocks (16 KiB):

```
Block    512B blks  Contents
-------  ---------  ---------------------------------------------------
  0-15      16      Disk label and UFS boot blocks (not used by AdvFS)
 16-19       4      Fake superblock page  (MSFS_FAKE_SB_BLK = 16)
 20-31      12      Unused (padding to 32-block boundary)
    32+              First AdvFS-usable block (MSFS_RESERVED_BLKS = 32)
```

**Constants** (all in `include/advfs/ods.h`):

```
MSFS_RESERVED_BLKS  = 32            first block AdvFS may allocate
MSFS_FAKE_SB_BLK    = 16            fake superblock block number
MSFS_MAGIC_OFFSET   = 1372          byte offset of magic within page
MSFS_MAGIC          = 0x11081953    AdvFS / MSFS magic value
ADVFS_DOMAIN_ROOT_OFF = 0           domain_root at byte 0 of fake-SB
ADVFS_VOL_MEMBER_TBL_OFF = 64       vol_member table at byte 64

ADVFS_PGSZ          = 8192          bytes per AdvFS page
ADVFS_PGSZ_IN_BLKS  = 16            512-byte blocks per page
ADVFS_BS_BLKSIZE    = 512           bytes per disk block
```

### Reserved Metadata Bitfiles (V4 — RBMT present, ods_version == 4)

RBMT page 0 starts at block 32. Its first cells hold pre-built mcells
for the seven reserved bitfiles (`BFM_RSVD_CELLS = 7`) plus one
extension slot at cell 27 (`RBMT_RSVD_CELL = BSPG_CELLS - 1`):

```
Cell  Enum (bfdBfMetaT)   Bitfile
----  ------------------  ------------------------------------------
   0  BFM_RBMT            Reserved Bitfile Metadata Table (RBMT)
   1  BFM_SBM             Storage BitMap
   2  BFM_BFSDIR          BitFile Set Directory (root tag dir)
   3  BFM_FTXLOG          FTX transaction log
   4  BFM_BMT             Bitfile Metadata Table (user files)
   5  BFM_MISC            Miscellaneous (owns the fake-SB page)
   6  BFM_RBMT_EXT        RBMT extension mcell
  27  RBMT_RSVD_CELL      Last cell; reserved for RBMT page chaining
```

### Reserved Metadata Bitfiles (V3 — no RBMT, ods_version == 3)

```
Cell  Enum (bfdBfMetaT_v3)  Bitfile
----  -------------------   ------------------------------------------
   0  BFM_BMT_V3            Bitfile Metadata Table (all files)
   1  BFM_SBM_V3            Storage BitMap
   2  BFM_BFSDIR_V3         BitFile Set Directory
   3  BFM_FTXLOG_V3         FTX transaction log
   4  BFM_BMT_EXT_V3        BMT extension overflow mcell
   5  BFM_MISC_V3           Miscellaneous (owns the fake-SB page)
```

`BFM_RSVD_CELLS_V3 = 6`.

---

## 2. Fake Superblock Page Layout

The fake superblock occupies the 8192-byte page starting at block 16.
It serves three purposes:

1. **Legacy compatibility** — the original AdvFS mount code (`bs_init.c`)
   writes `MSFS_MAGIC` at byte 1372 after `bzero()`-ing the entire page.
   Any tool that expects a UFS superblock will not misidentify this page.
2. **Domain anchor** — new images (created by this port's `mkfs`) write
   `advfs_domain_root_t` at byte 0 with a CRC32C integrity check.
3. **Volume membership table** — new images also write an array of
   `advfs_vol_member_t` records starting at byte 64.

```
Byte offset  Size    Contents
-----------  ------  -----------------------------------------------
          0      64  advfs_domain_root_t   (new port images only;
                     legacy Tru64 images have zeros here — see §4)
         64  1308*   advfs_vol_member_t[]  (32 bytes × vd_count;
                     up to 40 entries fit before the magic sentinel)
       1372       4  MSFS_MAGIC = 0x11081953  (all AdvFS images)
       1376    6816  zero-filled remainder
       8192         end of page

* (1372 - 64) / 32 = 40 entries maximum before colliding with magic
```

### Fake-SB Page Diagram

```
0         64        1372   1376                              8192
|         |         |      |                                 |
+----64B--+--1308B--+-4B---+----------6816B zero-fill--------+
|domain   |vol_mbr  |MAGIC | (zero)                         |
|root     |table[]  |      |                                 |
+---------+---------+------+---------------------------------+
  new only  new only  always
```

---

## 3. Structure: `advfs_domain_root_t` (64 bytes)

Defined in `include/advfs/ods.h` (spec_002). No OG equivalent.
Validated by `advfs_domain_root_validate()` in `ods_validate.h`.

```
Byte offset  Size  Field         Value / Notes
-----------  ----  ------------  ------------------------------------------
  0           4    magic         MSFS_MAGIC = 0x11081953 (little-endian)
  4           4    ods_version   ODS version: 3 or 4
  8           8    domain_id     advfs_domain_id_t (tv_sec, tv_usec)
 16          16    domain_uuid   advfs_uuid_t (RFC 4122, 16 raw bytes)
 32           4    rbmt_blk      First RBMT block = MSFS_RESERVED_BLKS (32)
 36           4    vd_count      Number of volumes at format time
 40           4    flags         Reserved; must be zero
 44          16    _rsvd[4]      Reserved; must be zero
 60           4    crc32c        CRC32C of bytes [0, 60)
```

**CRC32C** (Castagnoli, poly 0x82F63B78 reflected) covers bytes `[0, 60)`.
The crc32c field itself is NOT included in the checksum.

**Validation rules** (from `advfs_domain_root_validate()`):

```
magic == 0x00000000   => ADVFS_E_LEGACY_IMAGE  (bzero'd by Tru64 bs_init.c)
magic != MSFS_MAGIC   => ADVFS_E_BAD_MAGIC
ods_version not in [FIRST_VALID_FS_VERSION=3, LAST_VALID_FS_VERSION=4]
                      => ADVFS_E_BAD_VERSION
rbmt_blk != MSFS_RESERVED_BLKS (32)
                      => ADVFS_E_CORRUPT
CRC32C mismatch       => ADVFS_E_BAD_CHECKSUM
```

### Sub-structure: `advfs_domain_id_t` (8 bytes) — was `bsIdT`/`bfDomainIdT`

```
Byte offset  Size  Field    Notes
-----------  ----  -------  -----------------------------------------
  0           4    tv_sec   Seconds since Unix epoch (gettimeofday)
  4           4    tv_usec  Microseconds (gettimeofday)
```

Set once at domain creation time.  OG code comments: *"tmp - should be
real uuid"* (`bs_public.h`).  New domains use `domain_uuid` instead.

### Sub-structure: `advfs_uuid_t` (16 bytes)

RFC 4122 UUID stored as 16 raw bytes, **big-endian** byte order
(no host byte-swap applied):

```
Byte offset  Size  RFC 4122 field
-----------  ----  -------------------------
  0           4    time_low
  4           2    time_mid
  6           2    time_hi_and_version
  8           1    clk_seq_hi_res
  9           1    clk_seq_low
 10           6    node
```

---

## 4. Structure: `advfs_vol_member_t` (32 bytes)

Defined in `include/advfs/ods.h` (spec_003).
Was: subset of `bsVdParamsT` in `bs_public.h` (runtime-only fields omitted).

Stored as a table of `vd_count` entries at `ADVFS_VOL_MEMBER_TBL_OFF = 64`
within the fake-SB page. Indexed 0-based; entry `i` describes volume
with `vdIndex == i+1` (1-based).

```
Byte offset  Size  Field        Notes
-----------  ----  -----------  -----------------------------------------
  0           4    vdIndex      1-based volume index; [1, ADVFS_MAX_VDI=256]
  4           4    state        ADVFS_VD_* (see below)
  8           4    vdBlkCnt     Volume size in 512-byte blocks
 12           4    stgCluster   Blocks per storage bitmap bit (>= 1)
 16           8    vdMntId      advfs_domain_id_t recorded at last mount
 24           8    _rsvd[2]     Reserved; must be zero
```

**Volume state values** (from `ods.h`, matching `bsVdStatesT` in `bs_public.h`):

```
ADVFS_VD_VIRGIN      = 0   Being set up; not yet valid for use
ADVFS_VD_MOUNTED     = 1   Mounted, or left mounted (dirty)
ADVFS_VD_DISMOUNTED  = 2   Cleanly dismounted (clean)
ADVFS_VD_DMNT_INPROG = 3   Dual-mount in progress
ADVFS_VD_ZOMBIE      = 4   Being removed from domain
ADVFS_VD_STATE_MAX   = 4   Highest valid state value
```

**Validation rules** (from `advfs_vol_member_validate()`):

```
vdIndex == 0 or > ADVFS_MAX_VDI  => ADVFS_E_CORRUPT
state > ADVFS_VD_STATE_MAX        => ADVFS_E_CORRUPT
vdBlkCnt == 0                     => ADVFS_E_CORRUPT
stgCluster == 0                   => ADVFS_E_CORRUPT
vdBlkCnt > vol_size_blks          => ADVFS_E_SIZE_OVERFLOW
```

---

## 5. BMT (Basic Metadata Table)

The BMT stores per-file metadata in a three-level hierarchy:
**pages → cells (mcells) → records**.

In V4 domains the **RBMT** (Reserved BMT) at block 32 holds system
bitfile metadata; the ordinary **BMT** holds user-file metadata.
In V3 the single BMT serves both roles.

### 5.1 `advfs_bmt_page_t` (8192 bytes) — was `bsMPgT`

```
Byte offset  Size   Field           Notes
-----------  -----  --------------  ----------------------------------------
  0           4     nextfreeMCId    Next free mcell on this page (packed u32)
  4           4     nextFreePg      Next BMT page on the free-cell list
  8           4     freeMcellCnt    Free mcell count on this page
 12           4     pageId:27       This page's BMT page index (low 27 bits)
              (same) megaVersion:5  ODS version (high 5 bits; valid: 3 or 4)
 16        8176     bsMCA[28]       28 mcells × 292 bytes each
```

Total: 16 + 28 × 292 = **8192 bytes** (verified by `ADVFS_STATIC_ASSERT`).

`ADVFS_BSPG_CELLS = 28` — mcells per page (from `ods.h` comment: `(8192-16)/292`).

**Validation rules** (`advfs_bmt_page_validate()`):

```
megaVersion not in [3, 4]            => ADVFS_E_BAD_VERSION
freeMcellCnt > ADVFS_BSPG_CELLS (28) => ADVFS_E_CORRUPT
```

### 5.2 `advfs_mcell_t` (292 bytes) — was `bsMCT`/`bsMC`

One metadata cell; fixed 24-byte header followed by packed typed records.

```
Byte offset  Size   Field        Notes
-----------  -----  -----------  -----------------------------------------
  0           4     nextMCId     Next mcell in chain (advfs_mcell_id_t)
  4           2     nextVdIndex  Volume index of next mcell (1-based)
  6           2     linkSegment  0-based segment index within chain
  8           8     tag          advfs_tag_t: bitfile this cell belongs to
 16           8     bfSetTag     advfs_tag_t: tag of bitfile's fileset dir
 24         268     bsMR0[268]   Packed typed record bytes (ADVFS_BSC_R_SZ)
```

Total: 4+2+2+8+8+268 = **292 bytes**.

### 5.3 `advfs_mcell_id_t` (4 bytes) — was `bfMCIdT`

Packed page/cell address in a single `uint32_t`:

```
bits  [0: 4]  cell   Cell index within BMT page (0-based, 0..27)
bits  [5:31]  page   BMT page number
```

### 5.4 `advfs_tag_t` (8 bytes) — was `bfTagT`

```
Byte offset  Size  Field  Notes
-----------  ----  -----  --------------------------------------------------
  0           4    num    Tag number (1-based); sign bit set = reserved file
  4           4    seq    Sequence number; high bit (BS_TD_IN_USE=0x8000) set
                          when the tag slot is in use
```

### 5.5 `advfs_mcell_rec_t` (4 bytes) — was `bsMRT`

Record header preceding every typed payload inside `bsMR0[]`:

```
bits  [0:15]  bCnt     Byte count of the record body (NOT rounded up)
bits [16:23]  type     ADVFS_BSR_* record type code
bits [24:31]  version  Record-type version
```

Records align to 4-byte boundaries.  Advance to the next record header
by rounding `bCnt` up to the next multiple of 4 and adding 4 (header size).
A record with `type == ADVFS_BSR_NIL (0)` terminates the list.

### 5.6 BMT Record Type Codes

```
Code  Constant             Struct                    Description
----  -------------------  ------------------------  ----------------------
   0  ADVFS_BSR_NIL        —                         List terminator
   1  ADVFS_BSR_XTNTS      advfs_extent_rec_t        Primary extent map
   2  ADVFS_BSR_ATTR       bsBfAttrT (OG, not ported) Bitfile attributes
   3  ADVFS_BSR_VD_ATTR    advfs_vol_attr_t          Volume attributes
   4  ADVFS_BSR_DMN_ATTR   advfs_domain_attr_t       Permanent domain attrs
   5  ADVFS_BSR_XTRA_XTNTS bsXtraXtntRT (OG)         Extra extent records
  15  ADVFS_BSR_DMN_MATTR  advfs_domain_mattr_t      Mutable domain attrs
  23  ADVFS_BSR_MAX        —                         Highest defined code
```

---

## 6. Domain Root Discovery

Two discovery paths depending on whether the volume has a `domain_root`:

```
READ block MSFS_FAKE_SB_BLK (16), 8192 bytes into buf[]

PATH A — new-port image (domain_root present):
  1. Read advfs_domain_root_t at buf[0].
  2. Call advfs_domain_root_validate():
       magic == 0x00  => ADVFS_E_LEGACY_IMAGE => go to PATH B
       magic bad      => ADVFS_E_BAD_MAGIC (not AdvFS)
       version bad    => ADVFS_E_BAD_VERSION
       rbmt_blk != 32 => ADVFS_E_CORRUPT
       CRC32C bad     => ADVFS_E_BAD_CHECKSUM
  3. Read vol_member table: vd_count entries at buf[64].
       Validate each advfs_vol_member_t.
  4. Locate RBMT: read page at block domain_root.rbmt_blk (= 32).
  5. Parse RBMT page 0, cell BFM_RBMT (0):
       BSR_VD_ATTR   => advfs_vol_attr_t
       BSR_DMN_ATTR  => advfs_domain_attr_t  (bfSetDirTag)
       BSR_DMN_MATTR => advfs_domain_mattr_t (ftxLogTag, vdCnt)

PATH B — legacy Tru64 image (domain_root slot is all zeros):
  1. Check buf[MSFS_MAGIC_OFFSET] == MSFS_MAGIC; else not AdvFS.
  2. Locate RBMT/BMT: read page at block MSFS_RESERVED_BLKS (32).
  3. Parse RBMT/BMT page 0, cell 0, same as step 5 above.
  4. No vol_member table; build membership from BSR_VD_ATTR records.
```

### `advfs_vol_attr_t` (36 bytes) — was `bsVdAttrT`

Stored as `ADVFS_BSR_VD_ATTR` in RBMT/BMT cell 0.

```
Byte offset  Size  Field          Notes
-----------  ----  -------------  ------------------------------------------
  0           8    vdMntId        advfs_domain_id_t at last mount
  8           4    state          ADVFS_VD_* (see §4 for values)
 12           2    vdIndex        1-based volume index; [1, ADVFS_MAX_VDI=256]
 14           2    jays_new_field Reserved (see bs_ods.h)
 16           4    vdBlkCnt       Volume size in 512-byte blocks
 20           4    stgCluster     Blocks per SBM bit (see §9)
 24           4    maxPgSz        Largest page size on volume
 28           4    bmtXtntPgs     BMT pages allocated per extent
 32           4    serviceClass   Service class (serviceClassT)
```

**Validation rules** (`advfs_vol_attr_validate()`):

```
vdIndex == 0 or > ADVFS_MAX_VDI  => ADVFS_E_CORRUPT
vdBlkCnt == 0                     => ADVFS_E_CORRUPT
vdBlkCnt > vol_size_blks          => ADVFS_E_SIZE_OVERFLOW
```

### `advfs_domain_attr_t` (20 bytes) — was `bsDmnAttrT`

Stored as `ADVFS_BSR_DMN_ATTR` — permanent, immutable after creation.

```
Byte offset  Size  Field        Notes
-----------  ----  -----------  -------------------------------------------
  0           8    bfDomainId   advfs_domain_id_t: unique domain identifier
  8           4    maxVds       Maximum volume index
 12           8    bfSetDirTag  advfs_tag_t: root bitfile-set tag directory
```

### `advfs_domain_mattr_t` (48 bytes) — was `bsDmnMAttrT`

Stored as `ADVFS_BSR_DMN_MATTR` — mutable; only the copy with the
**highest `seqNum`** across all volumes is current (`lgr_switch_vol()`).

```
Byte offset  Size  Field            Notes
-----------  ----  ---------------  ----------------------------------------
  0           4    seqNum           Monotone counter; highest wins
  4           8    delPendingBfSet  advfs_tag_t: delete-pending list head
 12           4    uid              Domain owner (Tru64 uint32 uid_t)
 16           4    gid              Domain group (Tru64 uint32 gid_t)
 20           4    mode             Access permissions (Tru64 uint32 mode_t)
 24           2    vdCnt            Number of volumes in domain
 26           2    recoveryFailed   Non-zero: do not activate domain
 28           8    bfSetDirTag      advfs_tag_t: root tag directory
 36           8    ftxLogTag        advfs_tag_t: FTX log bitfile
 44           4    ftxLogPgs        FTX log size in pages
```

---

## 7. Fileset Enumeration

A **fileset** (bitfile-set) is a mountable subtree within a domain.
The root tag directory (located via `bfSetDirTag` in `BSR_DMN_ATTR`)
maps tag numbers to mcell addresses.  Cell 2 in the RBMT (`BFM_BFSDIR`)
holds the extent record for this bitfile.

Each fileset's mcell stores a `bsBfSetAttrT` record (`BSR_BFS_ATTR = 8`)
containing:

```
Field           Type           Notes
--------------  -------------  --------------------------------------------
bfSetId         bfSetIdT       Domain ID + tag pair (unique set identifier)
fragBfTag       bfTagT         Tag of frag bitfile (small-file fragments)
nextCloneSetTag bfTagT         Next fileset in clone list (NilBfTag if none)
origSetTag      bfTagT         For clones: parent fileset tag
state           uint16T        Fileset state
flags           uint16T        BFS_OD_* flags
cloneId         uint32T        0 = original; > 0 = clone
setName[32]     char[]         Null-terminated name (BS_SET_NAME_SZ = 32)
```

TODO: extract `bsBfSetAttrT` into `include/advfs/ods.h` as
`advfs_bfset_attr_t` (planned for a future spec task).

---

## 8. Tag Table and Tag-to-Mcell Resolution

Each fileset has a **tag directory** — a bitfile of `bsTDirPgT` pages
mapping tag numbers to `(vdIndex, mcell_id)` pairs.

### Tag Directory Page — `bsTDirPgT` (8192 bytes)

```
Byte offset  Size   Field      Notes
-----------  -----  ---------  -------------------------------------------
  0          16     tpPgHdr    Page header (bsTDirPgHdrT)
 16        8176     tMapA[]    1022 × bsTMapT (8 bytes each)
```

`BS_TD_TAGS_PG = (8192 - 16) / 8 = 1022` entries per page.

### Page Header — `bsTDirPgHdrT` (16 bytes)

```
Byte offset  Size  Field           Notes
-----------  ----  --------------  ----------------------------------------
  0           4    currPage        Page number of this page
  4           4    nextFreePage    Next page with free tmap slots
  8           2    nextFreeMap     Index of next free tmap (1-based)
 10           2    numAllocTMaps   Count of in-use tmaps
 12           2    numDeadTMaps    Count of permanently dead tmaps
 14           2    padding         —
```

### Tag Map Entry — `bsTMapT` (8 bytes)

A union of three overlapping interpretations:

```
In-use entry (seqNo & BS_TD_IN_USE != 0):
  Byte  Size  Field    Notes
  ----  ----  -------  -------------------------------------------------
   0    2     seqNo    Sequence number; bit 15 = BS_TD_IN_USE = 0x8000
   2    2     vdIndex  Volume index of the primary mcell
   4    4     bfMCId   Primary mcell ID (bfMCIdT: page:27 | cell:5)

Free-list entry (seqNo & BS_TD_IN_USE == 0):
   0    2     seqNo    Sequence number (in-use bit clear)
   2    2     unused   Padding
   4    4     nextMap  Next free tmap within page (0 = end of list)

Page-zero slot 0 only (tmap index 0 on page 0):
   0    4     freeList Head of cross-page free list (page number)
   4    4     unInitPg First uninitialized tag-directory page
```

**Dead slot:** when `seqNo == BS_TD_DEAD_SLOT (0x07FFF)` the slot is
permanently unavailable (sequence number would wrap).

### Tag-to-Mcell Resolution

```
Given: advfs_tag_t tag with fields .num and .seq

1. page_index = (tag.num - 1) / BS_TD_TAGS_PG
   slot_index = (tag.num - 1) % BS_TD_TAGS_PG   (0-based within page)

2. Read tag-directory page page_index.
   e = tMapA[slot_index]

3. Verify: e.seqNo & BS_TD_IN_USE (0x8000) != 0
           (e.seqNo & ~BS_TD_IN_USE) == (tag.seq & ~BS_TD_IN_USE)

4. primary_vd    = e.vdIndex
   primary_mcell = e.bfMCId  (page:27 | cell:5)

5. Read RBMT/BMT page primary_mcell.page on volume primary_vd.
   Access bsMCA[primary_mcell.cell].
```

---

## 9. Extent Map: Mcell → Physical Blocks

### `advfs_extent_rec_t` (74 bytes) — was `bsXtntRT`

Stored as `ADVFS_BSR_XTNTS` (code 1) in the **primary** mcell.

```
Byte offset  Size  Field          Notes
-----------  ----  -------------  -------------------------------------------
  0           4    type           ADVFS_BSXMT_APPEND=0, BSXMT_STRIPE=2
  4           4    chainVdIndex   Volume index of first extra-extents mcell
  8           4    chainMCId      advfs_mcell_id_t: first extra-extents mcell
 12           4    rsvd1          Reserved (stripe pass-through info)
 16           4    rsvd2          Reserved mcell ID
 20           4    blksPerPage    512-byte blocks per file page
 24           4    segmentSize    Stripe segment size in pages
 28           8    delLink        advfs_del_link_t: deferred-delete list
 36          18    delRst         advfs_del_rst_t: deletion restart state
 54          20    firstXtnt      advfs_prim_xt_t: 2-entry primary extent array
```

Total: **74 bytes**.

### `advfs_prim_xt_t` (20 bytes) — was `bfPrimXT`

Used only for reserved bitfiles (RBMT/BMT itself):

```
Byte offset  Size  Field      Notes
-----------  ----  ---------  -------------------------------------------
  0           2    mcellCnt   Total mcells in the extent chain
  2           2    xCnt       Valid entries in bsXA (1 or 2)
  4          16    bsXA[2]    Two advfs_extent_t descriptors
```

### `advfs_extent_t` (8 bytes) — was `bsXtntT`

One contiguous mapping from logical file pages to disk blocks:

```
Byte offset  Size  Field   Notes
-----------  ----  ------  -----------------------------------------------
  0           4    bfPage  First logical page of this run (0-based)
  4           4    vdBlk   First 512-byte disk block of this run

Special sentinel values for vdBlk:
  0xFFFFFFFF  ADVFS_XTNT_TERM       Terminates the previous run
  0xFFFFFFFE  ADVFS_PERM_HOLE_START Permanent hole in clone file (V4+)
```

### Extra Extent Records — `bsXtraXtntRT` (from `bs_ods.h`)

When `chainMCId` is non-nil, chained mcells contain `BSR_XTRA_XTNTS (5)`
records.  Each holds up to `BMT_XTRA_XTNTS = 32` extent descriptors:

```
Field        Notes
-----------  -------------------------------------------------
blksPerPage  Must match the primary record's blksPerPage
xCnt         Number of valid entries in bsXA (including terminator)
bsXA[32]     Array of bsXtntT / advfs_extent_t descriptors
```

`BMT_XTRA_XTNTS = (BSC_R_SZ - 2×sizeof(bsMRT) - 2×sizeof(uint16)) / sizeof(bsXtntT) = (268 - 8 - 4) / 8 = 32`.

### Physical Block Calculation

```
For adjacent extent entries i and i+1 where bsXA[i+1].vdBlk != XTNT_TERM:
  Logical pages covered: [bsXA[i].bfPage, bsXA[i+1].bfPage)
  Physical block for logical page P:
    disk_block = bsXA[i].vdBlk + (P - bsXA[i].bfPage) * ADVFS_PGSZ_IN_BLKS

ADVFS_PGSZ_IN_BLKS = 16  (8192 / 512)

Example:
  bsXA[0] = { bfPage=0,  vdBlk=64  }   -> pages 0..9 map to blocks 64..223
  bsXA[1] = { bfPage=10, vdBlk=512 }   -> pages 10..N map to blocks 512..
  bsXA[2] = { bfPage=N+1,vdBlk=0xFFFFFFFF } -> terminator
```

### Extent Walk Pseudocode

```
rec = find_record(mcell, ADVFS_BSR_XTNTS)   /* advfs_extent_rec_t */

/* For reserved files: extents in rec.firstXtnt */
for i in 0 .. rec.firstXtnt.xCnt - 2:
    map pages [bsXA[i].bfPage, bsXA[i+1].bfPage) to disk

/* For all files: chain of extra-extent mcells */
vd  = rec.chainVdIndex
mid = rec.chainMCId
while mid != nil:
    mcell = read_mcell(vd, mid)
    xrec  = find_record(mcell, ADVFS_BSR_XTRA_XTNTS)
    for i in 0 .. xrec.xCnt - 2:
        map pages [bsXA[i].bfPage, bsXA[i+1].bfPage) to disk
    vd  = mcell.nextVdIndex
    mid = mcell.nextMCId
```

---

## 10. Free Space Structures (SBM)

The Storage BitMap (SBM) tracks allocated and free 512-byte blocks on
each volume.  It is stored as a reserved bitfile (`BFM_SBM`, cell 1 on
RBMT page 0).

### `bsStgBmT` — SBM page (8192 bytes, from `bs_ods.h`)

```
Byte offset  Size   Field           Notes
-----------  -----  --------------- -----------------------------------------
  0           4     lgSqNm          Log sequence number (crash-recovery sync)
  4           4     xor             XOR of all mapInt[] words (V4+)
  8        8184     mapInt[2046]    Bitmap: one uint32_t per 32 clusters
```

`SBM_LONGS_PG = (8192 - 8) / 4 = 2046`
`SBM_BITS_PG  = 2046 × 32 = 65472` bits per page

**Bit semantics:**
- Bit **clear (0)** = cluster is free.
- Bit **set (1)** = cluster is allocated.

**Cluster size:** `advfs_vol_attr_t.stgCluster` blocks per bit.  For most
volumes `stgCluster = 1` (one bit = one 512-byte block).

**Bit addressing:**

```
cluster_number = disk_block / stgCluster
page_index     = cluster_number / SBM_BITS_PG (65472)
bit_within_pg  = cluster_number % SBM_BITS_PG
long_index     = bit_within_pg / 32
bit_index      = bit_within_pg % 32
allocated      = (mapInt[long_index] >> bit_index) & 1
```

**`xor` field** (V4+, `FIRST_VALID_SBM_XOR_VERSION = 4`): XOR of all
`mapInt[]` words, maintained under FTX transaction control as a simple
integrity check.

---

## 11. Journal/Log Location and Clean/Dirty Marker

### Log Location

The FTX transaction log is a reserved bitfile located by two equivalent
paths:

1. RBMT page 0, cell `BFM_FTXLOG (3)`, `ADVFS_BSR_XTNTS` record.
2. `advfs_domain_mattr_t.ftxLogTag` resolved through the tag directory.

Log size: `advfs_domain_mattr_t.ftxLogPgs` pages.

### Log Page — `logPgT` (8192 bytes, from `bs_ods.h`)

```
Byte offset  Size   Field   Notes
-----------  -----  ------  -------------------------------------------
  0          32     hdr     Log page header (logPgHdrT)
 32        8088     data[]  Log records (2022 × uint32_t words)
8120         72     trlr    Log page trailer (logPgTrlrT)
```

`DATA_WORDS_PG = roundup(8192 - sizeof(logPgHdrT) - sizeof(logPgTrlrT), 4) / 4`

### Log Page Header — `logPgHdrT` (32 bytes)

```
Byte offset  Size  Field        Notes
-----------  ----  -----------  ------------------------------------------
  0           4    thisPageLSN  LSN of first log record on this page
  4           4    pgType       bfdBfMetaT page-type identifier
  8           8    dmnId        bfDomainIdT domain identifier
 16           2    pgSafe       Non-zero: page is in safe (stable) format
 18           2    chkBit       Alternating bit; detects partial writes
 20           2    curLastRec   Word offset of last record on this page
 22           2    prevLastRec  Word offset of last record on previous page
 24           8    firstLogRec  logRecAddrT: address of first log record
```

### Log Record Address — `logRecAddrT` (8 bytes)

```
Byte offset  Size  Field   Notes
-----------  ----  ------  -----------------------------------------------
  0           2    page    Log page number of the record
  2           2    offset  Word offset within the page
  4           4    lsn     advfs_lsn_t: log sequence number
```

### `advfs_lsn_t` (4 bytes) — was `lsnT`

```
Byte offset  Size  Field  Notes
-----------  ----  -----  --------------------------
  0           4    num    LSN value; incremented by 2
```

### Log Page Trailer — `logPgTrlrT` (72 bytes)

```
Byte offset  Size  Field               Notes
-----------  ----  ------------------  --------------------------------------
  0          60    lsnOverwriteVal[15] Per-block values overwritten by
                                       lgr_make_pg_safe(); restored by
                                       lgr_restore_pg() on recovery
 60           4    pgType              bfdBfMetaT page-type identifier
 64           8    dmnId               bfDomainIdT domain identifier
```

`ADVFS_PGSZ_IN_BLKS - 1 = 15` blocks (all but the first block of the page).

### Clean/Dirty Marker

The **volume clean/dirty state** is in `advfs_vol_attr_t.state` (§6):

```
ADVFS_VD_DISMOUNTED (2)  clean — volume was unmounted gracefully
ADVFS_VD_MOUNTED    (1)  dirty — volume crashed or was not unmounted
```

On mount, crash recovery must run if any volume's state is not
`ADVFS_VD_DISMOUNTED`.  For V4 domains crash recovery always runs
(`FIRST_ALWAYS_RUN_RECOVERY_VERSION = 4`).

The **domain activation guard** `advfs_domain_mattr_t.recoveryFailed`
is non-zero if a previous recovery attempt failed; the domain must not
be activated in this state.

---

## 12. On-Disk Version Compatibility Matrix

```
Version  Introduced    Key changes vs previous version
-------  ------------  -------------------------------------------------------
  1      (field test)  Internal only; never shipped
  2      AdvFS V1/V2   First production release
  3      AdvFS V3      Frag bitfile format change; no RBMT
  4      AdvFS V5      RBMT, large (8-byte) quotas, permanent holes in clones,
                       extents in primary mcell, directory indexing,
                       numbered property lists, SBM XOR field,
                       65533 subdirectory limit, always-run recovery
```

**Supported by this port:** `FIRST_VALID_FS_VERSION = 3` through
`LAST_VALID_FS_VERSION = 4`.  Versions 1 and 2 are **not supported**.

### V3 vs V4 Feature Table

```
Feature                              V3     V4     Constant
-----------------------------------  -----  -----  ---------------------------
RBMT (reserved BMT at block 32)      No     Yes    FIRST_RBMT_VERSION=4
Large (8-byte) quotas                No     Yes    FIRST_LARGE_QUOTAS_VERSION=4
Permanent holes in clone extents     No     Yes    FIRST_PERM_HOLE_XTNTS_VERSION=4
Extents in primary mcell             No     Yes    FIRST_XTNT_IN_PRIM_MCELL_VERSION=4
Directory indexing                   No     Yes    FIRST_INDEXED_DIRECTORIES_VERSION=4
Numbered property lists              No     Yes    FIRST_NUMBERED_PROPLIST_VERSION=4
SBM XOR field (transactional)        No     Yes    FIRST_VALID_SBM_XOR_VERSION=4
65533 subdirectory limit             No     Yes    FIRST_64K_LINK_MAX_VERSION=4
Always run crash recovery on mount   No     Yes    FIRST_ALWAYS_RUN_RECOVERY_VERSION=4
BFM_RSVD_CELLS (reserved cells)       6      7     —
```

### V3 Structural Differences

- No RBMT: `BFM_BMT_V3` at block 32 serves as both reserved and user
  metadata table.
- Reserved cell assignments use `bfdBfMetaT_v3` enum values (§1).
- `BFM_BMT_EXT_V3` (cell 4) is the BMT extension mcell; there is no
  `BFM_RBMT_EXT`.
- Detection: `advfs_bmt_page_t.megaVersion == 3` on the first page.

---

## Appendix: Struct Size Reference

All sizes verified by `ADVFS_STATIC_ASSERT` in `include/advfs/ods.h`:

```
Struct                   Bytes  OG type (bs_ods.h / bs_public.h)
-----------------------  -----  ------------------------------------
advfs_mcell_id_t             4  bfMCIdT
advfs_tag_t                  8  bfTagT
advfs_domain_id_t            8  bfDomainIdT / bsIdT
advfs_lsn_t                  4  lsnT
advfs_uuid_t                16  (new; no OG equivalent)
advfs_domain_root_t         64  (new; no OG equivalent)
advfs_vol_member_t          32  subset of bsVdParamsT
advfs_mcell_rec_t            4  bsMRT
advfs_mcell_t              292  bsMCT / bsMC
advfs_bmt_page_t          8192  bsMPgT
advfs_vol_attr_t            36  bsVdAttrT
advfs_domain_attr_t         20  bsDmnAttrT
advfs_domain_mattr_t        48  bsDmnMAttrT
advfs_extent_t               8  bsXtntT
advfs_del_link_t             8  delLinkT
advfs_del_rst_t             18  delRstT
advfs_prim_xt_t             20  bfPrimXT
advfs_extent_rec_t          74  bsXtntRT
```
