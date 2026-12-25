# advfsdb — AdvFS Filesystem Debugger

Reference manual for `advfsdb`, the interactive on-disk debugger for AdvFS
(MSFS) images.  Intended audience: developers debugging AdvFS filesystem
images, fsck authors, and anyone reading raw AdvFS on-disk structures.

Source: [`tools/advfsdb/CLAUDE.md`](../../tools/advfsdb/CLAUDE.md),
[`include/advfs/ods.h`](../../include/advfs/ods.h),
[`include/advfs/ods_validate.h`](../../include/advfs/ods_validate.h).

---

## Contents

1. [Overview and invocation](#1-overview-and-invocation)
2. [Block commands](#2-block-commands)
3. [Domain, fileset, and volume commands](#3-domain-fileset-and-volume-commands)
4. [Tag commands](#4-tag-commands)
5. [Directory commands](#5-directory-commands)
6. [Log commands](#6-log-commands)
7. [Verify and analysis commands](#7-verify-and-analysis-commands)
8. [Export and scripting](#8-export-and-scripting)
9. [Repair commands (--rw required)](#9-repair-commands---rw-required)
10. [Scripting advfsdb for CI](#10-scripting-advfsdb-for-ci)
11. [Common debugging workflows](#11-common-debugging-workflows)

---

## 1. Overview and Invocation

`advfsdb` reads (and optionally writes) an AdvFS disk image or block device.
By default the image is opened read-only; pass `--rw` to enable writes.
Commands may be given on the command line or typed interactively at the `adv>`
prompt.

```
advfsdb [--rw] <image> [command [args...]]
```

| Flag    | Meaning                                                            |
|---------|--------------------------------------------------------------------|
| `--rw`  | Open image read-write.  Required for `repair` and `salvage`.       |
| `--vol <n>` | Restrict all commands to volume index n (1-based).  Useful for multi-volume domains where each volume is a separate file. |

`advfsdb` does not refuse a volume of
[format version 5](README.md#format-version-5).  It reads it as one of
version 4, so what it shows can be wrong.

When no command is given, `advfsdb` opens an interactive REPL:

```
$ advfsdb /data/advfs/testdomain.img
advfsdb 0.1-dev  image: /data/advfs/testdomain.img  (read-only)
ODS version 4, 1 volume, 1 fileset
adv> _
```

Exit with `quit`, `exit`, or Ctrl-D.

### Image Layout Quick Reference

```
Block range    512-byte blocks   Contents
-----------    ----------------  --------
0  – 15        16                Disk label + UFS boot blocks (not AdvFS)
16 – 19         4                Fake superblock (MSFS_MAGIC at byte 1372;
                                 advfs_domain_root_t at byte 0;
                                 volume membership table at byte 64)
20 – 31        12                Unused
32+             ∞                First RBMT page (advfs_bmt_page_t); then
                                 all AdvFS data
```

Constants: `MSFS_FAKE_SB_BLK=16`, `MSFS_RESERVED_BLKS=32`,
`MSFS_MAGIC=0x11081953`, `MSFS_MAGIC_OFFSET=1372`,
`ADVFS_DOMAIN_ROOT_OFF=0`, `ADVFS_VOL_MEMBER_TBL_OFF=64`.

---

## 2. Block Commands

### `block <lbn>`

Hex-dump 512 bytes at logical block number `<lbn>`.  `lbn` is zero-based.

```
adv> block 16
block 16 (byte offset 0x00002000):
0000  11 08 19 53 04 00 00 00  df 53 97 65 22 f1 06 00  |...S.....S.e"...|
0010  6b a7 b8 10 9d ad 11 d1  80 b4 00 c0 4f d4 30 c8  |k...........O.0.|
0020  20 00 00 00 01 00 00 00  00 00 00 00 00 00 00 00  | ...............|
0030  00 00 00 00 00 00 00 00  00 00 00 00 00 00 00 00  |................|
0040  01 00 00 00 02 00 00 00  00 40 1f 00 08 00 00 00  |.........@......|
...
01e0  00 00 00 00 00 00 00 00  00 00 00 00 00 00 00 00  |................|
```

The output format is: left column = byte offset within the block (hex),
centre = hex bytes, right = ASCII (dots for non-printable).

### `block <lbn> as <type>`

Hex-dump the block and overlay a parsed struct interpretation.
Struct offsets shown in the right column correspond to the named type.

Supported types and their source structs:

| Type keyword       | Struct                    | Source (ods.h)           | Size   |
|--------------------|---------------------------|--------------------------|--------|
| `domain_root`      | `advfs_domain_root_t`     | spec_002                 | 64 B   |
| `vol_member`       | `advfs_vol_member_t`      | spec_003                 | 32 B   |
| `bmt_page`         | `advfs_bmt_page_t`        | spec_001                 | 8192 B |
| `mcell`            | `advfs_mcell_t`           | spec_001                 | 292 B  |
| `tag_page`         | `advfs_tdir_pg_t`         | spec_005                 | 8192 B |
| `log_page`         | `advfs_log_pg_t`          | spec_007                 | 8192 B |
| `dir_page`         | directory page            | spec_006                 | 8192 B |
| `fileset_entry`    | `advfs_fileset_entry_t`   | spec_004                 | 216 B  |

```
adv> block 16 as domain_root
block 16 (byte offset 0x00002000) interpreted as advfs_domain_root_t:

  off  0  magic        0x11081953  MSFS_MAGIC ✓
  off  4  ods_version  4           LAST_VALID_FS_VERSION ✓
  off  8  domain_id    {tv_sec=1709823023, tv_usec=451234}
                       = 2024-03-07 15:30:23.451234 UTC
  off 16  domain_uuid  6ba7b810-9dad-11d1-80b4-00c04fd430c8
  off 32  rbmt_blk     32          MSFS_RESERVED_BLKS ✓
  off 36  vd_count     1
  off 40  flags        0x00000000
  off 44  _rsvd[4]     {0, 0, 0, 0}
  off 60  crc32c       0xd3f2a41c  computed=0xd3f2a41c ✓

validate: ADVFS_E_OK
```

```
adv> block 32 as bmt_page
block 32 (byte offset 0x00004000) interpreted as advfs_bmt_page_t:

  off  0  nextfreeMCId  {page=0, cell=3}
  off  4  nextFreePg    0
  off  8  freeMcellCnt  25
  off 12  pageId        0   megaVersion 4

  mcell[0]  tag={num=0xffffffff seq=0xffff}  bfSetTag={0/0}  (nil/unused)
  mcell[1]  tag={num=0x80000001 seq=0x8001}  bfSetTag={0/0}  nextMC={0,2}
            BSR_VD_ATTR   vdIndex=1  vdBlkCnt=2097152  stgCluster=128
  mcell[2]  tag={num=0x80000001 seq=0x8001}  bfSetTag={0/0}  nextMC={0,0}
            BSR_DMN_ATTR  bfDomainId={1709823023,451234}  maxVds=1
                          bfSetDirTag={num=6 seq=0x8001}
  ...
```

For `bmt_page`, each mcell's record chain is decoded.  Record types:

| Code | Constant            | Struct                    |
|------|---------------------|---------------------------|
| 0    | `ADVFS_BSR_NIL`     | (terminates record chain) |
| 1    | `ADVFS_BSR_XTNTS`   | `advfs_extent_rec_t`      |
| 2    | `ADVFS_BSR_ATTR`    | (bitfile attributes)      |
| 3    | `ADVFS_BSR_VD_ATTR` | `advfs_vol_attr_t`        |
| 4    | `ADVFS_BSR_DMN_ATTR`| `advfs_domain_attr_t`     |
| 5    | `ADVFS_BSR_XTRA_XTNTS` | (extra extents)        |
| 8    | `ADVFS_BSR_BFS_ATTR`| `advfs_fileset_entry_t`   |
| 15   | `ADVFS_BSR_DMN_MATTR`| `advfs_domain_mattr_t`   |

### `block <lbn> raw`

Print raw bytes as a C hex array (useful for scripting):

```
adv> block 16 raw
unsigned char blk[512] = {
  0x11, 0x08, 0x19, 0x53, 0x04, 0x00, 0x00, 0x00, ...
};
```

---

## 3. Domain, Fileset, and Volume Commands

### `domain`

Print the domain root anchor (`advfs_domain_root_t`) and mutable attributes
(`advfs_domain_mattr_t`).  Locates the RBMT on each volume, reads the
`BSR_DMN_ATTR` and `BSR_DMN_MATTR` records from the primary mcell chain, and
merges them with the `advfs_domain_root_t` from the fake superblock.

```
adv> domain
Domain
  magic        0x11081953 (MSFS_MAGIC)
  ods_version  4
  domain_id    {tv_sec=1709823023, tv_usec=451234}
               2024-03-07 15:30:23.451234 UTC
  domain_uuid  6ba7b810-9dad-11d1-80b4-00c04fd430c8
  rbmt_blk     32 (block 32 = first RBMT page)
  vd_count     1

Domain attributes (BSR_DMN_ATTR, mcell {page=0,cell=2} vd=1)
  bfDomainId   {1709823023, 451234}
  maxVds       1
  bfSetDirTag  {num=6, seq=0x8001}

Domain mutable attributes (BSR_DMN_MATTR, mcell {page=0,cell=3} vd=1)
  seqNum            1
  vdCnt             1
  uid/gid/mode      0/0/0755
  recoveryFailed    0 (clean)
  bfSetDirTag       {num=6, seq=0x8001}
  ftxLogTag         {num=4, seq=0x8001}
  ftxLogPgs         512 (ADVFS_LOG_DEF_PGS)
  delPendingBfSet   {num=0, seq=0} (empty)
```

### `fileset`

List all filesets in the domain.  Reads the root tag directory (pointed to by
`bfSetDirTag`) and prints one line per fileset found.

```
adv> fileset
TAG      NAME       STATE    CLONES  FLAGS
------   ---------  -------  ------  -----
6/0x8001 default    VALID    0       -
```

State values:

| Value | Constant                | Meaning                        |
|-------|-------------------------|--------------------------------|
| 0     | `ADVFS_BFS_ODS_UNKNOWN` | Unknown (should not appear)    |
| 1     | `ADVFS_BFS_ODS_VALID`   | Normal, mountable fileset      |
| 2     | `ADVFS_BFS_ODS_INVALID` | Marked invalid                 |
| 3     | `ADVFS_BFS_ODS_DELETED` | Deleted (may still have data)  |

Flag bits (`ADVFS_BFS_OD_*`):

| Bit    | Flag                      | Meaning                          |
|--------|---------------------------|----------------------------------|
| 0x0001 | `ADVFS_BFS_OD_OUT_OF_SYNC`| Clone out-of-sync with original  |
| 0x0002 | `ADVFS_BFS_OD_NOFRAG`     | Frag file disabled               |
| 0x0010 | `ADVFS_BFS_OD_OBJ_SAFETY` | Zero new storage before use      |

For verbose output including frag groups and fsContext, use `fileset --verbose`.

### `fileset <name>`

Show the full `advfs_fileset_entry_t` for one named fileset:

```
adv> fileset default
Fileset "default" (BSR_BFS_ATTR)
  bfSetId.domainId    {1709823023, 451234}
  bfSetId.dirTag      {num=6, seq=0x8001}
  fragBfTag           {num=5, seq=0x8001}
  nextCloneSetTag     {num=0, seq=0}     (no clone)
  origSetTag          {num=0, seq=0}     (not a clone)
  state               1 (ADVFS_BFS_ODS_VALID)
  flags               0x0000
  cloneId             0  (original)
  cloneCnt            0
  numClones           0
  uid/gid/mode        0/0/0755
  setName             "default"
  freeFragGrps        0
  fragGrps[0..7]      all {firstFreeGrp=0, lastFreeGrp=0}
```

### `volumes`

Show one line per volume in the domain.  Reads `advfs_vol_member_t` entries
from the fake superblock membership table (`ADVFS_VOL_MEMBER_TBL_OFF=64`)
and cross-checks against `BSR_VD_ATTR` records in each volume's RBMT.

```
adv> volumes
VDI  BLOCKS     SIZE       CLUSTER  STATE        LAST_MNT_ID
1    2097152    1024 MiB   128      DISMOUNTED   {1709823023,451234}
```

Volume state values (`ADVFS_VD_*`):

| Value | Constant               | Meaning                            |
|-------|------------------------|------------------------------------|
| 0     | `ADVFS_VD_VIRGIN`      | Being set up, not yet valid        |
| 1     | `ADVFS_VD_MOUNTED`     | Mounted (or left mounted on crash) |
| 2     | `ADVFS_VD_DISMOUNTED`  | Cleanly dismounted                 |
| 3     | `ADVFS_VD_DMNT_INPROG` | Dual-mount in progress             |
| 4     | `ADVFS_VD_ZOMBIE`      | Being removed from domain          |

A `state=1` (MOUNTED) on an image not currently mounted indicates a crash or
unclean unmount.  Run `verify` and check `ftxLogTag` for pending replay.

---

## 4. Tag Commands

Tags are AdvFS's inode equivalents.  A tag is a `{num, seq}` pair
(`advfs_tag_t`); `num` identifies the slot in the fileset's tag directory,
`seq` the generation count.  Negative `num` (sign bit set) identifies a
reserved system bitfile.

### `tag <n>`

Show the tag directory entry and primary mcell chain for tag number `n` in
the currently selected fileset (default: first fileset found).

```
adv> tag 2
Tag 2 (fileset "default")
  Tag directory: page=0, slot=2
    seqNo    0x8001  (in-use, generation 1)
    vdIndex  1
    bfMCId   {page=0, cell=5}

  Primary mcell {vd=1, page=0, cell=5}
    tag      {num=2, seq=0x8001}
    bfSetTag {num=6, seq=0x8001}
    nextMCId {page=0, cell=6}  nextVdIndex=1  linkSegment=0

    BSR_ATTR (type=2)
      bfPgSz        16  (16 × 512 = 8192 bytes per page)
      state         VALID
      cl.dataSafety NO_NWR

    BSR_XTNTS (type=1)
      type          ADVFS_BSXMT_APPEND
      blksPerPage   16
      chainVdIndex  0  chainMCId {0,0}  (no extra extent chain)
      firstXtnt.mcellCnt  1
      firstXtnt.xCnt      2
      firstXtnt.bsXA[0]   bfPage=0  vdBlk=160   (8192 bytes @ block 160)
      firstXtnt.bsXA[1]   bfPage=1  vdBlk=XTNT_TERM
```

To specify a fileset explicitly: `tag <n> in <fileset-name>`.

### `tag <n> extents`

Print the full extent map for tag `n`, following all chained
`ADVFS_BSR_XTRA_XTNTS` mcells.

```
adv> tag 2 extents
Tag 2 extent map (fileset "default"):

PAGE     VD_BLK   DISK_OFF      LENGTH    NOTES
0        160      0x00014000    8192 B    vd=1
(terminator at page 1)

Total: 1 extent, 1 page (8192 bytes)
```

A `vdBlk=0xFFFFFFFF` (`ADVFS_XTNT_TERM`) terminates the map.
A `vdBlk=0xFFFFFFFE` (`ADVFS_PERM_HOLE_START`) indicates a permanent hole
in a clone bitfile (ODS v4+).

### `tag <n> data`

Hex-dump the data of tag `n`.  Reads each mapped page in extent order.
Permanent holes are shown as zero-filled regions.

```
adv> tag 2 data
Tag 2 data (fileset "default"), 8192 bytes:
page 0 (vdBlk=160):
0000  2e 00 00 00 14 00 02 00  2e 00 00 00 00 00 00 00  |................|
0010  2e 2e 00 00 18 00 02 00  2e 2e 00 00 00 00 00 00  |................|
...
```

Limit output with `tag <n> data [--limit <bytes>]`.
For non-regular-file bitfiles the data is the raw metadata page bytes.

### `tag <n> in <fileset>`

Qualify a tag command to a specific fileset by name:

```
adv> tag 1 in default
```

---

## 5. Directory Commands

### `ls <path>`

List a directory by filesystem path, starting from the root of the first
(or currently selected) fileset.  Resolves each component against the tag
directory.

```
adv> ls /
total 2
drwxr-xr-x   2  0    0    8192 2024-03-07 15:30:23  .     (tag 2)
drwxr-xr-x   2  0    0    8192 2024-03-07 15:30:23  ..    (tag 2)
```

```
adv> ls /usr/src
drwxr-xr-x   4  0    0    8192 2024-03-08 09:11:04  .      (tag 47)
drwxr-xr-x  12  0    0    8192 2024-03-07 15:30:23  ..     (tag 2)
drwxr-xr-x   3  0    0    8192 2024-03-08 09:11:04  sys    (tag 51)
drwxr-xr-x   2  0    0    8192 2024-03-08 09:11:08  lib    (tag 52)
-rw-r--r--   1  0    0   12288 2024-03-08 09:11:09  Makefile (tag 53)
```

Columns: permissions, link count, uid, gid, size, mtime, name, tag.

### `ls <path> -l`

Long listing.  Same columns as above, always one entry per line.

### `dir <tag>`

Dump all raw directory entries in the directory bitfile at tag `<tag>`,
regardless of whether the directory is reachable from `/`.  Useful for
orphaned directories.

```
adv> dir 2
Directory tag=2 (fileset "default"), 8192 bytes, 1 page:

page 0  (vdBlk=160):
  offset  size  namecount  tag_num  name
  ------  ----  ---------  -------  ----
  0       12    1          2        .
  12      12    2          2        ..
  24    8144    0          0        (free, 8144 bytes)

  trailer (off 8180):
    lastEntry_offset  24
    largestFreeSpace  8144
    pageType          1 (ADVFS_DIR_PAGE_SEQ ✓)
```

Free entries (`tag_num==0`) are shown with `(free, N bytes)`.
Active entries show the hidden `advfs_tag_t` (num+seq) that follows the name.

### `dir <tag> lookup <name>`

Look up a single name in the directory at `<tag>`.  Returns the entry if
found, or `ADVFS_E_NOENT` if not.

```
adv> dir 47 lookup sys
Found: name="sys" tag={num=51, seq=0x8003} size=24 namecount=3
Hidden tag at entry offset 16: {num=51, seq=0x8003}
```

The hidden `advfs_tag_t` is located using `ADVFS_DIR_ENTRY_TAG_OFF(namecount)`
from `ods_dir.h`.

---

## 6. Log Commands

### `log`

Print the log header from both the page header and trailer of the first log
page.  Locates the log bitfile via `ftxLogTag` from `BSR_DMN_MATTR`.

```
adv> log
FTX Log (tag {num=4, seq=0x8001}, 512 pages, 4194304 bytes)
  first log page: vdBlk=208, block 208

Page 0 header (advfs_log_pg_hdr_t):
  thisPageLSN   {num=128}
  pgType        3 (ADVFS_PGT_FTXLOG ✓)
  dmnId         {1709823023, 451234}
  pgSafe        1 (ADVFS_LOG_CLEAN)
  chkBit        0
  curLastRec    47   (word offset of last written record)
  prevLastRec   35
  firstLogRec   {page=0, offset=0, lsn={num=64}}

Page 0 trailer (advfs_log_pg_trlr_t):
  pgType        3 (ADVFS_PGT_FTXLOG ✓)
  dmnId         {1709823023, 451234}
  lsnOverwriteVal[0..14]  saved LSNs for blocks 1-15

Log is CLEAN (pgSafe=1).  No recovery needed.
```

A `pgSafe=0` (ADVFS_LOG_DIRTY) indicates the log page was in the process of
being written when the system stopped.  Use `log replay --dry-run` to inspect
pending operations.

### `log records`

Scan all log records on all dirty log pages, printing each record header.
Records are read using the iterator from `include/advfs/ods_log.h`.

```
adv> log records
Scanning log (512 pages, 2022 words/page)...

Page 0:
  rec  0  off=  0  wordCnt=12  lsn={64}  seg=0  firstSeg={0,0,{64}}
           prevRec={0,0,{0}}  prevClientRec={0,0,{0}}
  rec  1  off= 12  wordCnt=14  lsn={66}  seg=0  firstSeg={0,12,{66}}
           prevRec={0,0,{64}}
  rec  2  off= 26  wordCnt=10  lsn={68}  seg=0  firstSeg={0,26,{68}}
  ...
  rec  3  off= 47  wordCnt=0   (end sentinel)

Page 0 curLastRec=47 ✓ (matches header)

Total: 3 records, 3 complete transactions.
```

LSNs increment by 2 (effective 31-bit range, as documented in `ods.h`).

### `log records --verbose`

Print each record header in full field-by-field detail.

### `log replay --dry-run`

Show what a journal replay would do without modifying the image.  Identifies
complete and incomplete transactions; reports which blocks would be modified.

```
adv> log replay --dry-run
FTX Log replay (dry-run)

Scanning log for incomplete transactions...
  LSN {64}: transaction COMPLETE (3 segments, redo only)
  LSN {66}: transaction COMPLETE (1 segment)
  LSN {68}: transaction COMPLETE (1 segment)

No incomplete transactions found.
Result: log is clean, no replay needed.
Exit code: 0
```

If incomplete transactions exist:

```
adv> log replay --dry-run
FTX Log replay (dry-run)

  LSN {128}: transaction INCOMPLETE (segment 0 of 2, MORE_SEGS set, no seg 1)
    Would undo: block 352, bytes 0-291 (mcell redo record)

1 incomplete transaction.  Replay would undo 1 operation.
Run: advfs_replay <image>   to apply replay.
Exit code: 1
```

---

## 7. Verify and Analysis Commands

### `verify`

Run all `advfs_*_validate()` checks from `include/advfs/ods_validate.h`
against every readable structure in the image.  Exits 0 if all checks pass,
non-zero if any fail.

Checks performed, in order:

1. **domain_root** (`advfs_domain_root_validate`)
   - `magic == MSFS_MAGIC`
   - `ods_version` in `[FIRST_VALID_FS_VERSION, LAST_VALID_FS_VERSION]` (3–4)
   - `rbmt_blk == MSFS_RESERVED_BLKS` (32)
   - CRC32C of bytes 0–59

2. **vol_member** (`advfs_vol_member_validate`) for each volume entry
   - `vdIndex` in `[1, ADVFS_MAX_VDI]`
   - `state` ≤ `ADVFS_VD_STATE_MAX` (4)
   - `vdBlkCnt > 0` and does not exceed device size

3. **bmt_page** (`advfs_bmt_page_validate`) for every BMT/RBMT page
   - `megaVersion` in `[3, 4]`
   - `freeMcellCnt` ≤ `ADVFS_BSPG_CELLS` (28)

4. **vol_attr** (`advfs_vol_attr_validate`) for each `BSR_VD_ATTR` record
   - `vdIndex` in `[1, ADVFS_MAX_VDI]`
   - `vdBlkCnt > 0` and ≤ device block count

5. **tag_page** (`advfs_tdir_pg_hdr_validate`) for every tag directory page
   - `nextFreeMap` ≤ `ADVFS_TD_TAGS_PG` (1022)
   - `numAllocTMaps` ≤ `ADVFS_TD_TAGS_PG`
   - `numDeadTMaps` ≤ `numAllocTMaps`

6. **tag_record** (`advfs_tag_record_validate`) for every in-use slot
   - `seqNo & ADVFS_TD_IN_USE` is set
   - `vdIndex` in `[1, ADVFS_MAX_VDI]`

7. **dir_block** (`advfs_dir_block_validate`) for every directory page trailer
   - `pageType == ADVFS_DIR_PAGE_SEQ` (1)
   - `lastEntry_offset < ADVFS_DIR_USABLE_SZ` (8180) and 4-byte aligned
   - `largestFreeSpace` ≤ `ADVFS_DIR_USABLE_SZ`

8. **dir_entry** (`advfs_dir_entry_validate`) for every directory entry
   - `size ≥ ADVFS_DIR_ENTRY_MIN` (12) and 4-byte aligned
   - `namecount` ≤ `ADVFS_DIR_MAX_NAME` (255)
   - Active entries: `size ≥ ADVFS_DIR_ENTRY_MIN_ACTIVE` (20)

9. **log_header** (`advfs_log_header_validate`) for every log page header
   - `pgType == ADVFS_PGT_FTXLOG` (3)
   - `pgSafe ≤ ADVFS_LOG_CLEAN` (1)
   - `curLastRec` in `[-1, ADVFS_DATA_WORDS_PG)` (2022)
   - `prevLastRec` in `[-1, ADVFS_DATA_WORDS_PG)`
   - `firstLogRec.offset < ADVFS_DATA_WORDS_PG`

10. **fileset_entry** (`advfs_fileset_entry_validate`) for each fileset
    - `state` ≤ `ADVFS_BFS_STATE_MAX` (3)
    - `setName[0] != '\0'`
    - `setName[ADVFS_BFS_NAME_SZ-1] == '\0'`

```
adv> verify
Verifying /data/advfs/testdomain.img...
  [OK] domain_root  magic=0x11081953  version=4  crc32c ✓
  [OK] vol_member   vd=1  blocks=2097152  state=DISMOUNTED
  [OK] bmt_page     page=0  megaVersion=4  freeMcellCnt=25
  [OK] vol_attr     vd=1  vdBlkCnt=2097152  stgCluster=128
  [OK] tag_page     page=0  numAllocTMaps=7  numDeadTMaps=0
  [OK] tag_record   7 in-use slots checked
  [OK] dir_block    2 directory pages checked
  [OK] dir_entry    4 entries checked (2 active, 2 free)
  [OK] log_header   512 log pages checked  pgSafe=CLEAN
  [OK] fileset_entry  name="default"  state=VALID

All checks passed.  Exit code: 0
```

Error example:

```
adv> verify
  [OK]  domain_root
  [ERR] bmt_page  page=7  megaVersion=0  (expected 3..4)
        advfs_bmt_page_validate returned ADVFS_E_BAD_VERSION
        at block 144 (byte offset 0x00012000)

1 error found.  Exit code: 1
```

Error codes reported by `verify`:

| Code | Constant              | Meaning                                |
|------|-----------------------|----------------------------------------|
| 0    | `ADVFS_E_OK`          | No error                               |
| 1    | `ADVFS_E_BAD_MAGIC`   | Wrong magic number or page type        |
| 2    | `ADVFS_E_BAD_VERSION` | Unsupported ODS version                |
| 3    | `ADVFS_E_BAD_CHECKSUM`| CRC32C mismatch (domain_root only)     |
| 4    | `ADVFS_E_SIZE_OVERFLOW`| Field value exceeds device size        |
| 7    | `ADVFS_E_CORRUPT`     | Structural inconsistency               |
| 10   | `ADVFS_E_LEGACY_IMAGE`| Legacy Tru64 image without domain_root |

### `verify --legacy`

Accept images where `domain_root.magic==0` (legacy Tru64/original AdvFS
images predating the NetBSD port).  Falls back to BMT discovery: reads RBMT
page 0 (block 32), checks for `MSFS_MAGIC` at byte 1372 of the fake superblock
(`MSFS_MAGIC_OFFSET`), then parses `BSR_DMN_ATTR`.  Reports
`ADVFS_E_LEGACY_IMAGE` as informational rather than fatal.

### `frag`

Report fragmentation for every regular file in the fileset.  A file with
more than one extent is fragmented.  Files with a single extent (or no data)
are not listed unless `--all` is given.

```
adv> frag
Fragmentation report (fileset "default"):

TAG    NAME                  SIZE       EXTENTS  FRAG%
53     /usr/src/Makefile     12288 B    3        200%
62     /usr/src/lib/libc.a   524288 B   7        600%

2 fragmented files.  Total extents: 10 (ideal: 2).
Run 'tag <n> extents' for detail on any file.
```

The FRAG% is `(extents - 1) * 100 / max(extents-1, 1)`.  Zero means no
fragmentation.  A file with 3 extents instead of 1 is 200% fragmented.

### `orphans`

Find tags that are in-use in the tag directory but not reachable from any
directory entry.  These are typically files that were unlinked while open
and never had their storage reclaimed (e.g. after a crash).

```
adv> orphans
Scanning tag directory (fileset "default")...
  7 in-use tags
  5 reachable from /

Orphaned tags:
  TAG  SEQNO   VD  MCELL    NOTES
  71   0x8002  1   {0,12}   (no directory entry)
  88   0x8001  1   {0,17}   (no directory entry)

2 orphaned tags.  Use 'tag <n>' to inspect.
```

### `space`

Report space usage: allocated, free, and fragmentation summary.

```
adv> space
Space report (vd=1, image: /data/advfs/testdomain.img)

  Volume size:         2097152 blocks  (1024 MiB)
  AdvFS reserved:           32 blocks  (16 KiB)
  Metadata (RBMT+BMT): 128 blocks      (64 KiB)
  Log:                8192 blocks      (4 MiB)
  Tag directories:      32 blocks      (16 KiB)
  User data:           288 blocks      (144 KiB)
  Free (SBM):       1680288 blocks     (820 MiB)

  stgCluster:  128 blocks per SBM bit
  SBM size:    16384 bytes (1 page)
```

### `crossref`

Cross-reference check: verify that every `vdIndex+bfMCId` pointer in every
in-use tag record slot actually points to a valid mcell, and that the mcell's
`tag` field matches the pointing tag record.

```
adv> crossref
Cross-reference check (fileset "default"):
  Checking 7 tag records against BMT...
  [OK] tag 1 -> {vd=1, page=0, cell=4}  mcell.tag={1,0x8001} ✓
  [OK] tag 2 -> {vd=1, page=0, cell=5}  mcell.tag={2,0x8001} ✓
  ...

All 7 cross-references valid.
```

---

## 8. Export and Scripting

### `export json`

Dump the entire domain/fileset tree as JSON to stdout.  Suitable for
post-processing with `jq`.

```
adv> export json
{
  "domain": {
    "magic": "0x11081953",
    "ods_version": 4,
    "domain_id": {"tv_sec": 1709823023, "tv_usec": 451234},
    "domain_uuid": "6ba7b810-9dad-11d1-80b4-00c04fd430c8",
    "vd_count": 1,
    "log_pages": 512
  },
  "volumes": [
    {
      "vdIndex": 1, "vdBlkCnt": 2097152, "stgCluster": 128,
      "state": "DISMOUNTED", "maxPgSz": 16, "bmtXtntPgs": 4
    }
  ],
  "filesets": [
    {
      "tag": {"num": 6, "seq": 32769},
      "name": "default",
      "state": "VALID",
      "cloneId": 0,
      "cloneCnt": 0,
      "uid": 0, "gid": 0, "mode": "0755",
      "tags": [
        {"num": 2, "seq": 32769, "extents": 1, "size": 8192}
      ]
    }
  ]
}
```

### `export json domain`

Export only the domain and volume sections (no fileset scan).  Faster for
large domains where you need only top-level identity.

### `export json fileset <name>`

Export only the named fileset, including all tags and their extents.

### `export json tag <n>`

Export a single tag as JSON:

```json
{
  "tag": {"num": 2, "seq": 32769},
  "fileset": "default",
  "mcell": {"vd": 1, "page": 0, "cell": 5},
  "extents": [
    {"bfPage": 0, "vdBlk": 160},
    {"bfPage": 1, "vdBlk": 4294967295}
  ]
}
```

### `source <script>`

Read and execute advfsdb commands from `<script>`, one command per line.
Lines beginning with `#` are comments.  Blank lines are ignored.
If any command returns a non-zero exit code, `source` stops and returns
that code.

```
# check-image.advfsdb
verify
domain
fileset
log
```

```
$ advfsdb testdomain.img source check-image.advfsdb
[OK] verify: all checks passed
...
```

---

## 9. Repair Commands (`--rw` Required)

All commands in this section require `advfsdb --rw <image>`.  They modify the
image in place.  Always run `verify` before and after any repair.

### `repair tag <n> mcell <vd> <page> <cell>`

Rewrite the `vdIndex+bfMCId` fields of tag record slot `n` to point to the
given mcell.  Use this to reconnect a tag whose pointer was corrupted.

```
$ advfsdb --rw testdomain.img
adv> repair tag 53 mcell 1 0 12
  Old: vdIndex=0  bfMCId={page=0, cell=0}  (corrupt: vdIndex=0)
  New: vdIndex=1  bfMCId={page=0, cell=12}
  Writing tag directory page 0...
  Verifying: advfs_tag_record_validate -> ADVFS_E_OK ✓
Repair complete.
```

Per rule 6 (CLAUDE.md): every repair write is immediately read back and
validated before `repair` returns success.

### `repair domain_root`

Recompute and write a fresh `advfs_domain_root_t` to byte 0 of the fake
superblock.  Preserves all fields except `crc32c`, which is recomputed.
Use only when the CRC is wrong but all other fields are believed correct.

```
adv> repair domain_root
  Recomputing CRC32C over bytes 0-59...
  Old crc32c: 0xdeadbeef
  New crc32c: 0xd3f2a41c
  Writing block 16...
  Verifying: advfs_domain_root_validate -> ADVFS_E_OK ✓
Repair complete.
```

### `repair log --reset`

Zero-fill the log (set all log pages to `pgSafe=ADVFS_LOG_CLEAN` with
`curLastRec=-1`).  Use only as a last resort when the log is unreadable
and you have verified that all transactions have already been committed
(e.g. all `BSR_*` records in the BMT are self-consistent).

```
adv> repair log --reset
WARNING: This destroys all pending journal entries.
Type 'yes' to confirm: yes
  Zeroing 512 log pages (4194304 bytes)...
  Written: 512/512 pages ✓
Repair complete.
```

### `salvage <outdir>`

Extract all reachable file data to `<outdir>`, preserving directory structure.
Files are written using their tag numbers as filenames if the name cannot be
recovered from the directory.  Does not modify the image (works without `--rw`).

```
adv> salvage /tmp/recovery
Salvage mode (read-only, fileset "default"):
  Scanning tag directory: 7 in-use tags
  Building directory tree from tag 2 (root)...
  /tmp/recovery/usr/src/Makefile          (tag 53, 12288 bytes) ✓
  /tmp/recovery/usr/src/lib/libc.a        (tag 62, 524288 bytes) ✓
  /tmp/recovery/_orphan_71                (tag 71, no dir entry) ✓
  /tmp/recovery/_orphan_88                (tag 88, no dir entry) ✓

4 files salvaged.  2 orphans recovered.
```

---

## 10. Scripting advfsdb for CI

### Exit codes

| Code | Meaning                                                      |
|------|--------------------------------------------------------------|
| 0    | All commands succeeded (verify: clean, log: clean, etc.)     |
| 1    | One or more verify errors found; or structural error         |
| 2    | I/O error opening or reading the image                       |
| 3    | Bad invocation (unknown command, missing argument)           |

### Non-interactive use

Any command may be passed on the command line; advfsdb runs it and exits:

```sh
advfsdb testdomain.img verify
advfsdb testdomain.img domain
advfsdb testdomain.img export json > domain.json
```

### CI verify pattern

```sh
#!/bin/sh
set -e
advfsdb "$IMAGE" verify
advfsdb "$IMAGE" log replay --dry-run
echo "Image OK"
```

### Parsing JSON export

```sh
# Check ODS version
advfsdb "$IMAGE" export json domain \
  | jq '.domain.ods_version'

# List all fileset names
advfsdb "$IMAGE" export json \
  | jq -r '.filesets[].name'

# Count extents for tag 53
advfsdb "$IMAGE" export json tag 53 \
  | jq '.extents | length'
```

### Source script pattern

Create a script file `check.advfsdb`:

```
# check.advfsdb — run on every CI image
verify
domain
fileset
log
```

Then:

```sh
advfsdb "$IMAGE" source check.advfsdb && echo "PASS" || echo "FAIL"
```

---

## 11. Common Debugging Workflows

### Workflow 1: First look at an unknown image

```sh
$ advfsdb unknown.img domain
```

If this prints domain identity: the image has a valid `advfs_domain_root_t`.
If it prints `ADVFS_E_LEGACY_IMAGE`: the image predates the NetBSD port's
domain_root.  Re-run with `--legacy` to use BMT discovery.
If it prints `ADVFS_E_BAD_MAGIC`: the image may not be AdvFS at all, or block
16 is corrupt.  Try `block 16` to inspect the raw bytes.

### Workflow 2: Determine if a volume is clean

```sh
$ advfsdb image.img verify && advfsdb image.img log replay --dry-run
```

Both must exit 0 for the image to be clean.  A `state=MOUNTED`
(value 1) in `volumes` combined with a non-clean log means an unclean
shutdown occurred and replay is needed.

### Workflow 3: Trace a path to a file

```sh
adv> ls /usr/src/lib
adv> dir 52 lookup libc.a        # dir 52 = /usr/src/lib
adv> tag 62                      # inspect tag 62 = libc.a
adv> tag 62 extents              # show extent map
```

### Workflow 4: Inspect a raw block at a known offset

The fake superblock is always at block 16:

```sh
adv> block 16 as domain_root     # parse domain anchor
adv> block 16                    # raw bytes
```

The first RBMT page is always at block 32 (`MSFS_RESERVED_BLKS`):

```sh
adv> block 32 as bmt_page        # parse RBMT page 0 with 28 mcells
```

To find a specific mcell, compute:

```
byte offset = 32*512 + 16 + (cell_index * 292)
```

where 16 = `sizeof(bmt_page header)` and 292 = `sizeof(advfs_mcell_t)`.

### Workflow 5: Recover files from a corrupt image

1. Run `verify` to identify which structures are corrupt.
2. Run `salvage /tmp/recovery` to extract all reachable file data.
3. For orphaned tags shown in `orphans`, run `tag <n> data` to inspect
   content before deciding to include in salvage.
4. If the tag directory is damaged, use `crossref` to identify which
   tag-to-mcell pointers are broken, then `repair tag <n> mcell ...` to
   reconnect them (requires `--rw`).

### Workflow 6: Interpret a log page manually

```sh
adv> block 208 as log_page       # first log page (computed from ftxLogTag extents)
adv> log records
adv> log records --verbose       # full field-by-field dump per record
```

Each record is an `advfs_log_rec_hdr_t` (48 bytes, `ADVFS_LOG_REC_HDR_WORDS=12`
words).  The `wordCnt` field advances to the next record; `wordCnt==0` is the
end sentinel.  Multi-page records are linked by `ADVFS_LOG_MORE_SEGS` (bit 31
of `segment`).

---

## See Also

- [`include/advfs/ods.h`](../../include/advfs/ods.h) — all on-disk struct definitions
- [`include/advfs/ods_validate.h`](../../include/advfs/ods_validate.h) — validate functions used by `verify`
- [`include/advfs/ods_log.h`](../../include/advfs/ods_log.h) — log page iterator (`advfs_log_iter_next`)
- [`include/advfs/ods_dir.h`](../../include/advfs/ods_dir.h) — directory entry helpers
- [`include/advfs/ods_extent.h`](../../include/advfs/ods_extent.h) — extent lookup (`advfs_extent_lookup`)
- [`docs/10_ods/on_disk_layout.md`](../10_ods/on_disk_layout.md) — on-disk layout reference
- [`docs/10_ods/structures/log_header.md`](../10_ods/structures/log_header.md) — FTX log structure notes
- [`tools/advfsdb/CLAUDE.md`](../../tools/advfsdb/CLAUDE.md) — implementation guide
