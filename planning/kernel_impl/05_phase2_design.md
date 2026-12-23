# Phase 2: Read-Write Mount — Design Document

**Date:** 2026-03-30
**Status:** Draft — pending review before coding
**Prerequisite:** Phase 1 complete (Steps 1.3-1.7 must pass xfstests P0 gate)
**Goal:** `mount -t advfs /dev/vdb /mnt && echo hello > /mnt/newfile && cat /mnt/newfile`

This document addresses the planning requirements from Transaction Reviewer and Btrfs Reviewer's
review: FTX journal design needs its own planning round before coding.

---

## 1. Phase 2 Step Dependencies

```
Step 2.0: Write I/O backend
  └── Step 2.1: File write (overwrite existing extents)
       └── Step 2.2: Extent allocation + SBM
            ├── Step 2.3: Directory mutation (create/mkdir/unlink/rmdir/rename)
            │    └── Step 2.4: Attribute updates (setattr)
            └── Step 2.5: FTX journal (write-ahead log)
                 └── Step 2.6: sync/fsync
                      └── Step 2.7: xfstests P0+P1 gate
                           └── Step 2.8: fsstress + advfsdb verify gate
```

Steps 2.0-2.1 can proceed without FTX — they only overwrite existing data
blocks (no metadata mutation).  Step 2.2+ mutates metadata and requires
either FTX or an explicit "no crash safety" mode for development.

**Recommended approach:** Implement 2.0-2.4 without FTX first (accept
data loss on crash).  Then add FTX (2.5) and wire it into 2.2-2.4
retroactively.  This lets us test the write path mechanically before
adding transactional complexity.

---

## 2. Write I/O Backend (Step 2.0)

### kern_write implementation

```c
static int
kern_write(void *ctx, uint64_t off, const void *buf, size_t len)
{
    struct advfs_kern_ctx *kc = ctx;
    struct super_block *sb = kc->sb;
    struct advfs_sb_info *sbi = ADVFS_SB(sb);
    const uint8_t *src = buf;

    while (len > 0) {
        struct buffer_head *bh;
        sector_t blk = off / sb->s_blocksize;
        size_t blk_off = off % sb->s_blocksize;
        size_t chunk = sb->s_blocksize - blk_off;

        if (chunk > len)
            chunk = len;

        /* sb_getblk: get buffer, don't read from disk if writing full block */
        if (chunk == sb->s_blocksize && blk_off == 0)
            bh = sb_getblk(sb, blk);
        else
            bh = sb_bread(sb, blk);  /* partial: read-modify-write */

        if (!bh) {
            atomic64_inc(&sbi->stat_io_errors);
            return ADVFS_E_IO;
        }

        memcpy(bh->b_data + blk_off, src, chunk);
        mark_buffer_dirty(bh);
        brelse(bh);

        atomic64_inc(&sbi->stat_kern_writes);
        src += chunk;
        off += chunk;
        len -= chunk;
    }
    return ADVFS_E_OK;
}
```

### kern_flush implementation

```c
static int
kern_flush(void *ctx)
{
    struct advfs_kern_ctx *kc = ctx;
    /* sync_blockdev writes all dirty buffers for this device */
    return sync_blockdev(kc->sb->s_bdev) ? ADVFS_E_IO : ADVFS_E_OK;
}
```

### Wiring

In `advfs_io_kern_init()`, set `io->write = kern_write` and
`io->flush = kern_flush` when the mount is not read-only:

```c
if (!(sb->s_flags & SB_RDONLY)) {
    io->write = kern_write;
    io->flush = kern_flush;
} else {
    io->write = NULL;
    io->flush = NULL;
}
```

### New stat counter

Add `atomic64_t stat_kern_writes` to `advfs_sb_info`.

---

## 3. File Write Support (Step 2.1)

### Approach: block_write_begin / block_write_end (not iomap yet)

Per review decision: Phase 2 uses `block_write_begin`/`block_write_end`
paired with `advfs_get_block`.  iomap migration is Phase 2 late or Phase 3.

```c
/* advfs_aops.c */
static int advfs_write_begin(struct file *file, struct address_space *mapping,
    loff_t pos, unsigned len, struct page **pagep, void **fsdata)
{
    return block_write_begin(mapping, pos, len, pagep, advfs_get_block);
}

static int advfs_write_end(struct file *file, struct address_space *mapping,
    loff_t pos, unsigned len, unsigned copied,
    struct page *page, void *fsdata)
{
    int ret;

    ret = block_write_end(file, mapping, pos, len, copied, page, fsdata);
    /* Update i_size if we wrote past EOF */
    if (pos + copied > i_size_read(&mapping->host->i_ino))
        i_size_write(mapping->host, pos + copied);
    return ret;
}
```

### advfs_get_block for writes

The existing `advfs_get_block` (Phase 1) resolves logical block to physical
block for reads.  For writes, it must also handle:

1. **Overwrite existing extent:** same as read — return the mapped block.
2. **Extend file (allocate new extent):** call SBM allocator, update extent
   map, set `buffer_new(bh)`.  This is Step 2.2 work.
3. **Fill hole:** same as extend — allocate blocks for the hole region.

```c
static int advfs_get_block(struct inode *inode, sector_t iblock,
    struct buffer_head *bh_result, int create)
{
    /* ... resolve extent ... */
    if (found) {
        map_bh(bh_result, inode->i_sb, phys_block);
        return 0;
    }
    if (!create)
        return 0;  /* hole — return unmapped for reads */

    /* Step 2.2: allocate new extent */
    err = advfs_alloc_extent(inode, fob, &phys_block);
    if (err)
        return err;
    map_bh(bh_result, inode->i_sb, phys_block);
    set_buffer_new(bh_result);
    return 0;
}
```

### file_operations for write

```c
const struct file_operations advfs_file_ops = {
    .llseek      = generic_file_llseek,
    .read_iter   = generic_file_read_iter,
    .write_iter  = generic_file_write_iter,   /* NEW */
    .mmap        = generic_file_mmap,
    .splice_read = filemap_splice_read,
    .fsync       = advfs_fsync,               /* Step 2.6 */
};
```

### GFP_NOFS requirement

All allocations in the write path (`write_begin`, `get_block`, extent
allocation) must use `GFP_NOFS` to prevent re-entrant filesystem calls
during memory reclaim.

---

## 4. SBM Allocation Strategy (Step 2.2)

### SBM on-disk format

The Storage BitMap is a reserved bitfile (RBMT cell 1) with one bit per
`stgCluster` blocks.  Each SBM page covers:

```
bits_per_page = ADVFS_PGSZ * 8 = 65536 bits
clusters_per_page = 65536
blocks_per_page = 65536 * stgCluster
```

A set bit = cluster is allocated.  A clear bit = cluster is free.

### Allocation algorithm

Phase 2 uses a simple first-fit allocator:

```
advfs_alloc_extent(inode, fob, count):
    1. Lock sbi->sbm_lock (mutex)
    2. Scan SBM pages starting from sbi->sbm_hint (last allocation point)
    3. Find first run of `count` clear bits
    4. Set the bits (mark allocated)
    5. Write SBM page back to disk via advfs_io_ops_t.write
    6. Update sbi->sbm_hint to end of allocation
    7. Unlock sbm_lock
    8. Return physical block number
```

### SBM caching

For Phase 2, SBM pages are read on demand via `advfs_bmt_read_page`
(the SBM bitfile's extent map is in the RBMT).  No in-memory SBM cache
beyond the buffer cache.

Phase 3 may add a bitmap cache for performance.

### New files needed

- `lib/advfs/advfs_sbm.c` — SBM scanning and bit manipulation (shared
  with fsck/advfsdb).  Pure logic, no OS calls.
- `sys/advfs_linux/advfs_alloc.c` — kernel-side allocation wrapper that
  calls lib/advfs/ SBM functions and updates extent maps.

### Extent map updates

After allocating blocks from SBM:

1. Find the last mcell in the file's extent chain
2. If the mcell has room for another extent entry, append
3. If not, allocate a new mcell from BMT free list, link it
4. Write the `BSR_XTRA_XTNTS` record with the new extent
5. Update `advfs_inode_info.extents[]` cache (invalidate + rebuild)

### Locking for allocation

```
Lock ordering (Phase 2 additions in bold):
1. sb->s_umount                     [VFS: mount/umount]
2. sbi->s_lock (mutex)              [advfs: domain metadata]
3. **sbi->sbm_lock (mutex)**        [advfs: SBM allocation]
4. inode->i_rwsem                   [VFS: read/write/readdir]
5. ai->ai_extent_lock (rwlock)      [advfs: extent map cache]
6. **sbi->bmt_alloc_lock (mutex)**  [advfs: BMT mcell allocation]
7. **sbi->tagdir_lock (mutex)**     [advfs: tag directory updates]
8. folio lock                       [VFS/MM: read_folio]
9. buffer_head lock                 [block layer: sb_bread]
```

**Critical rule:** Never hold sbm_lock while doing I/O that might
trigger writeback → get_block → sbm_lock (deadlock).  Solution:
allocate SBM bits first, then do the I/O.  If the I/O fails, free
the SBM bits.

---

## 5. Directory Mutation (Step 2.3)

### Operations

| VFS op | AdvFS action |
|--------|-------------|
| `create` | Allocate tag → allocate primary mcell → write BSR_ATTR + BSR_XTNTS → insert dir entry |
| `mkdir` | Same as create + write `.` and `..` entries in new dir page |
| `unlink` | Remove dir entry → decrement nlink → if nlink==0: defer delete |
| `rmdir` | Verify dir empty → unlink |
| `rename` | Remove from src dir → insert in dst dir (atomic via FTX in Phase 2.5) |
| `link` | Insert dir entry → increment nlink |

### Tag allocation

New files need a tag from the fileset's tag directory:

1. Read tag directory page 0, slot 0 (`anchor.freeListHead`)
2. Follow free list to find an available slot
3. Set `ADVFS_TD_IN_USE` bit, increment `seqNo`
4. Write back the tag directory page

### Directory entry insertion

1. Find a page with enough free space (`largestFreeSpace` in trailer)
2. If no page has room, extend the directory bitfile (allocate new page)
3. Write the `advfs_dir_entry_t` at the insertion point
4. Update the page trailer (`lastEntry_offset`, `largestFreeSpace`)

### Shared lib/ for directory parsing

Per decision D3 from `04_risks_and_decisions.md`, directory entry parsing
belongs in `lib/advfs/advfs_dir.c`:

- `advfs_dir_lookup()` — find entry by name, return tag
- `advfs_dir_iterate()` — callback per entry (readdir)
- `advfs_dir_add_entry()` — insert entry (new for Phase 2)
- `advfs_dir_remove_entry()` — remove entry (new for Phase 2)

The kernel glue in `sys/advfs_linux/advfs_dir.c` calls these with
appropriate locking and error translation.

---

## 6. FTX Journal Design (Step 2.5)

This is the critical section that Transaction Reviewer and Btrfs Reviewer flagged.

### 6.1 Decision: Redo-only (no undo) for Phase 2

**Rationale:**

The original Tru64 FTX uses full redo/undo with nested transactions and
registered agent functions.  This is powerful but extremely complex:
11 nesting levels, per-agent undo callbacks, slot-based transaction tables.

For Phase 2, we implement **redo-only journaling**:

- All metadata mutations are logged as **physical redo records** (page
  number + offset + new bytes).
- On crash recovery, replay the log forward: apply all committed records.
- No undo pass needed — uncommitted writes are simply not replayed.
- No nesting — each operation is a single flat transaction.

**Trade-offs:**

| Aspect | Redo-only | Full redo/undo |
|--------|-----------|----------------|
| Implementation | ~500 lines | ~3000+ lines |
| Recovery time | One forward pass | Two passes (undo + redo) |
| `ftx_fail` | Not needed (drop uncommitted) | Required (undo partial work) |
| Nested transactions | Not supported | Supported (FTX_MX_NEST=11) |
| Compatibility | New log format (not Tru64-compatible) | Tru64-compatible |

**Why this is acceptable:**

1. mkfs_advfs creates clean images — no existing Tru64 log data to replay.
2. Phase 3 can upgrade to full redo/undo if needed.
3. ext4 JBD2 started as redo-only and proved sufficient for years.
4. The write path doesn't need `ftx_fail` if we log-then-write (WAL).

### 6.2 Log record format

```c
struct advfs_log_entry {
    uint32_t  txn_id;       /* transaction sequence number */
    uint32_t  type;         /* ADVFS_LOG_* record type */
    uint32_t  blk;          /* target block (AdvFS page number) */
    uint16_t  offset;       /* byte offset within page */
    uint16_t  len;          /* bytes of data following this header */
    /* followed by `len` bytes of new data */
};
```

Record types:

| Type | Value | Description |
|------|-------|-------------|
| `ADVFS_LOG_SBM_SET` | 1 | SBM bits set (allocation) |
| `ADVFS_LOG_SBM_CLR` | 2 | SBM bits cleared (deallocation) |
| `ADVFS_LOG_BMT_WRITE` | 3 | BMT mcell record update |
| `ADVFS_LOG_TAGDIR_WRITE` | 4 | Tag directory slot update |
| `ADVFS_LOG_DIR_WRITE` | 5 | Directory page update |
| `ADVFS_LOG_COMMIT` | 16 | Transaction commit marker |

### 6.3 Write-ahead logging protocol

```
1. Start transaction: txn_id = atomic_inc(&sbi->next_txn_id)
2. For each metadata page modification:
   a. Log the redo record (new bytes) to the in-memory log buffer
   b. Modify the metadata page in the buffer cache (mark_buffer_dirty)
3. Write ADVFS_LOG_COMMIT record to log buffer
4. Flush log buffer to log bitfile on disk (sb_getblk + mark_buffer_dirty
   + sync on commit)
5. Now the dirty metadata pages can be written back at any time

Recovery:
1. Scan log forward from last checkpoint
2. For each committed transaction (has COMMIT marker):
   apply all redo records to their target pages
3. Uncommitted transactions are ignored (their metadata pages may have
   been written back — but since the commit marker is absent, the
   modifications are logically invisible and will be overwritten on
   next use)
```

**Wait — this has a problem.** If dirty metadata pages are written
back before the log is flushed, a crash leaves the page modified but
the log doesn't record it.  On recovery, we don't replay it, but the
page is already on disk with the new data.  This is the **write-ahead
constraint**: the log MUST be flushed before the metadata pages.

**Solution:** Use the Linux writeback mechanism:

- Metadata buffer_heads are marked dirty but NOT allowed to be written
  back until their log records are on stable storage.
- Track `hiFlushLsn` per inode (or per superblock for simplicity).
- In `writepages` / `write_inode`, check that all log records up to
  `hiFlushLsn` are flushed before allowing the writeback.

This mirrors the ext4/JBD2 approach where journal commit must precede
metadata writeback.

### 6.4 Log space management

The log bitfile has `ftxLogPgs` pages (default 512 = 4 MiB).
Circular buffer with head/tail pointers in `advfs_sb_info`:

```c
struct advfs_log_state {
    uint32_t  head_page;    /* next page to write */
    uint32_t  head_offset;  /* word offset within page */
    uint32_t  tail_page;    /* oldest page still needed */
    uint32_t  log_pages;    /* total log pages */
    uint32_t  next_txn_id;  /* monotone transaction counter */
    struct mutex log_lock;  /* serializes log writes */
};
```

Log space is reclaimed by advancing `tail_page` to the oldest
in-flight transaction.  If the log fills, new transactions block
(similar to Tru64's slot ordering mechanism).

### 6.5 Checkpoint

Periodically (or at sync), write a checkpoint record:

```c
struct advfs_checkpoint {
    uint32_t  type;         /* ADVFS_LOG_CHECKPOINT */
    uint32_t  oldest_txn;   /* oldest uncommitted txn_id */
    uint32_t  sbm_gen;      /* SBM generation for validation */
};
```

On recovery, start scanning from the last checkpoint instead of the
beginning of the log.

---

## 7. Writeback Integration with Linux VFS

### 7.1 Data writeback

Data pages use `generic_writeback_sb_inodes` → `writepages` →
`block_write_full_folio` (or iomap equivalent).  Data pages do NOT
need journaling — only metadata does.

### 7.2 Metadata writeback (with WAL)

Metadata pages (BMT, SBM, tag directory, directory) must obey WAL:

1. When marking a metadata buffer_head dirty, also record its LSN
   in `bh->b_private` (or a side structure).
2. Before `write_inode` / `writeback_single_inode` flushes metadata,
   ensure the log is flushed up to that LSN.
3. Use `sync_dirty_buffer` after log flush for metadata pages.

### 7.3 Ordered mode vs journal mode

Phase 2 uses **ordered mode** (ext3/ext4 terminology):
- Data: written directly to disk (no journal)
- Metadata: write-ahead logged

This is the default for ext4 and provides good performance with
metadata consistency.  Full data journaling (journal mode) is Phase 3+.

---

## 8. sync/fsync Implementation (Step 2.6)

### advfs_sync_fs

```c
static int advfs_sync_fs(struct super_block *sb, int wait)
{
    struct advfs_sb_info *sbi = ADVFS_SB(sb);

    /* 1. Flush the FTX log to stable storage */
    advfs_log_flush(sbi);

    /* 2. Write all dirty metadata pages */
    sync_blockdev(sb->s_bdev);

    /* 3. Optionally write checkpoint */
    if (wait)
        advfs_log_checkpoint(sbi);

    return 0;
}
```

### advfs_fsync

```c
static int advfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
    struct inode *inode = file->f_mapping->host;
    struct super_block *sb = inode->i_sb;
    int err;

    /* Flush data pages for this inode */
    err = file_write_and_wait_range(file, start, end);
    if (err)
        return err;

    /* Flush log up to this inode's hiFlushLsn */
    advfs_log_flush_to(ADVFS_SB(sb), ADVFS_I(inode)->hi_flush_lsn);

    /* If not datasync, also flush metadata */
    if (!datasync) {
        /* Write inode metadata (BSR_ATTR with updated timestamps) */
        advfs_write_inode_metadata(inode);
    }

    return 0;
}
```

---

## 9. dm-log-writes Crash Consistency Testing Plan

### Setup

```bash
# Create dm-log-writes target on scratch device
dmsetup create log-advfs --table "0 $(blockdev --getsz /dev/vdc) \
    log-writes /dev/vdc /dev/vdd"

# Format and mount
mkfs_advfs /dev/mapper/log-advfs
mount -t advfs /dev/mapper/log-advfs /mnt/test

# Run workload
fsstress -d /mnt/test -n 1000 -p 4

# Unmount and capture log
umount /mnt/test
dmsetup remove log-advfs
```

### Replay and verify

```bash
# Replay log entries one at a time
for i in $(seq 0 $(dm-log-writes-replay --count /dev/vdd)); do
    dm-log-writes-replay --log /dev/vdd --replay /dev/vde --limit $i
    # Mount and verify
    mount -t advfs -o ro /dev/vde /mnt/verify
    advfsdb /dev/vde verify
    umount /mnt/verify
done
```

Each replay point simulates a crash at that I/O boundary.  The
filesystem must either:
- Mount successfully with no corruption, OR
- Refuse to mount (detected corruption) — acceptable during recovery development

"Mount successfully + corruption" is the failure mode we must prevent.

### Integration with CI

Add `tests/linux-module/test_crash_consistency.sh` that:
1. Formats a dm-log-writes device
2. Runs a small workload (10 operations)
3. Replays at 5 evenly-spaced points
4. Verifies clean mount + `advfsdb verify` at each point

---

## 10. Summary of New Files

| File | Lines (est.) | Step | Description |
|------|-------------|------|-------------|
| `lib/advfs/advfs_sbm.c` | ~200 | 2.2 | SBM bit scanning and manipulation |
| `lib/advfs/advfs_dir.c` | ~300 | 2.3 | Directory add/remove entry |
| `lib/advfs/advfs_tagdir.c` | ~150 | 2.3 | Tag allocation/deallocation |
| `sys/advfs_linux/advfs_alloc.c` | ~200 | 2.2 | Kernel extent allocation wrapper |
| `sys/advfs_linux/advfs_aops.c` | ~150 | 2.1 | write_begin/write_end + get_block |
| `sys/advfs_linux/advfs_file.c` | ~50 | 2.1 | file_operations with write_iter |
| `sys/advfs_linux/advfs_journal.c` | ~500 | 2.5 | Redo-only WAL implementation |
| `sys/advfs_linux/advfs_dir.c` (extend) | +200 | 2.3 | create/mkdir/unlink/rmdir/rename |
| `sys/advfs_linux/advfs_inode.c` (extend) | +100 | 2.4 | setattr, write_inode |

Total: ~1850 new lines estimated.

---

## 11. Open Questions

1. **SBM locking granularity:** One global `sbm_lock` or per-SBM-page
   locking?  Per-page is more concurrent but adds complexity.
   **Recommendation:** Global mutex for Phase 2, per-page rwlock for
   Phase 3 if contention is measured.

2. **Directory entry free space tracking:** Scan all pages or maintain
   a free-space hint?  **Recommendation:** Use `largestFreeSpace` from
   the page trailer (already on-disk) as a hint.  No new data structures.

3. **Rename atomicity without FTX:** Steps 2.3 can implement rename as
   "add to dst, remove from src" without journal.  A crash between the
   two leaves a hard-linked file (entry in both dirs).  fsck can clean
   this up.  **Recommendation:** Accept this for pre-FTX development;
   FTX makes it atomic in Step 2.5.

4. **write_begin memory allocation:** `block_write_begin` allocates
   pages with `AOP_FLAG_NOFS` internally.  Verify this is sufficient
   or whether we need explicit GFP_NOFS in `advfs_get_block`.

5. **Log bitfile location:** Phase 2 reuses the existing log bitfile
   created by mkfs_advfs (RBMT cell 3, `ftxLogTag`).  The log format
   changes from Tru64's operational records to our physical redo records.
   This means Phase 2 images are NOT compatible with Tru64 log replay.
   **Recommendation:** Accept this — we never claimed Tru64 log
   compatibility.  Add a format version flag to the log header.
