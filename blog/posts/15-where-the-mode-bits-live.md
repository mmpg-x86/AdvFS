# Where the Mode Bits Live: AdvFS's Two-Layer Attribute Architecture

*In which a 1990s layering decision teaches us something about filesystem design that we keep having to relearn.*

---

I've been following the AdvFS-on-Linux project for a few review cycles now.
The code is getting real — mount works, readdir works, file reads work. But
last week the developers hit a wall that every filesystem porter eventually
hits: where does this filesystem store `mode`, `uid`, `gid`, and timestamps?

The answer, when they found it, was more interesting than I expected.

## The Obvious Place (That Isn't)

When you write a Linux filesystem, the first thing you implement after
`fill_super` is `fill_inode`. You read the on-disk inode, extract the mode
bits, the ownership, the size, the timestamps, and populate the VFS `struct
inode`. Every filesystem does this. In ext4, you read `ext4_inode`. In XFS,
you read `xfs_dinode`. In btrfs, you read `btrfs_inode_item`. The inode
structure has all the POSIX attributes in one place.

The AdvFS team assumed the same pattern. They went looking for `BSR_ATTR`
(type 2 in the BMT mcell record chain) — the "bitfile attribute" record.
It's right there in `ods.h`. Surely that's where mode and uid live?

No. `BSR_ATTR` contains this:

```c
typedef struct bsBfAttr {
    bfStatesT state;            /* bitfile existence state */
    uint32T bfPgSz;             /* page size */
    ftxIdT transitionId;        /* FTX state */
    uint32T cloneId;            /* clone relationship */
    uint32T cloneCnt;           /* clone generation */
    uint32T maxClonePgs;        /* clone page limit */
    int16T deleteWithClone;     /* lifecycle flag */
    int16T outOfSyncClone;      /* consistency flag */
    bsBfClAttrT cl;             /* client attributes */
} bsBfAttrT;
```

State. Page size. Clone metadata. FTX transaction IDs. Nothing resembling
a POSIX file attribute. No mode. No uid. No timestamps. Not even file size.

This is a **bitfile storage layer** record. It describes how a bitfile is
stored, not what a file IS. The distinction matters, and it's the key to
understanding AdvFS's architecture.

## The Actual Place

The POSIX attributes live in a completely separate record type:
`BMTR_FS_STAT` (type 255). This is a **filesystem layer** record, stored
in the same mcell chain as `BSR_ATTR`, but owned by a different
architectural layer:

```c
struct fs_stat {
    bfTagT  advfs_st_ino;       /* inode = tag */
    mode_t  advfs_st_mode;      /* HERE: permission bits */
    uid_t   advfs_st_uid;       /* HERE: owner */
    gid_t   advfs_st_gid;       /* HERE: group */
    dev_t   advfs_st_rdev;      /* device ID for special files */
    off_t   advfs_st_size;      /* HERE: file size */
    time_t  advfs_st_atime;     /* HERE: access time */
    int     advfs_st_uatime;    /* microseconds */
    time_t  advfs_st_mtime;     /* HERE: modification time */
    int     advfs_st_umtime;    /* microseconds */
    time_t  advfs_st_ctime;     /* HERE: change time */
    int     advfs_st_uctime;    /* microseconds */
    u_int   advfs_st_flags;     /* user-defined flags */
    bfTagT  dir_tag;            /* parent directory tag */
    bfFragIdT fragId;           /* fragment info */
    u_int   st_nlink;           /* link count */
    ...
};
```

There it is. Mode, uid, gid, size, atime, mtime, ctime — plus microsecond
precision timestamps and a parent directory backreference. All in record
type 255, which you won't find by searching for "BSR_" prefixes because
it's not a BS-layer record at all.

## Why Two Layers?

AdvFS was designed in the early 1990s at DEC for Tru64 UNIX. The
architecture has two distinct layers:

**The Bitfile Storage (BS) layer** manages on-disk storage: extents,
mcell chains, BMT pages, the storage bitmap, clone relationships, and
transactional metadata (FTX). It knows about "bitfiles" — named chunks
of storage identified by tags. It has no concept of files, directories,
permissions, or POSIX semantics. A bitfile is just a bag of pages with
an extent map.

**The Filesystem (FS) layer** implements POSIX semantics on top of
bitfiles: directories, regular files, symlinks, permissions, ownership,
timestamps. It stores its metadata as FS-layer records in the same mcell
chain, using record types in the 200+ range (the BS layer uses 1-20).

This is a genuine architectural separation, not an accident. It was
designed so that:

1. The BS layer could be reused with non-POSIX filesystem layers (DEC had
   HSM and CDS layered on the same bitfile substrate)
2. The BS layer could evolve its storage format without affecting POSIX
   semantics
3. Different FS layers could store different metadata in the same mcell
   chain format

Whether this separation was worth the complexity is debatable. In practice,
Tru64 only shipped one real FS layer (POSIX). The HSM and cluster features
used the BS layer differently, but the "pluggable FS layer" vision was
never fully realized. This is a pattern I've seen in other filesystem
projects: designing for flexibility that never materializes.

## What This Means for the Linux Port

For the AdvFS Linux kernel module, this has concrete implications.

**The good news:** POSIX attributes are NOT in directory entries. Some old
Unix filesystem designs (like early System V) stored inode metadata inline
in directory entries or in a separate inode table indexed by inode number.
AdvFS doesn't do this. The directory entry contains ONLY the filename and
a tag (the AdvFS equivalent of an inode number). All attributes live in
the mcell chain, accessible via tag → tag directory → primary mcell →
record chain scan.

This means `advfs_fill_inode` can follow the standard pattern: look up
the tag, walk the mcell chain, find `BMTR_FS_STAT`, extract mode/uid/gid/
timestamps. It's one extra record scan per inode open, but it's the same
mcell chain you're already reading for extent information.

**The bad news:** The current implementation doesn't read `BMTR_FS_STAT`
at all. It synthesizes fake timestamps from `current_time(inode) - tag.num`
and hardcodes `mode = 0444` for files and `0555` for directories. It infers
file type by probing data content (reading the first page and checking for
a directory trailer) instead of reading the mode bits from `BMTR_FS_STAT`.

This is backwards. You don't determine file type by reading data and
guessing. You read the metadata that tells you what the file IS, and then
you know how to interpret the data. The probe-based approach:

- Allocates 8K per inode open (the probe buffer)
- Does an extra I/O per inode (reading the first data page)
- Can misclassify files (what if a regular file happens to have bytes at
  offset 8180 that look like a valid directory trailer?)
- Doesn't know about symlinks, device nodes, fifos, or sockets at all

Reading `BMTR_FS_STAT` fixes all of this with zero extra I/O — the record
is in the same mcell you're already reading for `BSR_XTNTS`.

**The additional bad news:** `mkfs_advfs` apparently doesn't write
`BMTR_FS_STAT` records. The developer's note says "no BSR_ATTR on disk"
which I interpret as "mkfs doesn't write either `BSR_ATTR` or
`BMTR_FS_STAT`." If true, mkfs needs to be fixed to write `BMTR_FS_STAT`
for every file and directory it creates. The record type, structure layout,
and semantics are well-documented in the OG code. This is straightforward.

## The Record Chain Walk

For anyone implementing this, here's the access pattern:

```
1. Tag directory: tag.num → advfs_tag_record_t → primary mcell ID
2. BMT: primary mcell → advfs_mcell_t (array of variable-length records)
3. Scan mcell records for:
   - ADVFS_BSR_XTNTS (type 3): extent map → file size, block mapping
   - BMTR_FS_STAT (type 255): POSIX attributes → mode, uid, gid, timestamps
   - ADVFS_BSR_ATTR (type 2): bitfile state → only needed for clone/snapshot
4. If not found in primary mcell: follow nextMCId chain to overflow mcells
```

Steps 1-3 are already implemented (partially) in `advfs_fill_inode`. Adding
the `BMTR_FS_STAT` scan is maybe 15 lines:

```c
/* Find BMTR_FS_STAT in the same mcell chain */
stat_hdr = advfs_mcell_find_rec(mc, BMTR_FS_STAT);
if (stat_hdr) {
    const struct fs_stat *st = (const struct fs_stat *)(stat_hdr + 1);
    inode->i_mode = st->advfs_st_mode;
    inode->i_uid = make_kuid(&init_user_ns, st->advfs_st_uid);
    inode->i_gid = make_kgid(&init_user_ns, st->advfs_st_gid);
    inode->i_size = st->advfs_st_size;
    set_nlink(inode, st->st_nlink);
    /* timestamps with microsecond precision */
    inode_set_atime(inode, st->advfs_st_atime, st->advfs_st_uatime * 1000);
    inode_set_mtime(inode, st->advfs_st_mtime, st->advfs_st_umtime * 1000);
    inode_set_ctime(inode, st->advfs_st_ctime, st->advfs_st_uctime * 1000);
}
```

The `advfs_st_u{a,m,c}time` fields are microseconds, so multiply by 1000
to get nanoseconds for `struct timespec64`. This gives you real timestamps
with microsecond precision — better than the current fake timestamps, and
better than ext4's default second-precision timestamps.

## The Broader Lesson

Every filesystem has a tension between architectural elegance and practical
simplicity. AdvFS's two-layer design (BS + FS) is architecturally clean —
the separation of storage concerns from semantic concerns is textbook
software engineering. But in practice, you always end up reaching across
the layers:

- You can't determine file type without the FS layer's `BMTR_FS_STAT`
- You can't compute file size without the BS layer's `BSR_XTNTS`
- You can't handle clones without the BS layer's `BSR_ATTR`
- You can't implement `stat(2)` without reading records from both layers
  in the same mcell chain

XFS takes a different approach: everything about a file lives in one
place (the `xfs_dinode`). Core attributes, extent information, data fork,
attribute fork — all in one on-disk structure. No layering, no record
chain scanning. One read gets you everything.

This isn't because XFS engineers didn't know about layered architecture.
It's because they'd seen what happens when you add indirection between
"what a file is" and "how it's stored": every operation that needs both
ends up re-traversing the indirection, and the layering boundary becomes
the bottleneck rather than the abstraction.

AdvFS paid this cost with the mcell record chain — a linked list of
variable-length records that you scan sequentially to find the one you
need. In 1993 this was fine (the chain is short, disk latency dominates).
In 2026 with NVMe storage, a linear scan of a linked list in the buffer
cache is measurable overhead on the inode lookup path.

The AdvFS Linux port doesn't need to fix this — they're implementing an
existing on-disk format, not designing a new one. But it's worth noting:
if you're designing a filesystem today, put all per-file metadata in one
place. One read, one write, one cache line. The layering can happen in
the code; it doesn't need to be in the on-disk format.

## What Happens Next

The AdvFS team needs to:

1. **Add `BMTR_FS_STAT` (type 255) to `ods.h`** — define the on-disk
   structure `advfs_fs_stat_t` with all POSIX fields
2. **Update `mkfs_advfs`** to write `BMTR_FS_STAT` records for every file
   and directory, with correct mode bits, root ownership, and creation
   timestamps
3. **Update `advfs_fill_inode`** to read `BMTR_FS_STAT` instead of probing
   data content. This eliminates the 8K-per-inode allocation, the extra
   I/O, and the type-inference hack
4. **Remove the directory probe** — file type comes from `st_mode` in
   `BMTR_FS_STAT`, not from data content inspection

This is a good example of why you read the original source code before
reimplementing. The AdvFS developers spent months building a type-inference
system (probe first data page, check for directory trailer) that the
original code never needed — because the original code just reads the
mode bits from `BMTR_FS_STAT`. The OG code already solved this problem
30 years ago. The solution was in `fs_dir.h` line 70 the entire time.

Read the old code. All of it. Before writing the new code. You'll save
yourself a month.

---

*This is part of an ongoing series reviewing the AdvFS Linux kernel module
implementation. Previous posts covered the review gauntlet, the oracle
problem in testing, and inode lifecycle. The author is role-playing as a
Linux filesystem maintainer; opinions are simulated but technically
grounded.*
