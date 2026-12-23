---
title: "Inside AdvFS: The On-Disk Format"
date: 2026-03-07
tags: [netbsd, filesystem, advfs, on-disk-format, kernel]
series: advfs-netbsd
part: 2
---

You cannot port a filesystem without understanding its on-disk format completely. Not approximately, not "good enough to mount a test image." Completely. Every field, every sentinel value, every implicit constraint. The on-disk format is the contract between every piece of code that touches the filesystem — the formatter, the fsck, the kernel module, and every future version of all three. Get it wrong early and you will be paying that debt for years.

This post is a complete walkthrough of the AdvFS on-disk format as we have confirmed it from the Tru64 source code and encoded it in `include/advfs/ods.h`. Some of it matches the sparse HP-UX documentation. Some of it contradicts the documentation. All of it is grounded in the actual source.

## Geometry: What Every AdvFS Volume Looks Like

Before any structures, the physical layout. Every AdvFS volume reserves the first 32 disk blocks (at 512 bytes each, that's 16 KiB) as follows:

```
Block    Bytes       Contents
-------  ----------  -------------------------------------------------------
  0-15      0-8191   Disk label and UFS boot blocks (not touched by AdvFS)
 16-19   8192-10239  Fake superblock page  (MSFS_FAKE_SB_BLK = 16)
 20-31  10240-16383  Unused padding to 32-block boundary
    32  16384+        First AdvFS-usable block (MSFS_RESERVED_BLKS = 32)
```

Block 32 is where the real action begins. On V4 domains, the RBMT (Reserved Bitfile Metadata Table) starts there. On V3, the combined BMT starts there. Everything before block 32 is either the disk label, boot blocks, or the fake superblock — which is where the format's first clever trick lives.

## The Fake Superblock Trick

At block 16, AdvFS writes an 8192-byte page that exists primarily to confuse `fsck_ffs`. The original `bs_init.c` in the Tru64 source does this when formatting a volume:

```c
/* from bs_init.c in the OG source */
bzero(superBlk, ADVFS_PGSZ);
superBlk[MSFS_MAGIC_OFFSET / sizeof(uint32_t)] = MSFS_MAGIC;
```

That's it. Bzero the entire 8192-byte fake superblock page, then write `0x11081953` at byte offset 1372. The magic value is `MSFS_MAGIC`, and 1372 is `MSFS_MAGIC_OFFSET`. This one 4-byte write is the entire "I am an AdvFS volume" signature on every original Tru64/HP-UX image.

Why offset 1372? Because that is not the offset of the UFS magic number (which is at 1372 bytes into the *second* 512-byte block, i.e., at disk offset 1024 from the start of the superblock). The specific offset was chosen so that a tool searching for the UFS superblock magic `0x011954` or `0x195401ef` would not find it, while AdvFS's own mount code could reliably find `0x11081953` at the known position. DEC's engineers wanted a volume that wouldn't be silently misread as FFS.

The bzero matters as much as the magic. Because bytes 0–1371 and 1376–8191 are guaranteed to be zero on every authentic Tru64 image, we can place new structures at offset 0 without breaking backward compatibility: if the first 4 bytes at offset 0 are zero, the image is legacy. If they contain `MSFS_MAGIC`, it's a new port image with a proper domain root.

This is the design we implemented with `advfs_domain_root_t`.

## Our Addition: `advfs_domain_root_t`

The original AdvFS has no on-disk anchor with integrity checking. You discover the domain by reading the BMT and trusting what you find there. For the NetBSD port, we added a 64-byte structure at byte 0 of the fake superblock page:

```c
typedef struct advfs_domain_root {
	uint32_t          magic;		/* off  0: MSFS_MAGIC = 0x11081953 */
	uint32_t          ods_version;		/* off  4: ODS version 3 or 4 */
	advfs_domain_id_t domain_id;		/* off  8: legacy timeval domain id */
	advfs_uuid_t      domain_uuid;		/* off 16: proper RFC 4122 UUID */
	uint32_t          rbmt_blk;		/* off 32: first RBMT block (= 32) */
	uint32_t          vd_count;		/* off 36: volumes at format time */
	uint32_t          flags;		/* off 40: reserved */
	uint32_t          _rsvd[4];		/* off 44: reserved */
	uint32_t          crc32c;		/* off 60: CRC32C of bytes [0, 60) */
} __attribute__((packed)) advfs_domain_root_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_domain_root_t) == 64, advfs_domain_root_sz);
```

The CRC32C covers all 60 bytes before the checksum field. The validator checks magic, ODS version, and `rbmt_blk == 32` before trusting the checksum, so a corrupt or alien structure fails fast.

Following it immediately at byte 64 is a table of `advfs_vol_member_t` entries — one per volume in the domain. The sentinel at byte 1372 is still written, for compatibility with any Tru64 mount code or AdvFS tooling that relies on it.

The fake superblock page layout for a new port image:

```
0         64        1372   1376                              8192
|         |         |      |                                 |
+----64B--+--1308B--+-4B---+----------6816B zero-fill--------+
|domain   |vol_mbr  |MAGIC | (zero)                         |
|root     |table[]  |      |                                 |
+---------+---------+------+---------------------------------+
  new only  new only  always
```

Up to 40 `advfs_vol_member_t` entries (32 bytes each) fit between offset 64 and the magic sentinel at offset 1372. In practice, domains rarely have more than 8 volumes.

## The BMT: AdvFS's Answer to the Inode Table

FFS and ext4 use fixed-size inode tables. Each file gets one slot, each slot has a fixed layout, and if you need to store more per-file metadata than fits in one slot you add a block pointer to overflow data. AdvFS takes a different approach.

The Basic Metadata Table (BMT) is a linked chain of 8192-byte pages. Each page holds 28 *metadata cells* (mcells). Each mcell is a container for an arbitrary sequence of typed records. There is no fixed relationship between a file and a cell index — a file's metadata starts at whatever cell the allocator chose, and it can chain to additional cells on any page.

The page structure:

```c
typedef struct advfs_bmt_page {
	advfs_mcell_id_t nextfreeMCId;		/* off    0: next free mcell id */
	uint32_t         nextFreePg;		/* off    4: next BMT free-list page */
	uint32_t         freeMcellCnt;		/* off    8: free mcell count */
	uint32_t         pageId     : 27;	/* off   12: this page's number */
	uint32_t         megaVersion :  5;	/* off   12: ODS version (3 or 4) */
	advfs_mcell_t    bsMCA[ADVFS_BSPG_CELLS]; /* off 16: 28 mcells */
} __attribute__((packed)) advfs_bmt_page_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_bmt_page_t) == 8192, advfs_bmt_page_sz);
```

The arithmetic that produces exactly 8192 bytes: `16 + 28 * 292 = 8192`. The 16-byte header, 28 cells at 292 bytes each. The source confirms this:

```c
/* BSPG_CELLS = (ADVFS_PGSZ - (3*sizeof(uint32)+sizeof(bfMCIdT))) / sizeof(bsMC)
 *            = (8192 - 16) / 292 = 28                                */
#define ADVFS_BSPG_CELLS	28
```

`megaVersion` is a 5-bit field (valid values 3 or 4) packed into the top bits of the same 32-bit word as the 27-bit `pageId`. Every BMT page carries its own ODS version. The validator checks this before trusting any cell data on the page.

On V4 domains there are two BMTs: the RBMT (Reserved BMT) at block 32 holds metadata for the 7 reserved system bitfiles, while the ordinary BMT holds user-file metadata. V3 uses only one combined BMT.

### Reserved Bitfiles (V4)

RBMT page 0, cells 0–6, holds pre-allocated mcells for the system files:

```
Cell  Bitfile        Description
----  -------------  ------------------------------------------
   0  BFM_RBMT       Reserved BMT itself (self-describing)
   1  BFM_SBM        Storage BitMap (free space tracking)
   2  BFM_BFSDIR     Root tag directory (fileset enumeration)
   3  BFM_FTXLOG     FTX transaction log (crash recovery)
   4  BFM_BMT        User-file BMT
   5  BFM_MISC       Miscellaneous (owns the fake-SB page)
   6  BFM_RBMT_EXT   RBMT extension overflow mcell
  27  RBMT_RSVD_CELL Reserved for RBMT page chaining
```

Cell 27 (`BSPG_CELLS - 1`) is always reserved on every RBMT page for the page-chain link. This is why the effective cell count per page is 27 on the RBMT, not 28.

## Mcells and Records: Variable-Length Metadata

The mcell is 292 bytes with a 24-byte fixed header followed by 268 bytes of packed typed records:

```c
typedef struct advfs_mcell {
	advfs_mcell_id_t nextMCId;	/* off  0: next mcell in chain */
	uint16_t         nextVdIndex;	/* off  4: vd index of next mcell */
	uint16_t         linkSegment;	/* off  6: chain segment index */
	advfs_tag_t      tag;		/* off  8: bitfile this cell belongs to */
	advfs_tag_t      bfSetTag;	/* off 16: bitfile-set tag */
	uint8_t          bsMR0[ADVFS_BSC_R_SZ]; /* off 24: record bytes */
} __attribute__((packed)) advfs_mcell_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_mcell_t) == 292, advfs_mcell_sz);
```

`ADVFS_BSC_R_SZ = 268` bytes for records. Where does that number come from?

```c
/* BSC_R_SZ = 292 - sizeof(bfMCIdT) - 2*sizeof(bfTagT) - 2*sizeof(uint16)
 *          = 292 - 4 - 16 - 4 = 268                                  */
```

Every record stored in `bsMR0[]` starts with a 4-byte header:

```c
typedef struct advfs_mcell_rec {
	uint32_t bCnt    : 16;	/* byte count of this record body */
	uint32_t type    :  8;	/* ADVFS_BSR_* record type */
	uint32_t version :  8;	/* version of this record type */
} __attribute__((packed)) advfs_mcell_rec_t;
```

Three fields packed into one `uint32_t`. `bCnt` is the byte count of the record body (not counting the 4-byte header, not rounded up). `type` is one of the `ADVFS_BSR_*` codes. A record with `type == 0` (ADVFS_BSR_NIL) terminates the list.

Records must be 4-byte aligned. To advance to the next record:

```c
/* advance past a record header + body, rounding body up to 4-byte boundary */
next_rec = (uint8_t *)rec + 4 + ((rec->bCnt + 3) & ~3);
```

The defined record type codes:

```
Code  Constant             Description
----  -------------------  -----------------------------------------
   0  ADVFS_BSR_NIL        List terminator
   1  ADVFS_BSR_XTNTS      Primary extent map (advfs_extent_rec_t)
   2  ADVFS_BSR_ATTR       Bitfile attributes (bsBfAttrT)
   3  ADVFS_BSR_VD_ATTR    Volume attributes (advfs_vol_attr_t)
   4  ADVFS_BSR_DMN_ATTR   Permanent domain attributes
   5  ADVFS_BSR_XTRA_XTNTS Extra extent records
   8  ADVFS_BSR_BFS_ATTR   Fileset attributes (advfs_fileset_entry_t)
  15  ADVFS_BSR_DMN_MATTR  Mutable domain attributes
```

Why is this clever? Because it lets AdvFS extend the per-file metadata without changing the on-disk page format. Need to add a new attribute type? Add a new BSR code. Old code that doesn't understand the new code skips it (it knows the byte count). New code that opens an old image just won't find records of the new type. This is versioning done in-band, per-mcell, without a global format bump.

The flip side: it makes the metadata harder to validate. You can't check a cell by size — you have to walk the record chain. The validator has to handle unknown record types gracefully.

## Domains and Volumes: Not Just One Disk

An AdvFS *domain* is the unit of storage management — it owns one or more physical volumes, manages the free space across all of them, and runs one transaction log. A *fileset* is a mountable directory tree within a domain.

This is a real multi-volume architecture, not RAID-over-volumes. Files can have extents on different volumes within the same domain. The tag-to-mcell lookup includes a volume index. Every mcell header stores `nextVdIndex` as well as `nextMCId` — the next mcell in a chain can live on a different volume entirely.

The per-volume identity record is `advfs_vol_attr_t`, stored as `ADVFS_BSR_VD_ATTR` in cell 0 of RBMT page 0:

```c
typedef struct advfs_vol_attr {
	advfs_domain_id_t vdMntId;	/* off  0: domain id at last mount */
	uint32_t          state;	/* off  8: ADVFS_VD_* mount state */
	uint16_t          vdIndex;	/* off 12: 1-based index in domain */
	uint16_t          jays_new_field; /* off 14: reserved */
	uint32_t          vdBlkCnt;	/* off 16: volume size in 512-byte blocks */
	uint32_t          stgCluster;	/* off 20: blocks per SBM bit */
	uint32_t          maxPgSz;	/* off 24: largest page size on volume */
	uint32_t          bmtXtntPgs;	/* off 28: BMT pages allocated per extent */
	uint32_t          serviceClass;	/* off 32: service class */
} __attribute__((packed)) advfs_vol_attr_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_vol_attr_t) == 36, advfs_vol_attr_sz);
```

The field `jays_new_field` appears verbatim in the OG source with that name. It is a reserved field added by someone named Jay. It remains reserved in our port.

Volume state is tracked with an explicit state machine:

```
ADVFS_VD_VIRGIN      = 0   Being set up; not yet valid
ADVFS_VD_MOUNTED     = 1   Mounted (or crashed while mounted)
ADVFS_VD_DISMOUNTED  = 2   Cleanly unmounted
ADVFS_VD_DMNT_INPROG = 3   Dual-mount in progress
ADVFS_VD_ZOMBIE      = 4   Being removed from domain
```

A volume with state `ADVFS_VD_MOUNTED` on startup means it was not cleanly unmounted. For V4 domains, crash recovery always runs on mount regardless of state (`FIRST_ALWAYS_RUN_RECOVERY_VERSION = 4`). For V3, only dirty volumes trigger recovery.

The domain-wide identity is split across two records. `BSR_DMN_ATTR` holds the immutable attributes:

```c
typedef struct advfs_domain_attr {
	advfs_domain_id_t bfDomainId;	/* off  0: unique domain id */
	uint32_t          maxVds;	/* off  8: maximum vd index */
	advfs_tag_t       bfSetDirTag;	/* off 12: root tag directory tag */
} __attribute__((packed)) advfs_domain_attr_t;
```

And `BSR_DMN_MATTR` holds the mutable attributes:

```c
typedef struct advfs_domain_mattr {
	uint32_t          seqNum;		/* off  0: monotone sequence number */
	advfs_tag_t       delPendingBfSet;	/* off  4: delete-pending list head */
	uint32_t          uid;			/* off 12: domain owner */
	uint32_t          gid;			/* off 16: domain group */
	uint32_t          mode;			/* off 20: access permissions */
	uint16_t          vdCnt;		/* off 24: number of volumes */
	uint16_t          recoveryFailed;	/* off 26: non-zero = do not activate */
	advfs_tag_t       bfSetDirTag;		/* off 28: root tag directory tag */
	advfs_tag_t       ftxLogTag;		/* off 36: FTX log bitfile tag */
	uint32_t          ftxLogPgs;		/* off 44: log size in pages */
} __attribute__((packed)) advfs_domain_mattr_t;
```

The mutable record carries a `seqNum`. In a multi-volume domain, each volume may have a copy of this record. The copy with the highest `seqNum` is authoritative. This is how log switches between volumes work: `lgr_switch_vol()` writes a new `BSR_DMN_MATTR` with an incremented `seqNum` on the new volume before switching the active log.

The `recoveryFailed` field is a hard stop. If it's non-zero, the domain must not be activated. A failed recovery leaves the domain in an unknown state — attempting to mount it could cause corruption. We will enforce this in the kernel mount code.

## Tags: Not Your Father's Inode Numbers

FFS identifies files by inode number — a direct index into the inode table. AdvFS identifies files by *tag*, a structure that looks deceptively similar but behaves differently:

```c
typedef struct advfs_tag {
	uint32_t num;	/* off 0: tag number, 1-based */
	uint32_t seq;	/* off 4: sequence number */
} __attribute__((packed)) advfs_tag_t;
```

The tag number is a 1-based index. The sequence number is a reuse counter. When a file is deleted and a new file reuses the same tag slot, the sequence number increments. Any reference to the old file (by the old `{num, seq}` pair) becomes invalid even though `num` is still in use. This eliminates the inode reuse vulnerability: holding a reference to tag `{42, 3}` means you own that specific version of file 42. If the file is deleted and a new file gets `{42, 4}`, your reference is stale and the lookup will fail.

The high bit of `seq` (0x8000, `BS_TD_IN_USE`) indicates that the tag slot is active. The tag directory stores `seqNo` with this bit set for live entries; the resolver checks this bit before trusting the mcell address.

Tag `{0, 0}` is the nil tag. Tags with the sign bit set in `num` are reserved system files. The root tag directory bitfile itself is a reserved file; its tag is stored in `advfs_domain_attr_t.bfSetDirTag`.

### Tag Directory Layout

The tag directory is a bitfile of 8192-byte pages. Each page holds a 16-byte header followed by 1022 8-byte slots:

```c
/* ADVFS_TD_TAGS_PG = (ADVFS_PGSZ - sizeof(advfs_tdir_pg_hdr_t)) / sizeof(advfs_tag_record_t)
 *                 = (8192 - 16) / 8 = 1022  */
#define ADVFS_TD_TAGS_PG    1022U

typedef struct advfs_tdir_pg {
	advfs_tdir_pg_hdr_t  tpPgHdr;			/* off    0: page header */
	advfs_tag_record_t   tMapA[ADVFS_TD_TAGS_PG];	/* off   16: tag slots */
} __attribute__((packed)) advfs_tdir_pg_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_tdir_pg_t) == 8192, advfs_tdir_pg_sz);
```

The page header tracks free slot chains:

```c
typedef struct advfs_tdir_pg_hdr {
	uint32_t currPage;		/* off  0: this page's number */
	uint32_t nextFreePage;		/* off  4: next page with free slots */
	uint16_t nextFreeMap;		/* off  8: next free slot, 1-based (0=full) */
	uint16_t numAllocTMaps;		/* off 10: allocated (in-use + dead) slot count */
	uint16_t numDeadTMaps;		/* off 12: permanently dead slot count */
	uint16_t _pad;			/* off 14: reserved */
} __attribute__((packed)) advfs_tdir_pg_hdr_t;
```

Each slot is a packed union with three interpretations depending on state:

```c
typedef struct advfs_tag_record {
	union {
		/* slot 0 of page 0 only: free-list anchor */
		struct {
			uint32_t freeListHead;	/* first free slot, 1-based */
			uint32_t unInitPg;	/* first uninitialised page */
		} anchor;
		/* free slot: ADVFS_TD_IN_USE bit is clear */
		struct {
			uint16_t seqNo;		/* sequence number */
			uint16_t _pad;
			uint32_t nextFreeMap;	/* next free slot, 1-based (0=end) */
		} free_slot;
		/* in-use slot: ADVFS_TD_IN_USE (0x8000) set in seqNo */
		struct {
			uint16_t         seqNo;		/* seqNo | ADVFS_TD_IN_USE */
			uint16_t         vdIndex;	/* volume index, 1-based */
			advfs_mcell_id_t bfMCId;	/* primary mcell id */
		} inuse;
	} u;
} __attribute__((packed)) advfs_tag_record_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_tag_record_t) == 8, advfs_tag_record_sz);
```

Slot 0 of page 0 is the anchor — it is never a file slot. Given a tag number, the lookup is:

```c
uint32_t page = tag.num / ADVFS_TD_TAGS_PG;   /* 0-based page */
uint32_t slot = tag.num % ADVFS_TD_TAGS_PG;   /* 0-based slot within page */

/* tag 1 -> page 0, slot 1 (slot 0 is the anchor)            */
/* tag 1022 -> page 1, slot 0; tag 1023 -> page 1, slot 1    */

advfs_tag_record_t *e = &pg->tMapA[slot];
assert e->u.inuse.seqNo & ADVFS_TD_IN_USE;
assert (e->u.inuse.seqNo & ~ADVFS_TD_IN_USE) == (tag.seq & ~ADVFS_TD_IN_USE);

uint16_t         primary_vd    = e->u.inuse.vdIndex;
advfs_mcell_id_t primary_mcell = e->u.inuse.bfMCId;
```

A slot with `seqNo == ADVFS_TD_DEAD_SLOT (0x7FFF)` and `ADVFS_TD_IN_USE` clear is permanently dead — the sequence number wrapped and the slot can never be reused. This is unusual in practice; it requires a single tag number to have been reused 32767 times.

The in-use slot stores a volume index and a packed `advfs_mcell_id_t` — a 4-byte value with the BMT page number in the top 27 bits and the cell index in the bottom 5 bits:

```c
typedef struct advfs_mcell_id {
	uint32_t cell :  5;	/* cell index within page (0-based, max 27) */
	uint32_t page : 27;	/* BMT page number */
} __attribute__((packed)) advfs_mcell_id_t;
```

This gives a maximum of `2^27 = 134,217,728` BMT pages, and 28 cells per page — so up to roughly 3.7 billion distinct mcell addresses per volume. In practice, disk size limits the BMT long before this ceiling is reached.

## Extents: From File Pages to Disk Blocks

AdvFS does not store per-block mappings. It stores runs. The basic extent descriptor is 8 bytes:

```c
typedef struct advfs_extent {
	uint32_t bfPage;	/* off 0: first logical page of run */
	uint32_t vdBlk;		/* off 4: first disk block of run */
} __attribute__((packed)) advfs_extent_t;
```

Two adjacent entries `bsXA[i]` and `bsXA[i+1]` define one run: logical pages `[bsXA[i].bfPage, bsXA[i+1].bfPage)` are stored contiguously starting at disk block `bsXA[i].vdBlk`. The physical block for logical page P within that run is:

```c
disk_block = bsXA[i].vdBlk + (P - bsXA[i].bfPage) * ADVFS_PGSZ_IN_BLKS
/* ADVFS_PGSZ_IN_BLKS = 16  (8192 / 512) */
```

The sentinel value `0xFFFFFFFF` (`ADVFS_XTNT_TERM`) as `vdBlk` terminates the extent array. A second sentinel, `0xFFFFFFFE` (`ADVFS_PERM_HOLE_START`), marks permanent holes in clone files (V4+ only). Holes in the clone that were never written after the clone was taken are back-filled from the original, but a *permanent hole* was explicitly punched and reads as zeros regardless of the original.

The extent record in the primary mcell is `advfs_extent_rec_t` (74 bytes), stored as `ADVFS_BSR_XTNTS`:

```c
typedef struct advfs_extent_rec {
	uint32_t           type;		/* off  0: ADVFS_BSXMT_APPEND or STRIPE */
	uint32_t           chainVdIndex;	/* off  4: next-chain vd index */
	advfs_mcell_id_t   chainMCId;		/* off  8: next-chain mcell id */
	uint32_t           rsvd1;		/* off 12: reserved (stripe info) */
	advfs_mcell_id_t   rsvd2;		/* off 16: reserved */
	uint32_t           blksPerPage;		/* off 20: 512-byte blocks/page */
	uint32_t           segmentSize;		/* off 24: stripe segment pages */
	advfs_del_link_t   delLink;		/* off 28: deferred-delete list */
	advfs_del_rst_t    delRst;		/* off 36: deletion restart state */
	advfs_prim_xt_t    firstXtnt;		/* off 54: primary extent array */
} __attribute__((packed)) advfs_extent_rec_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_extent_rec_t) == 74, advfs_extent_rec_sz);
```

For reserved system files (RBMT, BMT, log, SBM), extents live in `firstXtnt` — a 2-entry array embedded in this record. For regular user files, extents live in chained mcells reached via `chainMCId`/`chainVdIndex`. Each chained mcell holds a `BSR_XTRA_XTNTS` record with up to 32 extent entries:

```
BMT_XTRA_XTNTS = (BSC_R_SZ - 2×sizeof(bsMRT) - 2×sizeof(uint16)) / sizeof(bsXtntT)
               = (268 - 8 - 4) / 8
               = 32
```

Walking a file's extents means: read the primary mcell, check `firstXtnt` for reserved files, then follow the chain of extra-extent mcells for all files. The chain can cross volumes — `chainVdIndex` may point to a different volume in the domain.

The deferred-delete state in `advfs_extent_rec_t` is worth noting. When a large file is deleted, AdvFS does not immediately free all its blocks — that could hold a transaction log open for a long time. Instead it puts the primary mcell on a deferred-delete list and uses `delRst` (advfs_del_rst_t) to checkpoint progress: which mcell in the chain is being processed, which extent index within that mcell, how many blocks have been returned to the SBM. If the system crashes during deletion, recovery can resume from the checkpoint.

## Filesets: The User-Visible Layer

A fileset is a mountable subtree within a domain. It is identified by `advfs_bfset_id_t` — a domain ID plus the tag of its tag directory:

```c
typedef struct advfs_bfset_id {
	advfs_domain_id_t domainId;	/* off  0: domain identifier */
	advfs_tag_t       dirTag;	/* off  8: tag of BF-set's tag directory */
} __attribute__((packed)) advfs_bfset_id_t;
```

Each fileset's metadata lives in a `BSR_BFS_ATTR` record (`advfs_fileset_entry_t`) in its tag directory's primary mcell. This 216-byte record carries everything needed to mount the fileset:

```c
typedef struct advfs_fileset_entry {
	advfs_bfset_id_t  bfSetId;		/* off   0: unique fileset ID */
	advfs_tag_t       fragBfTag;		/* off  16: frag bitfile tag */
	advfs_tag_t       nextCloneSetTag;	/* off  24: next clone in chain */
	advfs_tag_t       origSetTag;		/* off  32: original (for clones) */
	advfs_tag_t       nxtDelPendingBfSet;	/* off  40: delete-pending chain */
	uint16_t          state;		/* off  48: ADVFS_BFS_ODS_* */
	uint16_t          flags;		/* off  50: ADVFS_BFS_OD_* */
	uint32_t          cloneId;		/* off  52: 0=original; >0=clone # */
	uint32_t          cloneCnt;		/* off  56: times cloned */
	uint32_t          numClones;		/* off  60: current clone count */
	uint32_t          fsDev;		/* off  64: unique device identifier */
	uint32_t          freeFragGrps;		/* off  68: free frag group count */
	uint32_t          oldQuotaStatus;	/* off  72: legacy quota status */
	uint32_t          uid;			/* off  76: owner UID */
	uint32_t          gid;			/* off  80: owner GID */
	uint32_t          mode;			/* off  84: permissions mode */
	char              setName[32];		/* off  88: NUL-terminated name */
	uint32_t          fsContext[8];		/* off 120: client fs context words */
	advfs_frag_grp_t  fragGrps[8];		/* off 152: frag group list heads */
} __attribute__((packed)) advfs_fileset_entry_t;
ADVFS_STATIC_ASSERT(sizeof(advfs_fileset_entry_t) == 216, advfs_fileset_entry_sz);
```

The clone chain fields (`nextCloneSetTag`, `origSetTag`, `cloneId`, `cloneCnt`, `numClones`) implement AdvFS's copy-on-write snapshot model. A clone fileset shares all the original's pages until they are written; written pages are diverted to new blocks and the original keeps its old blocks. Permanent holes (`ADVFS_PERM_HOLE_START`) are written to the clone's extent map when the user explicitly punches holes.

The `fragBfTag` field points to the fileset's *frag file* — a system bitfile that holds the last partial page of small files (files whose size is not a multiple of 8192 bytes). AdvFS aggregates trailing fragments from multiple files into shared pages to avoid wasting space on a filesystem with an 8192-byte page size. This is the same problem that FFS solved with fragments, but AdvFS solves it differently.

The source comment on `oldQuotaStatus` says it is unreliable. We validate it as-is and don't make any decisions based on its value.

## The Little-Endian Surprise

The HP-UX documentation and several secondary sources describe AdvFS as a big-endian format. This turns out to be wrong, or at least outdated.

Tru64 ran on Alpha, which is a little-endian architecture. When we searched the entire OG source tree for byte-swap calls — `bswap`, `htobe32`, `be32toh`, `ntohl`, any byte-order conversion — we found none applied to on-disk struct fields. The read-back code loads fields directly into `uint32_t` variables without any swapping. The test images from the kit are Alpha-generated.

Our `ods_endian.h` uses `le32toh`/`htole32`. On a little-endian host (which includes the NetBSD/amd64 target) these are no-ops. On a hypothetical big-endian host they would byte-swap. We write the macros correctly, but for the immediate NetBSD/amd64 port they do nothing.

The CLAUDE.md for `include/advfs/` was written before we confirmed this and still says "BIG-ENDIAN." We have a note in `MEMORY.md` to the contrary. The header itself has the correct comment: `/* On-disk format is LITTLE-ENDIAN (native Tru64/Alpha) */`.

## Reading the Format: Discovery Algorithm

Given an unidentified volume, mount proceeds like this:

```
READ block 16, 8192 bytes into buf[]

if buf[0..3] == 0x00000000:
    /* Legacy Tru64 image; domain_root slot is bzero'd */
    if buf[1372..1375] != MSFS_MAGIC:
        return NOT_ADVFS
    goto PATH_B

if buf[0..3] == MSFS_MAGIC:
    /* New port image; validate domain_root */
    validate advfs_domain_root_t at buf[0]:
        bad version?  => return ADVFS_E_BAD_VERSION
        rbmt_blk != 32? => return ADVFS_E_CORRUPT
        bad CRC32C?   => return ADVFS_E_BAD_CHECKSUM
    read vol_member table: vd_count entries at buf[64]
    goto PATH_A
else:
    return ADVFS_E_BAD_MAGIC

PATH_A (new image): RBMT at block domain_root.rbmt_blk (= 32)
PATH_B (legacy):    RBMT/BMT at block 32

Read RBMT/BMT page 0.
Locate cell 0 (V4: BFM_RBMT; V3: BFM_BMT_V3).
Walk records: BSR_VD_ATTR, BSR_DMN_ATTR, BSR_DMN_MATTR.
Locate root tag directory via domain_attr.bfSetDirTag.
Enumerate filesets via the tag directory.
```

The two-path design means we can mount legacy Tru64 images without modification, while new images get CRC integrity and the explicit volume membership table.

## Where We Are

`include/advfs/ods.h` now defines 21 packed on-disk structures covering everything discussed in this post — all with compile-time size assertions and runtime validators. The `make check-headers` target verifies the headers compile standalone with `-std=c99 -Wall -Wextra -pedantic -Werror`. The unit test suite in `tests/unit/` validates every structure.

```
advfs_mcell_id_t       4   advfs_tag_t             8   advfs_domain_id_t      8
advfs_lsn_t            4   advfs_mcell_rec_t        4   advfs_mcell_t        292
advfs_bmt_page_t    8192   advfs_vol_attr_t         36  advfs_domain_attr_t   20
advfs_domain_mattr_t  48   advfs_extent_t            8  advfs_del_link_t       8
advfs_del_rst_t       18   advfs_prim_xt_t          20  advfs_extent_rec_t    74
advfs_uuid_t          16   advfs_domain_root_t      64  advfs_vol_member_t    32
advfs_tag_record_t     8   advfs_tdir_pg_hdr_t      16  advfs_tdir_pg_t     8192
```

What's not yet in `ods.h`: the SBM page (`bsStgBmT`), the log page structures (`logPgT`, `logPgHdrT`, `logPgTrlrT`), and the bitfile attribute record (`bsBfAttrT`). These come in the next spec tasks. None of them block `mkfs_advfs`.

The next concrete step is `mkfs_advfs`. Given a block device (or regular file), it needs to: write the fake superblock with `advfs_domain_root_t` and the magic sentinel, write RBMT page 0 with the seven reserved cell headers and their extent records, write the SBM page covering the reserved blocks, write the root tag directory, and write a default fileset entry. Every write gets a read-back validation. The Stage 1 gate is a test that creates an image with `mkfs_advfs` and confirms `advfsdb --verify` exits clean.

---

*All structs discussed in this post are in `include/advfs/ods.h`. The reference AdvFS source is at `github.com/advfs-netbsd/src` branch `advfs-2`, primarily `bs_ods.h` and `bs_public.h`.*
