# AdvFS Directory On-Disk Structures

A directory in AdvFS is a regular bitfile (same extent map, same mcell chain as
any other file) whose content follows the format described here.  The format is
documented as an on-disk structure in the comment at the top of
[fs_dir.h](../../../../src/sys/external/gpl2/msfs/dist/msfs/fs_dir.h).
The two structures defined in the port header live in
[include/advfs/ods.h](../../../../include/advfs/ods.h) (spec_006).

All multi-byte fields are **little-endian** (native Tru64/Alpha byte order).
On big-endian hosts use `ADVFS_R32()` / `ADVFS_W32()` from `ods_endian.h`.

---

## 1. Directory page overview

A directory bitfile is a sequence of 8192-byte pages (`ADVFS_PGSZ`).  Each page
holds a packed sequence of variable-length directory entries followed by a
12-byte page trailer at the very end of the page.

```
Directory page (8192 bytes)
+----------------------------------------------------------+
|  entry 0   (variable length, >= 12 bytes, 4-byte aligned)|  byte 0
|  entry 1   ...                                           |
|  entry 2   ...                                           |
|  ...                                                     |
|  (free space)                                            |
+----------------------------------------------------------+
|  advfs_dir_block_t (12 bytes)                            |  byte 8180
+----------------------------------------------------------+
                                                              byte 8192
```

Key constants:

```
ADVFS_PGSZ             = 8192   page size in bytes
ADVFS_DIR_BLOCK_OFF    = 8180   byte offset of page trailer (ADVFS_PGSZ - 12)
ADVFS_DIR_USABLE_SZ    = 8180   usable entry region (== ADVFS_DIR_BLOCK_OFF)
ADVFS_DIRBLKSIZ        = 512    entry boundary: entries never cross this line
ADVFS_DIR_MAX_NAME     = 255    maximum file name length in bytes
ADVFS_DIR_ENTRY_MIN    = 12     minimum size of any entry (free or active)
ADVFS_DIR_ENTRY_MIN_ACTIVE = 20 minimum size of an active 1-character entry
```

Entries are packed in random order (not sorted).  The `lastEntry_offset`
field in the page trailer gives a quick path to the last entry without
scanning the whole page.

---

## 2. advfs_dir_entry_t — directory entry header

**Original names:** `directory_header` + `fs_dir_entry` in `fs_dir.h`

Defined in `ods.h` as `advfs_dir_entry_t` (263 bytes total including the
maximum-length name array).  The **actual on-disk footprint** of any entry is
`entry->size` bytes, not 263 bytes; the struct is sized for the maximum name.

```
Byte offset  Size  Field       Type      Description
-----------  ----  ---------   --------  -----------
0            4     tag_num     uint32_t  tag.num of this file; 0 = free/deleted
4            2     size        uint16_t  total record size, 4-byte aligned
6            2     namecount   uint16_t  length of name in bytes (0-255)
8            255   name[]      char[]    file name, NOT NUL-terminated
```

Total struct size: 263 bytes.  Actual on-disk size: `entry->size` bytes.

**Validation macro** (from `fs_dir.h`, `FS_DIR_SIZE_OK`):

```c
/* invalid if size would overflow the current 512-byte block, or size
 * is not 4-byte aligned, or size is smaller than header + sizeof(int) */
#define FS_DIR_SIZE_OK(size, offset) \
    ((size) > DIRBLKSIZ - ((offset) & (DIRBLKSIZ-1)) || \
     (size) & 3 || \
     (size) < (sizeof(directory_header) + sizeof(int)))
```

Translated to port constants: `size` must be ≥ `ADVFS_DIR_ENTRY_MIN` (12),
4-byte aligned, and must not cause the entry to cross a 512-byte block
boundary.

---

## 3. On-disk entry byte layout (variable-length)

The full on-disk layout of one active entry is:

```
 Byte  Size  Content
------  ----  -------------------------------------------------------
     0     4  tag_num       (advfs_dir_entry_t.tag_num)
     4     2  size          (advfs_dir_entry_t.size; total entry bytes)
     6     2  namecount     (advfs_dir_entry_t.namecount; N = 1..255)
     8     N  name[0..N-1]  (file name bytes; NOT NUL-terminated)
   8+N   P=0..3 padding     (4 - (N % 4)) bytes; always 1, 2, 3, or 4)
  8+N+P    8  full bfTagT   (advfs_dir_entry_t full tag: num + seq)
                            (= advfs_tag_t, 8 bytes; from dir_ent_end)
```

**Padding rule:** The name is padded to the next 4-byte boundary.  Because
`N` is 1–255, padding `P = 4 - (N % 4)` is always in `[1, 4]` — even when
`N % 4 == 0`, one full 4-byte pad word is added so the tag is always aligned
and separated from the name.

**Entry size formula:**

```
size = 8                          (header)
     + namecount                   (name bytes)
     + (4 - (namecount % 4))       (pad; always 1-4)
     + 8                           (full advfs_tag_t)
     → minimum active size = 8 + 1 + 3 + 8 = 20  (ADVFS_DIR_ENTRY_MIN_ACTIVE)
```

**Example:** entry for `"."` (namecount=1):

```
 Byte  Value   Field
    0  0x01 0x00 0x00 0x00   tag_num = 1 (root dir)
    4  0x14 0x00             size = 20
    6  0x01 0x00             namecount = 1
    8  0x2E                  name[0] = '.'
    9  0x00 0x00 0x00        pad (3 bytes to align to 4)
   12  0x01 0x00 0x00 0x00   full tag: num = 1
   16  0x80 0x00 0x00 0x00   full tag: seq = 0x8000 (IN_USE bit set)
```

**GETTAGP macro** (from `fs_dir.h`):

```c
#define GETTAGP(dir_ent_p) \
    (((bfTagT *)((char *)dir_ent_p                          \
                 + sizeof(directory_header)                 \
                 + dir_ent_p->fs_dir_header.fs_dir_namecount \
                 + (4 - (dir_ent_p->fs_dir_header.fs_dir_namecount % 4)))))
```

In port terms: `(advfs_tag_t *)((char *)entry + 8 + namecount + pad)`.

**Port helper** (from `ods_dir.h`):

```c
/* Macro to compute byte offset of the full tag within an entry */
#define ADVFS_DIR_ENTRY_TAG_OFF(namecount) \
    (8U + (namecount) + (4U - ((namecount) % 4U)))

/* Inline to return a pointer to the full tag */
static inline const advfs_tag_t *
advfs_dir_entry_tag(const advfs_dir_entry_t *e)
{
    return (const advfs_tag_t *)
        ((const char *)e + ADVFS_DIR_ENTRY_TAG_OFF(e->namecount));
}
```

---

## 4. advfs_dir_block_t — page trailer

**Original name:** `struct dir_rec` (`dirRec`) in `fs_dir.h`

Stored at byte `ADVFS_DIR_BLOCK_OFF` (8180) of every directory page.
The **last field** `pageType` is always the final word on the page.

```
Byte offset  Size  Field              Type      Description
(in struct)  ----  -----------------  --------  -----------
0            4     lastEntry_offset   uint32_t  byte offset of last entry in page
4            4     largestFreeSpace   uint32_t  size of largest free region (bytes)
8            4     pageType           uint32_t  always ADVFS_DIR_PAGE_SEQ (1)
```

Total size: 12 bytes.

```
Directory page (8192 bytes), last 16 bytes:
           ...
+-------------------------------+
|  (last entry or free space)   |  bytes 8164..8179
+-------------------------------+
| lastEntry_offset  (4)         |  byte 8180
| largestFreeSpace  (4)         |  byte 8184
| pageType          (4)         |  byte 8188  ← always last word on page
+-------------------------------+
                                   byte 8192
```

`lastEntry_offset` allows `msfs_readdir` to skip from the trailer directly to
the last entry for quick reverse traversal without scanning the whole page.

`largestFreeSpace` is used by `seq_search` / `insert_seq` when deciding whether
a page has room for a new entry, avoiding a full scan before the insert.

---

## 5. struct fs_stat (statT) — per-file metadata

**Original name:** `struct fs_stat` / `statT` in `fs_dir.h` (line 70).

This structure holds the stat information for one AdvFS file.  It is stored as
the `dir_stats` member of the in-kernel `fsContext` structure (fs_dir.h line
187).  On disk it is persisted in the BMT `BSR_ATTR` record (type 2) for each
file.  The structure is **not** defined in `ods.h`; it belongs to the FS layer,
not the BS layer.

The comment in `fs_dir.h` reads: *"NOTE this is an on-disk structure and all
sizes are for tru64 alpha"*.  Fields use native Tru64/Alpha types (LP64):
`off_t` and `time_t` are 8-byte (`long`); `mode_t`, `uid_t`, `gid_t`, `u_int`,
`int` are 4-byte; `bfTagT` is 8 bytes.  The struct uses **natural alignment**
(not `__attribute__((packed))`).

```
Byte offset  Size  Field                Type      Description
-----------  ----  -------------------  --------  ---------------------------
0            8     advfs_st_ino         bfTagT    tag of this file (num + seq)
8            4     advfs_st_mode        mode_t    file type and permission bits
12           4     advfs_st_uid         uid_t     owner user ID
16           4     advfs_st_gid         gid_t     owner group ID
20           4     advfs_st_rdev        dev_t     device (special files only)
24           8     advfs_st_size        off_t     file size in bytes
32           8     advfs_st_atime       time_t    last access time (seconds)
40           4     advfs_st_uatime      int       access time microseconds
44           4     (alignment pad)      --        pad to 8-byte boundary
48           8     advfs_st_mtime       time_t    last modification time (sec)
56           4     advfs_st_umtime      int       modification time microseconds
60           4     (alignment pad)      --        pad to 8-byte boundary
64           8     advfs_st_ctime       time_t    last status change time (sec)
72           4     advfs_st_uctime      int       status change microseconds
76           4     advfs_st_flags       u_int     user-defined flags (chflags)
80           8     dir_tag              bfTagT    tag of parent directory
88           4     fragId               bfFragIdT fragment file slot handle
92           4     st_nlink             u_int     hard link count
96           4     fragPageOffset       uint32T   page offset within frag file
100          4     st_unused_2          uint32T   reserved; must be zero
---          ---   ---                  ---       ---
104                total size
```

**Notes on alignment:** `time_t` has 8-byte alignment on Alpha.  The 4-byte
`int` fields interleaved with `time_t` values (`uatime`, `umtime`, `uctime`)
cause 4-byte alignment gaps before each subsequent `time_t`.  The layout above
assumes the Tru64/Alpha (LP64) ABI; do not assume it matches any NetBSD ABI.

**Port adaptation:** The NetBSD port defines its own per-vnode metadata
structure (`advfs_node_t`) that carries equivalent fields using NetBSD-native
types (`kauth_cred_t`, `nlink_t`, etc.).  `struct fs_stat` is not exposed from
the port's public headers; it appears only in the FS-layer sources during
reading and writing of BMT attribute records.

**Flags bits** (`advfs_st_flags`, from fs_dir.h comment):

```
0x10000000   reserved for AUTOFS
0x20000000   reserved for AUTOFS
```

**`bfFragIdT`** (`fragId`): a 4-byte handle into the fileset's fragment file
(`uint32T frag` in `bs_public.h`).  The fragment file stores the tail of a
file whose size is not a multiple of `ADVFS_PGSZ` (8192 bytes).

---

## 6. Alignment rules: the 512-byte block boundary constraint

AdvFS directory entries must **never span a 512-byte block boundary**.  This is
enforced by `FS_DIR_SIZE_OK()` and the `insert_seq` / `seq_search` routines.

```
512-byte blocks within a directory page:
+--------+--------+--------+--------+...+--------+  (16 blocks = 8192 B)
| blk 0  | blk 1  | blk 2  | blk 3  |   | blk 15 |
+--------+--------+--------+--------+...+--------+
^        ^        ^        ^                      ^
0       512      1024     1536                  8192
```

Consequence: if the remaining space in the current 512-byte block is smaller
than the minimum entry size (`ADVFS_DIR_ENTRY_MIN` = 12 bytes), a free-slot
entry must be written to fill the block, and the new active entry begins at
the next block.

Free entries that act as block fillers carry `tag_num = 0` and `size` equal to
the remaining space in the block.

---

## 7. Free and deleted entry slots

A directory slot is free or deleted when `tag_num == 0`.

```
Active entry:   tag_num != 0, size covers (header + name + pad + tag)
Free/deleted:   tag_num == 0, size covers the entire free run (no name stored)
```

Free slots are created by:
1. `msfs_remove` / `msfs_rmdir`: sets `tag_num = 0`, merges adjacent free
   slots via `glom_dir_entries()`.
2. Block-boundary fill: a `tag_num = 0` pad entry is written to fill the
   remainder of a 512-byte block when an active entry would cross it.

`glom_dir_entries()` uses the flags `SKIP_LOST_SPACE_GLOM`,
`UPDATE_LAST_ENTRY`, `LOST_SPACE_FOUND`, and `SPACE_NEEDS_GLOMMING` to
track whether adjacent free entries have been merged and to update the page
trailer accordingly.

---

## 8. NFS file handle (msfs_fid)

**Original name:** `struct msfs_fid` in `fs_dir.h` (line 363).

AdvFS encodes the NFS file handle as a tag; this makes `fhtovp` / `vptofh`
trivial: the tag is the entire file identity.

```
Byte offset  Size  Field          Type      Description
-----------  ----  -------------  --------  -----------------------------------
0            2     msfs_fid_len   u_short   sizeof(struct msfs_fid) = 10
2            8     msfs_fid_tag   bfTagT    tag of the bitfile (num + seq)
```

Total size: 10 bytes (no padding on Tru64/Alpha because `u_short` is 2 bytes
and `bfTagT` starts at a 2-byte aligned offset).

The `msfs_fid_tag.seq` field provides generation-number semantics: if the file
is deleted and its tag slot reused, the sequence number increments (with the
`ADVFS_TD_IN_USE` bit set), so a stale NFS file handle carrying the old `seq`
will fail the tag lookup and return `ESTALE`.

---

## 9. Full page example (annotated)

```
Offset  Bytes  Content
------  -----  -------------------------------------------------------
   0    20     entry: "."       tag=1 (root dir); size=20, namecount=1
  20    24     entry: ".."      tag=1 (root dir); size=24, namecount=2
  44    24     entry: "foo"     tag=5;             size=24, namecount=3
  68    --     (more entries follow in random order)
  ...
8180    12     advfs_dir_block_t trailer:
                 lastEntry_offset = 68  (example)
                 largestFreeSpace = 8112 (example: most of page is free)
                 pageType         = 1   (ADVFS_DIR_PAGE_SEQ)
```

**"." entry breakdown** (size=20, namecount=1):

```
 off 0:  01 00 00 00   tag_num = 1
 off 4:  14 00         size = 20
 off 6:  01 00         namecount = 1
 off 8:  2E            '.'
 off 9:  00 00 00      pad (3 bytes → P = 4 - 1%4 = 3)
 off 12: 01 00 00 00   full tag: num = 1
 off 16: 00 80 00 00   full tag: seq = 0x8000 (IN_USE bit)
```

---

## References

| File | Relevant symbols |
|------|-----------------|
| `include/advfs/ods.h` (spec_006) | `advfs_dir_entry_t`, `advfs_dir_block_t`, `ADVFS_DIR_*` constants |
| `src/sys/external/gpl2/msfs/dist/msfs/fs_dir.h` | `directory_header`, `dir_rec`, `fs_stat`, `statT`, `fsContext`, `msfs_fid`, `GETTAGP`, `FS_DIR_SIZE_OK` |
| `docs/10_ods/on_disk_layout.md` | Disk block map; where directory bitfiles live |
| `docs/10_ods/structures/tag_inode.md` | Tag directory: tag number → primary mcell mapping |
| `docs/10_ods/structures/fileset.md` | Fileset entry: `fragBfTag` (frag file for file tails) |
