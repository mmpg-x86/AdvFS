# AdvFS Tag Directory On-Disk Structures

The tag directory is AdvFS's equivalent of a Unix inode table.  Every fileset
has one tag directory bitfile.  Each slot in that bitfile maps a **tag number**
(the AdvFS analogue of an inode number) to the primary BMT mcell that holds the
file's metadata.

All definitions live in
[include/advfs/ods.h](../../../include/advfs/ods.h).
Extent arithmetic helpers live in
[include/advfs/ods_extent.h](../../../include/advfs/ods_extent.h).
Original Tru64/HP-UX names are in
[bs_ods.h](../../../src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h).

All fields are **little-endian** (native Tru64/Alpha byte order).
On big-endian hosts use `ADVFS_R32()` / `ADVFS_W32()` from `ods_endian.h`.

---

## 1. Tag directory overview

```
Tag number 42, fileset F
========================

Tag directory bitfile (one per fileset)
    page  = 42 / ADVFS_TD_TAGS_PG   = 42 / 1022 = 0
    slot  = 42 % ADVFS_TD_TAGS_PG   = 42 % 1022 = 42

page 0 (8192 bytes)
+---------------------------+
| advfs_tdir_pg_hdr_t (16B) |  currPage, nextFreePage, nextFreeMap, ...
+---------------------------+
| slot 0: anchor            |  page 0, slot 0 ONLY: global free-list anchor
| slot 1: tag 1             |  advfs_tag_record_t (8 bytes each)
| slot 2: tag 2             |
| ...                       |
| slot 42: tag 42           |  -> vdIndex=1, bfMCId={page=7, cell=3}
| ...                       |
| slot 1021: tag 1021       |
+---------------------------+

page 1 covers tags 1022–2043, page 2 covers 2044–3065, ...
```

**Tag number 0 does not exist.**  The slot at page 0, slot 0 is permanently
reserved as the free-list anchor (`u.anchor`).  Tags are 1-based.

A **nil tag** is represented as `{num=0, seq=0}` in `advfs_tag_t`; it is used
as a chain terminator everywhere tags are linked (e.g., `nextCloneSetTag` in
`advfs_fileset_entry_t`).

---

## 2. advfs_tag_record_t  (8 bytes)

**Original name:** `bsTMapT` in `bs_ods.h`

One slot in a tag directory page.  The struct is a union with three
interpretations distinguished by context:

```
Interpretation   When active
--------------   -----------
u.anchor         Page 0, slot 0 only; global free-list anchor
u.free_slot      ADVFS_TD_IN_USE bit clear in seqNo; slot on free list
u.inuse          ADVFS_TD_IN_USE bit set  in seqNo; live tag
```

### 2.1 Union layout

```
Byte offset  Size  Field           Type            Description
-----------  ----  -----           ----            -----------
--- u.anchor (page 0, slot 0 only) ---
0            4     freeListHead    uint32_t        First free slot, 1-based (0=none)
4            4     unInitPg        uint32_t        First never-initialised page number

--- u.free_slot (ADVFS_TD_IN_USE clear) ---
0            2     seqNo           uint16_t        Sequence number (IN_USE bit clear)
2            2     _pad            uint16_t        Unused; must be zero
4            4     nextFreeMap     uint32_t        Next free slot in this page, 1-based

--- u.inuse (ADVFS_TD_IN_USE set) ---
0            2     seqNo           uint16_t        Sequence number | ADVFS_TD_IN_USE
2            2     vdIndex         uint16_t        Volume index of primary mcell, 1-based
4            4     bfMCId          advfs_mcell_id_t  Primary mcell id {cell:5, page:27}
```

`seqNo` occupies the same two bytes in all three interpretations.  The high bit
(`ADVFS_TD_IN_USE`, 0x8000) is the discriminant between `u.inuse` and
`u.free_slot`.  The anchor at page 0 / slot 0 has no meaningful `seqNo`.

### 2.2 Layout diagram

```
         0       2       4               8
anchor:  +-------+-------+---------------+
         |freeListHead(4)|  unInitPg (4) |
         +-------+-------+---------------+

free:    +---+---+-------+---------------+
         |seqNo  | _pad  | nextFreeMap(4)|
         | (2)   |  (2)  |               |
         +---+---+-------+---------------+

inuse:   +---+---+-------+---------------+
         |seqNo  |vdIndex|  bfMCId (4)   |
         | (2)   |  (2)  |{cell:5,page:27|
         +---+---+-------+---------------+
```

### 2.3 Slot state constants

```
Constant               Value   Description
--------               -----   -----------
ADVFS_TD_IN_USE        0x8000  High bit of seqNo: slot is in-use
ADVFS_TD_DEAD_SLOT     0x7FFF  seqNo value (with IN_USE clear) marking a
                               permanently dead slot; never reusable
```

A slot becomes permanently dead when its sequence number wraps to 0x7FFF.
The four-tuple `<domain_id, fileset_tag, tag.num, seqNo>` must be globally
unique for all time, enforced by retiring wrapped slots.

### 2.4 Free-list mechanics

The free-list is a two-level structure:

1. **Page level:** `advfs_tdir_pg_hdr_t.nextFreePage` chains pages that have
   at least one free slot.
2. **Slot level within a page:** `advfs_tdir_pg_hdr_t.nextFreeMap` is the
   1-based slot index of the first free slot in this page.
   Each free slot's `u.free_slot.nextFreeMap` points to the next free slot
   within the same page (0 = end of list).
3. **Global anchor:** `u.anchor` in page 0 / slot 0 records `freeListHead`
   (the 1-based slot index of the globally first free slot, 0 = tag dir full)
   and `unInitPg` (the first page that has never been written; pages beyond
   `unInitPg - 1` must be allocated before use).

Growth policy: when `unInitPg` is reached, the tag directory is extended by
`ADVFS_TD_XPND_PGS` (8) pages at a time.

### 2.5 Tag-to-location mapping

```c
uint32_t page = tag.num / ADVFS_TD_TAGS_PG;   /* 0-based page index */
uint32_t slot = tag.num % ADVFS_TD_TAGS_PG;   /* 0-based slot index */
```

Slot 0 of page 0 is always the anchor; slot 0 of any other page corresponds
to tag `page * ADVFS_TD_TAGS_PG`.

---

## 3. advfs_tdir_pg_hdr_t  (16 bytes)

**Original name:** `bsTDirPgHdrT` in `bs_ods.h`

Precedes the slot array on every tag directory page.

### 3.1 Field table

```
Byte offset  Size  Field           Type      Description
-----------  ----  -----           ----      -----------
0            4     currPage        uint32_t  0-based page number of this page
4            4     nextFreePage    uint32_t  Next page with free slots (0 = none)
8            2     nextFreeMap     uint16_t  Next free slot index, 1-based (0 = page full)
10           2     numAllocTMaps   uint16_t  Allocated slot count (in-use + dead; never decreases)
12           2     numDeadTMaps    uint16_t  Permanently dead slot count
14           2     _pad            uint16_t  Reserved; must be zero
```

**Total: 16 bytes.**

### 3.2 Layout diagram

```
 0               4               8      10      12      14      16
 +---------------+---------------+-------+-------+-------+-------+
 |  currPage (4) |nextFreePage(4)|next   |numAlloc|numDead| _pad |
 |               |               |FreeMap| TMaps  | TMaps |  (2) |
 |               |               |  (2)  |  (2)   |  (2)  |      |
 +---------------+---------------+-------+-------+-------+-------+
```

### 3.3 Field semantics

`currPage` is redundant (the page's position is known from its offset in the
bitfile) but is validated on read: if `currPage` does not match the expected
page number the page is corrupt.

`nextFreeMap` is a 1-based index into the `tMapA[]` array; value 0 means the
page is full.  The per-page free-slot list is threaded through
`advfs_tag_record_t.u.free_slot.nextFreeMap`.

`numAllocTMaps` counts all slots that have ever been allocated (in-use + dead).
It never decreases.  It saturates at `ADVFS_TD_TAGS_PG` (1022).

`numDeadTMaps` counts permanently dead slots (`seqNo == ADVFS_TD_DEAD_SLOT`
with `ADVFS_TD_IN_USE` clear).  When `numDeadTMaps == numAllocTMaps` the page
holds no live tags and could be reclaimed (the original code does not implement
page reclamation).

### 3.4 Validation

`advfs_tdir_pg_hdr_validate()` in `ods_validate.h` checks:

```
Check                                            Error on failure
-----                                            ----------------
Pointer non-NULL                                 ADVFS_E_CORRUPT
nextFreeMap <= ADVFS_TD_TAGS_PG (0 is valid)    ADVFS_E_CORRUPT
numAllocTMaps <= ADVFS_TD_TAGS_PG               ADVFS_E_CORRUPT
numDeadTMaps <= numAllocTMaps                   ADVFS_E_CORRUPT
```

---

## 4. advfs_tdir_pg_t  (8192 bytes)

**Original name:** `bsTDirPgT` in `bs_ods.h`

One complete tag directory page: a 16-byte header followed by 1022 tag record
slots.

### 4.1 Field table

```
Byte offset  Size   Field    Type                   Description
-----------  ----   -----    ----                   -----------
0            16     tpPgHdr  advfs_tdir_pg_hdr_t    Page header
16           8176   tMapA    advfs_tag_record_t[1022] Tag record slots
```

**Total: 8192 bytes.**  Derivation:
```
ADVFS_TD_TAGS_PG = (ADVFS_PGSZ - sizeof(advfs_tdir_pg_hdr_t))
                       / sizeof(advfs_tag_record_t)
                 = (8192 - 16) / 8
                 = 8176 / 8
                 = 1022
```

### 4.2 Layout diagram

```
Offset 0                                             8191
+--------------------+--------------------------------+
|advfs_tdir_pg_hdr_t |  tMapA[1022]                  |
|     (16 bytes)     |  1022 x advfs_tag_record_t     |
|                    |       (8 bytes each)            |
|currPage|nextFreePg |slot 0  slot 1  ... slot 1021   |
| (4)    |    (4)    | anchor | tag 1 | ... | tag 1021 |
|nxtFree |numAlloc  .|        |       |     |          |
|Map (2) |TMaps (2) .|        |       |     |          |
|numDead | _pad (2) .|        |       |     |          |
| (2)    |           |        |       |     |          |
+--------+-----------+--------+-------+-----+----------+
```

### 4.3 Page 0 special case

Page 0 is the only page where slot 0 is the global free-list anchor.  On all
other pages, slot 0 corresponds to a real tag (`tag.num = page * 1022`).

Page 0 is always the first page allocated when a tag directory bitfile is
created.  `mkfs` initialises page 0 with:
- `tpPgHdr.currPage = 0`
- `tpPgHdr.nextFreePage = 0` (no other pages yet)
- `tpPgHdr.nextFreeMap = 1` (slot 1 is the first allocatable slot)
- `tpPgHdr.numAllocTMaps = 0`
- `tpPgHdr.numDeadTMaps = 0`
- `tMapA[0].u.anchor.freeListHead = 1` (first free slot is slot 1)
- `tMapA[0].u.anchor.unInitPg = 1` (only page 0 exists)
- All other slots zero-initialised (treated as free, `seqNo = 0`)

### 4.4 Tag allocation algorithm (summary)

```
1. Read page 0 anchor: freeListHead gives the first free slot (0 = dir full).
2. If freeListHead == 0, extend the tag directory by ADVFS_TD_XPND_PGS pages
   and update unInitPg; new slots become available.
3. Load the page containing the free slot.
4. Confirm tpPgHdr.nextFreeMap matches the expected slot.
5. Claim the slot: set seqNo |= ADVFS_TD_IN_USE, fill vdIndex and bfMCId.
6. Update tpPgHdr.nextFreeMap to slot.u.free_slot.nextFreeMap.
7. Increment tpPgHdr.numAllocTMaps.
8. Update page 0 anchor.freeListHead to the next free slot.
```

All steps above are performed inside a single FTX transaction; see
`FTA_BS_TAG_WRITE_V1` and `FTA_BS_TAG_EXTEND_TAGDIR_V1` in `ftx_agents.h`.

---

## 5. Extent lookup helper (ods_extent.h)

**File:** [`include/advfs/ods_extent.h`](../../../include/advfs/ods_extent.h)

`ods_extent.h` provides a pure-C inline helper for translating a logical page
number to a disk block number using the extent arrays stored in BMT records.

### 5.1 Extent record types

The AdvFS extent model uses two BMT record types:

```
Record type        Constant             Max extents per record
-----------        --------             ----------------------
Primary (XTNTS)    ADVFS_BSR_XTNTS=1   2 (advfs_prim_xt_t, in advfs_extent_rec_t)
Extra   (XTRA)     ADVFS_BSR_XTRA_XTNTS=5   32 (bsXtraXtntRT, BMT_XTRA_XTNTS=32)
```

`BMT_XTRA_XTNTS` = 32 is computed from the available mcell record space:
```
(BSC_R_SZ - 2*sizeof(bsMRT) - 2*sizeof(uint16T)) / sizeof(bsXtntT)
= (268 - 8 - 4) / 8 = 32
```

Each extent record contains a flat array of `advfs_extent_t` entries.  The
last entry in the array is always a **terminator** with `vdBlk ==
ADVFS_XTNT_TERM` (0xFFFFFFFF); it marks the end of the array and is not itself
a valid mapping.

For files with more than 2 extents, the primary record's `chainMCId` /
`chainVdIndex` links to an extra-extent mcell.  Extra mcells form a singly-
linked chain, each terminated by a nil `chainMCId`.

### 5.2 advfs_extent_t recap

```
Byte offset  Size  Field    Type      Description
-----------  ----  -----    ----      -----------
0            4     bfPage   uint32_t  First logical page of this run (0-based)
4            4     vdBlk    uint32_t  First 512-byte disk block of this run
```

Special `vdBlk` sentinel values:

```
Value              Constant               Meaning
-----------------  --------               -------
0xFFFFFFFF         ADVFS_XTNT_TERM        End-of-array terminator; preceding run ends here
0xFFFFFFFE         ADVFS_PERM_HOLE_START  Permanent hole (clone file, ODS v4+)
```

### 5.3 advfs_extent_lookup()

```c
static inline uint32_t
advfs_extent_lookup(const advfs_extent_t *xtnt, uint32_t cnt, uint32_t pg);
```

Translates logical page `pg` to a disk block number using the extent array
`xtnt[0..cnt-1]`.

**Parameters:**

```
xtnt   Pointer to the extent array from the BMT record.
       The last entry must be a terminator (vdBlk == ADVFS_XTNT_TERM).
cnt    Number of entries in the array including the terminator.
       Read from advfs_prim_xt_t.xCnt or bsXtraXtntRT.xCnt.
       Must be >= 2 (at least one real extent + one terminator).
pg     Logical page number to translate.
```

**Return value:**

```
Return value          Meaning
------------          -------
disk block number     Page pg maps to this 512-byte block; block is the
                      first block of the run; add (pg - xtnt[i].bfPage)
                      * ADVFS_PGSZ_IN_BLKS to get pg's exact block.
ADVFS_PERM_HOLE_START Permanent hole; page exists in extent map but has
                      no physical storage (clone-only; ODS v4+).
ADVFS_XTNT_TERM       Page pg is not mapped by this extent array (either
                      xtnt is NULL, cnt < 2, or pg is beyond the last run).
```

**Algorithm:**  Linear scan from `xtnt[0]` to `xtnt[cnt-2]` (the entry before
the terminator).  Entry `i` covers logical pages `[xtnt[i].bfPage,
xtnt[i+1].bfPage)`.  If `pg` falls in that half-open interval the block is:

```
xtnt[i].vdBlk + (pg - xtnt[i].bfPage) * ADVFS_PGSZ_IN_BLKS
```

Holes and terminators within the array (`ADVFS_XTNT_TERM` or
`ADVFS_PERM_HOLE_START` in `xtnt[i].vdBlk`) are returned unchanged.

**Caller responsibilities:**
- Validate `cnt` from the record header before calling; do not trust the
  on-disk value directly.
- Call once per extent chain segment; walk the chain (`chainMCId`) if the
  first segment returns `ADVFS_XTNT_TERM` and there are further segments.
- The lookup only covers the single array passed; chaining across mcells is
  the caller's responsibility.

**Example — two-extent file:**

```
advfs_extent_t xtnt[3] = {
    { .bfPage = 0,  .vdBlk = 1024 },   /* pages 0-4 -> blocks 1024-1103 */
    { .bfPage = 5,  .vdBlk = 2048 },   /* pages 5-9 -> blocks 2048-2127 */
    { .bfPage = 10, .vdBlk = ADVFS_XTNT_TERM },  /* terminator */
};
advfs_extent_lookup(xtnt, 3, 6);
    -> 2048 + (6 - 5) * 16 = 2064   (block 2064)
advfs_extent_lookup(xtnt, 3, 11);
    -> ADVFS_XTNT_TERM               (not mapped)
```

---

## 6. Tag number to mcell: end-to-end lookup

The following sequence resolves a tag to its on-disk metadata:

```
Input: advfs_tag_t tag = { .num = N, .seq = S }
       (fileset's tag directory bitfile handle)

1. Compute page and slot:
       page = N / ADVFS_TD_TAGS_PG       (= N / 1022)
       slot = N % ADVFS_TD_TAGS_PG       (= N % 1022)

2. Read page `page` of the tag directory bitfile.
   Call advfs_tdir_pg_hdr_validate(&pg->tpPgHdr).
   Confirm pg->tpPgHdr.currPage == page.

3. Load slot: r = &pg->tMapA[slot]

4. Check r->u.inuse.seqNo & ADVFS_TD_IN_USE != 0
      (slot must be in-use)
   Check (r->u.inuse.seqNo & ~ADVFS_TD_IN_USE) == (S & ~ADVFS_TD_IN_USE)
      (sequence number must match)
   Call advfs_tag_record_validate(r).

5. Extract:
       vdIndex = r->u.inuse.vdIndex       (1-based volume index)
       bfMCId  = r->u.inuse.bfMCId       {cell:5, page:27}

6. Load BMT page bfMCId.page from volume vdIndex.
   Scan mcells: bsMCA[bfMCId.cell] is the primary mcell.

7. Scan the mcell's bsMR0[] record chain for the desired BSR_* record.
```

---

## 7. Validation summary

```
Function                          Header             Validates
--------                          ------             ---------
advfs_tag_record_validate()       ods_validate.h     In-use slot: IN_USE bit set,
                                                     vdIndex in [1, 256]
advfs_tdir_pg_hdr_validate()      ods_validate.h     nextFreeMap <= 1022,
                                                     numAllocTMaps <= 1022,
                                                     numDeadTMaps <= numAllocTMaps
```

Note: `advfs_tdir_pg_t` has no separate validate function.  Validate the header
first with `advfs_tdir_pg_hdr_validate()`, then validate individual slots with
`advfs_tag_record_validate()` as needed.

---

## 8. C type reference

```c
/* include/advfs/ods.h — spec_005 */

/* Slot state flags */
#define ADVFS_TD_IN_USE    0x8000U   /* seqNo high bit: slot is in-use    */
#define ADVFS_TD_DEAD_SLOT 0x7FFFU   /* seqNo of permanently dead slot    */
#define ADVFS_TD_XPND_PGS  8         /* pages added per tag dir expansion  */
#define ADVFS_TD_TAGS_PG   1022U     /* slots per tag directory page       */

typedef struct advfs_tag_record {
    union {
        struct {
            uint32_t freeListHead; /* off 0: first free slot, 1-based     */
            uint32_t unInitPg;     /* off 4: first uninitialised page      */
        } anchor;                  /* page 0, slot 0 only                  */
        struct {
            uint16_t seqNo;        /* off 0: sequence number               */
            uint16_t _pad;         /* off 2: unused                        */
            uint32_t nextFreeMap;  /* off 4: next free slot in page, 1-based */
        } free_slot;               /* ADVFS_TD_IN_USE bit clear             */
        struct {
            uint16_t         seqNo;    /* off 0: seqNo | IN_USE            */
            uint16_t         vdIndex;  /* off 2: volume index, 1-based     */
            advfs_mcell_id_t bfMCId;   /* off 4: primary mcell id          */
        } inuse;                   /* ADVFS_TD_IN_USE bit set               */
    } u;
} __attribute__((packed)) advfs_tag_record_t;   /* 8 bytes */

typedef struct advfs_tdir_pg_hdr {
    uint32_t currPage;      /* off  0: this page's number                   */
    uint32_t nextFreePage;  /* off  4: next page with free slots            */
    uint16_t nextFreeMap;   /* off  8: next free slot, 1-based (0=full)     */
    uint16_t numAllocTMaps; /* off 10: allocated slot count                 */
    uint16_t numDeadTMaps;  /* off 12: dead slot count                      */
    uint16_t _pad;          /* off 14: reserved                             */
} __attribute__((packed)) advfs_tdir_pg_hdr_t;  /* 16 bytes */

typedef struct advfs_tdir_pg {
    advfs_tdir_pg_hdr_t  tpPgHdr;              /* off    0: page header    */
    advfs_tag_record_t   tMapA[ADVFS_TD_TAGS_PG]; /* off 16: 1022 slots   */
} __attribute__((packed)) advfs_tdir_pg_t;      /* 8192 bytes */
```

```c
/* include/advfs/ods_extent.h — spec_005 */

static inline uint32_t
advfs_extent_lookup(const advfs_extent_t *xtnt, uint32_t cnt, uint32_t pg);
/* Returns disk block, ADVFS_PERM_HOLE_START, or ADVFS_XTNT_TERM. */
```

---

## 9. Source cross-reference

| This port                     | Original source                            |
|-------------------------------|--------------------------------------------|
| `advfs_tag_record_t`          | `bsTMapT` in `bs_ods.h:868`                |
| `ADVFS_TD_IN_USE`             | `BS_TD_IN_USE` in `bs_ods.h:909`           |
| `ADVFS_TD_DEAD_SLOT`          | `BS_TD_DEAD_SLOT` in `bs_ods.h:914`        |
| `ADVFS_TD_XPND_PGS`           | `BS_TD_XPND_PGS` in `bs_ods.h:919`         |
| `advfs_tdir_pg_hdr_t`         | `bsTDirPgHdrT` in `bs_ods.h:924`           |
| `ADVFS_TD_TAGS_PG`            | `BS_TD_TAGS_PG` in `bs_ods.h:933`          |
| `advfs_tdir_pg_t`             | `bsTDirPgT` in `bs_ods.h:935`              |
| `advfs_extent_lookup()`       | `bs_map_bf()` / `imm_get_xtnt_map()` core  |
| `FTA_BS_TAG_WRITE_V1`         | `FTA_BS_TAG_WRITE_V1 = 40` in `ftx_agents.h` |
| `FTA_BS_TAG_EXTEND_TAGDIR_V1` | `FTA_BS_TAG_EXTEND_TAGDIR_V1 = 41` in `ftx_agents.h` |
