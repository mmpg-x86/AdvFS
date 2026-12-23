# AdvFS Fileset On-Disk Structures

Reference for the three types that describe a fileset (bitfile set) in the
AdvFS on-disk format.  All definitions live in
[include/advfs/ods.h](../../../include/advfs/ods.h).  Original Tru64/HP-UX
names are in [bs_ods.h](../../../src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h)
and [bs_public.h](../../../src/sys/external/gpl2/msfs/dist/msfs/bs_public.h).

All fields are **little-endian** (native Tru64/Alpha byte order).
On big-endian hosts use `ADVFS_R32()` / `ADVFS_W32()` from `ods_endian.h`.

---

## 1. advfs_bfset_id_t  (16 bytes)

**Original name:** `bfSetIdT` in `bs_public.h`

A fileset identifier is the pair (domain-id, tag-of-tag-directory).  Two
fileset IDs are equal iff both components match (`BS_BFS_EQL` in the original
source).  The ID is embedded verbatim at offset 0 of every
`advfs_fileset_entry_t`.

```
Byte offset  Size  Field       Type                Description
-----------  ----  -----       ----                -----------
0            8     domainId    advfs_domain_id_t   Domain identifier (timeval)
8            8     dirTag      advfs_tag_t         Tag of the BF-set tag dir
```

**Layout diagram (16 bytes):**

```
 0               8              16
 +---------------+---------------+
 |   domainId    |    dirTag     |
 | (tv_sec / usec|  num  |  seq  |
 +---------------+-------+-------+
```

`domainId` is the legacy `struct timeval` domain stamp (seconds at format
time + microseconds), carried unchanged from `bfDomainIdT`.  `dirTag` is the
`advfs_tag_t` of the tag directory bitfile for this fileset; it is also the
`bfSetDirTag` field in `advfs_domain_attr_t` for the root fileset.

---

## 2. advfs_frag_grp_t  (8 bytes)

**Original name:** `fragGrpT` in `bs_public.h`

Each fileset maintains a frag bitfile that packs small files (< 8 KiB) into
1 KiB-aligned slots.  The frag bitfile is divided into fixed-size groups of
16 pages (128 KiB each).  Groups are typed: each holds frags of exactly one
size class (1 K through 7 K) or mixed frags (`BF_FRAG_ANY`).

`advfs_frag_grp_t` is the list head for one frag size class.  Eight of them
are embedded in `advfs_fileset_entry_t`, one per size class (indices 0–7
corresponding to `bfFragT` values `BF_FRAG_ANY` through `BF_FRAG_7K`).

```
Byte offset  Size  Field          Type      Description
-----------  ----  -----          ----      -----------
0            4     firstFreeGrp   uint32_t  First free frag group number
4            4     lastFreeGrp    uint32_t  Last free frag group number
```

**Layout diagram (8 bytes):**

```
 0       4       8
 +-------+-------+
 |first  | last  |
 |FreeGrp|FreeGrp|
 +-------+-------+
```

`firstFreeGrp` and `lastFreeGrp` are frag group numbers (not page numbers).
The sentinel value `BF_FRAG_EOG` (`0xffffffff`) marks an empty list.
A group number is converted to a page number by multiplying by
`BF_FRAG_GRP_PGS` (16).

**Frag size classes** — index into `fragGrps[8]`:

```
fragGrps[0]  BF_FRAG_ANY = 0   mixed / any size
fragGrps[1]  BF_FRAG_1K  = 1   1024-byte frags
fragGrps[2]  BF_FRAG_2K  = 2   2048-byte frags
fragGrps[3]  BF_FRAG_3K  = 3   3072-byte frags
fragGrps[4]  BF_FRAG_4K  = 4   4096-byte frags
fragGrps[5]  BF_FRAG_5K  = 5   5120-byte frags
fragGrps[6]  BF_FRAG_6K  = 6   6144-byte frags
fragGrps[7]  BF_FRAG_7K  = 7   7168-byte frags
```

---

## 3. advfs_fileset_entry_t  (216 bytes)

**Original name:** `bsBfSetAttrT` in `bs_ods.h`
**Record type:** `ADVFS_BSR_BFS_ATTR` (= 8)

This is the primary on-disk descriptor for one fileset.  It is stored as a
`BSR_BFS_ATTR` metadata record in the primary mcell of the fileset's tag
directory bitfile.  Every fileset in a domain has exactly one
`advfs_fileset_entry_t`; clones share the same record type but have
non-zero `cloneId`.

### 3.1 Field table

```
Byte offset  Size  Field               Type               Description
-----------  ----  -----               ----               -----------
0            16    bfSetId             advfs_bfset_id_t   Fileset identifier
16           8     fragBfTag           advfs_tag_t        Tag of frag bitfile
24           8     nextCloneSetTag     advfs_tag_t        Next clone in chain
32           8     origSetTag          advfs_tag_t        Original set (clones only)
40           8     nxtDelPendingBfSet  advfs_tag_t        Next delete-pending fileset
48           2     state               uint16_t           ADVFS_BFS_ODS_* state
50           2     flags               uint16_t           ADVFS_BFS_OD_* flags
52           4     cloneId             uint32_t           0=original, >0=clone index
56           4     cloneCnt            uint32_t           Times original was cloned
60           4     numClones           uint32_t           Current live clone count
64           4     fsDev               uint32_t           Unique device identifier
68           4     freeFragGrps        uint32_t           Free frag group count
72           4     oldQuotaStatus      uint32_t           Legacy quota status (unreliable)
76           4     uid                 uint32_t           Owner UID
80           4     gid                 uint32_t           Owner GID
84           4     mode                uint32_t           Permissions mode (rwxrwxrwx)
88           32    setName             char[32]           NUL-terminated fileset name
120          32    fsContext           uint32_t[8]        Client filesystem context
152          64    fragGrps            advfs_frag_grp_t[8] Frag group list heads
```

**Total: 216 bytes.**

### 3.2 Layout diagram

```
Offset  0                                              215
        +-------+-------+-------+-------+-------+------+
 0      |          bfSetId (16 bytes)                   |
        |   domainId (8)        |   dirTag (8)          |
        +-------+-------+-------+-------+-------+------+
 16     |      fragBfTag        |   nextCloneSetTag     |
        |      (8 bytes)        |      (8 bytes)        |
        +-----------------------+-----------------------+
 32     |      origSetTag       | nxtDelPendingBfSet    |
        |      (8 bytes)        |      (8 bytes)        |
        +-------+-------+-------+-------+-------+------+
 48     |state  | flags | cloneId (4)   | cloneCnt (4) |
        | (2)   |  (2)  |               |              |
        +-------+-------+---------------+--------------+
 60     |numClones (4)  |  fsDev (4)    |freeFragGrps  |
        |               |               |    (4)       |
        +---------------+---------------+--------------+
 72     |oldQuota (4)   |  uid (4)      |   gid (4)    |
        +---------------+---------------+--------------+
 84     |  mode (4)     |                              |
        +---------------+  setName[32] (32 bytes)      |
 88     |                                              |
        +----------------------------------------------+
120     |           fsContext[8] (32 bytes)            |
        +----------------------------------------------+
152     | fragGrps[0] | fragGrps[1] | fragGrps[2] |    |
        |   8 bytes   |   8 bytes   |   8 bytes   |    |
        +-------------+-------------+-------------+    |
        | fragGrps[3] | fragGrps[4] | fragGrps[5] |    |
        +-------------+-------------+-------------+    |
        | fragGrps[6] | fragGrps[7] |                  |
        |   8 bytes   |   8 bytes   |                  |
        +-------------+-------------+-----------------++
216
```

### 3.3 State field (`state`, offset 48)

```
Value  Constant                 Meaning
-----  --------                 -------
0      ADVFS_BFS_ODS_UNKNOWN    Unknown / uninitialised
1      ADVFS_BFS_ODS_VALID      Fileset is active and accessible
2      ADVFS_BFS_ODS_INVALID    Fileset is invalid (not mountable)
3      ADVFS_BFS_ODS_DELETED    Fileset has been deleted
```

Note: value 0 (`BFS_ODS_UNKNONWN`) is misspelt in the original source
(`bs_public.h:238`); the typo is preserved in the constant name.

### 3.4 Flags field (`flags`, offset 50)

```
Bit mask  Constant                   Meaning
--------  --------                   -------
0x0001    ADVFS_BFS_OD_OUT_OF_SYNC   Clone lost a copy-on-write allocation;
                                     clone is now out-of-sync with original.
                                     Clone data must not be trusted.
0x0002    ADVFS_BFS_OD_NOFRAG        Frag file is disabled for this fileset.
                                     Small files are not packed; each gets
                                     its own full 8 KiB BMT page allocation.
0x0010    ADVFS_BFS_OD_OBJ_SAFETY    Newly allocated storage is zeroed on disk
                                     before the file's extent map is updated.
                                     Prevents exposure of stale data on crash.
```

All other bits are reserved and must be zero on write.
`ADVFS_BFS_OD_FLAGS_MASK` (`0x0013`) covers all defined bits.

### 3.5 Clone fields

AdvFS supports point-in-time snapshots called *clones*.  The clone
relationship is encoded in three fields:

```
cloneId = 0           This record describes the original fileset.
cloneId > 0           This record describes a clone; value is the clone index
                      (1-based, assigned at clone creation time).

origSetTag            Valid only when cloneId > 0.  Tag of the original
                      fileset's tag directory.  Used to locate the original
                      for copy-on-write during clone write.

nextCloneSetTag       Tag of the next clone in the singly-linked clone chain
                      rooted at the original.  Nil tag terminates the list.

cloneCnt              Monotonically increasing counter on the original;
                      incremented each time a clone is taken.  Never reset.

numClones             Current number of live clones attached to the original.
                      Decremented when a clone is deleted.
```

### 3.6 Delete-pending chain

When a fileset is deleted while still mounted, it is placed on a
singly-linked list of pending deletions rooted at
`advfs_domain_mattr_t.delPendingBfSet`.  The `nxtDelPendingBfSet` field
chains the entries; a nil tag terminates the list.  The domain mutable
attributes record (`BSR_DMN_MATTR`, `advfs_domain_mattr_t`) holds the
list head.  Recovery at next mount processes and removes pending entries.

### 3.7 Frag bitfile (`fragBfTag`, `fragGrps`)

Each fileset has a dedicated *frag bitfile* (tag stored in `fragBfTag`)
that packs small files into 1 KiB-aligned slots.  The frag bitfile is
divided into groups of 16 pages (128 KiB per group).  Each group holds
frags of exactly one size class.

`fragGrps[i]` is the free-group list head for size class `i` (see
§2 above).  When `ADVFS_BFS_OD_NOFRAG` is set, `fragBfTag` is the nil
tag and all `fragGrps` entries are `{0xffffffff, 0xffffffff}` (empty lists).

### 3.8 setName field

`setName` is a NUL-terminated C string of at most `ADVFS_BFS_NAME_SZ - 1`
(31) characters.  The final byte (`setName[31]`) must always be `'\0'`.
`advfs_fileset_entry_validate()` rejects any entry where `setName[0] == '\0'`
(empty name) or `setName[31] != '\0'` (unterminated).

The root fileset created by `mkfs` uses the name `"default"`.

### 3.9 fsContext field

`fsContext[8]` is 32 bytes of opaque data reserved for the client
filesystem layer.  The original MSFS code uses it to store UFS-compatible
filesystem parameters (block size, fragment size, etc.) for the POSIX layer.
AdvFS itself does not interpret this field; it is read and written as a unit.

### 3.10 Locating a fileset entry on disk

```
1. Read BSR_DMN_ATTR (advfs_domain_attr_t) from RBMT page 0, mcell 6.
   -> bfSetDirTag: tag of the root bitfile-set tag directory.

2. Resolve bfSetDirTag through the tag table to its primary mcell.

3. Scan that mcell's record chain for a record with type == 8
   (ADVFS_BSR_BFS_ATTR).  This record is the advfs_fileset_entry_t
   for the root (default) fileset.

4. To enumerate all filesets: iterate the tag directory bitfile
   (BFM_BFSDIR, mcell index 2 in RBMT page 0).  Each valid tag entry
   whose bitfile has a BSR_BFS_ATTR record is one fileset.
   nextCloneSetTag chains clones of the same original.
```

---

## 4. Validation

`advfs_fileset_entry_validate()` in
[include/advfs/ods_validate.h](../../../include/advfs/ods_validate.h)
performs the following checks:

```
Check                                        Error on failure
-----                                        ----------------
Pointer is non-NULL                          ADVFS_E_CORRUPT
state <= ADVFS_BFS_STATE_MAX (3)             ADVFS_E_CORRUPT
setName[0] != '\0' (non-empty name)          ADVFS_E_CORRUPT
setName[ADVFS_BFS_NAME_SZ-1] == '\0'         ADVFS_E_CORRUPT
```

---

## 5. C type reference

```c
/* include/advfs/ods.h */

typedef struct advfs_bfset_id {
    advfs_domain_id_t domainId;   /* off  0: domain identifier        */
    advfs_tag_t       dirTag;     /* off  8: tag of BF-set tag dir    */
} __attribute__((packed)) advfs_bfset_id_t;   /* 16 bytes */

typedef struct advfs_frag_grp {
    uint32_t firstFreeGrp;        /* off  0: first free frag group    */
    uint32_t lastFreeGrp;         /* off  4: last free frag group     */
} __attribute__((packed)) advfs_frag_grp_t;   /* 8 bytes */

typedef struct advfs_fileset_entry {
    advfs_bfset_id_t  bfSetId;                /* off   0 */
    advfs_tag_t       fragBfTag;              /* off  16 */
    advfs_tag_t       nextCloneSetTag;        /* off  24 */
    advfs_tag_t       origSetTag;             /* off  32 */
    advfs_tag_t       nxtDelPendingBfSet;     /* off  40 */
    uint16_t          state;                  /* off  48 */
    uint16_t          flags;                  /* off  50 */
    uint32_t          cloneId;                /* off  52 */
    uint32_t          cloneCnt;               /* off  56 */
    uint32_t          numClones;              /* off  60 */
    uint32_t          fsDev;                  /* off  64 */
    uint32_t          freeFragGrps;           /* off  68 */
    uint32_t          oldQuotaStatus;         /* off  72 */
    uint32_t          uid;                    /* off  76 */
    uint32_t          gid;                    /* off  80 */
    uint32_t          mode;                   /* off  84 */
    char              setName[32];            /* off  88 */
    uint32_t          fsContext[8];           /* off 120 */
    advfs_frag_grp_t  fragGrps[8];            /* off 152 */
} __attribute__((packed)) advfs_fileset_entry_t;   /* 216 bytes */
```

---

## 6. Source cross-reference

| This port              | Original source                          |
|------------------------|------------------------------------------|
| `advfs_bfset_id_t`     | `bfSetIdT` in `bs_public.h:384`          |
| `advfs_frag_grp_t`     | `fragGrpT` in `bs_public.h:244`          |
| `advfs_fileset_entry_t`| `bsBfSetAttrT` in `bs_ods.h:480`         |
| `ADVFS_BSR_BFS_ATTR`   | `BSR_BFS_ATTR` in `bs_ods.h:455`         |
| `ADVFS_BFS_ODS_*`      | `bfSetStateT` enum in `bs_public.h:237`  |
| `ADVFS_BFS_OD_*`       | `BFS_OD_*` defines in `bs_ods.h:463`     |
| `ADVFS_BFS_FRAG_MAX`   | `BFS_FRAG_MAX` in `bs_ods.h:456`         |
| `ADVFS_BFS_NAME_SZ`    | `BS_SET_NAME_SZ` in `bs_public.h:78`     |
| `ADVFS_BFS_CONTEXT_SZ` | `BS_FS_CONTEXT_SZ` in `bs_public.h:80`   |
