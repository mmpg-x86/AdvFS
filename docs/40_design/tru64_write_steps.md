# Writing to Tru64 volumes: how each change goes to the disk

This is about the Linux kernel module and volumes in the Tru64 layout, version
4, mounted with `tru64_write`. The option is for tests only. All real Tru64 test
volumes are still refused.

**State:** what is described here is on the branch `kernel/tru64-space`, in
review. It is not on main. Main only overwrites blocks that a file already has,
and changes times and mode.

The layout facts that the code relies on are in
[tru64_layout.md](tru64_layout.md#what-the-module-relies-on-when-it-uses-and-frees-space).
The test numbers are in
[results.md](../50_validation/results.md#using-and-freeing-space-2026-12-30).

| Code | What it does |
|---|---|
| `advfs_tru64_space.c` | Bitmap, mcells, extents, a larger BMT, quota, truncate, chown |
| `advfs_tru64_write.c` | Writes, the size, mmap, fsync, mount and unmount |
| `advfs_tru64_jnl.c` | Transactions, the log, when freed blocks are given back |

## Rules for all changes

- Metadata change only in transactions. There is one at a time in a domain. A
  batch of them becomes one record of the log, which the recovery applies as a
  whole or not at all.
- File data go to their blocks through the page cache, without the log.
- Before a record is written, the other volumes are flushed, and the first page
  of the record is written with a flush. So data that was written and waited for
  before the commit is durable with the record.
- A block that a transaction frees is not used again before the record with that
  transaction is durable. Its bit stays set in memory until then. After a failed
  write of the log it is never given back.
- Changed metadata pages go to their places only after their record is durable.

## A write

A write, or a write fault of mmap, that reaches a hole or goes behind the last
block takes these steps.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | If the write starts behind the end, everything from the end to there is cleared (page cache and blocks) | The old file |
| 2 | For each quota that is kept, the quota file gets blocks for the entry of the owner, in transactions of its own | The old file. A longer quota file with zeros |
| 3 | Blocks are taken in memory, in one piece if possible | The old file. Nothing of this is on the disk |
| 4 | New blocks that could be seen as soon as they are in the file are cleared on the device | The old file |
| 5 | One transaction: bits in the bitmap, the extent, the use in the quota files | The old size. The file can have blocks behind its end |
| 6 | The data goes to the page cache | As after step 5 |
| 7 | Writeback writes the data | As after step 5 |
| 8 | The size is stored: see below | The new size with the new data |

Notes:

- Step 4 clears the blocks that begin before the end of the file, or before the
  position of the write. The others are behind the end. The size on the volume
  does not move over them before the data are there.
- There are no unwritten extents in this layout. So clearing is the only way.
- If there is no free block, the log is synced first. That gives back what was
  freed a moment ago. Then the module tries once more.
- Some pages are kept free for metadata. File data cannot take them.
- Step 5 may need a new mcell for the extent. If no page of the BMT has one, the
  BMT grows first, see [below](#a-larger-bmt).
- Overwriting a block that the file already has needs no transaction for the
  block. As on other file systems, a crash can leave a part of the new data.

### Storing the size

The size on the volume is never more than `safe_size`: up to there the blocks
have what was written to them, or zeros.

1. The module writes the range from `safe_size` to the size, and waits for it.
2. If any data write of the file has failed since the inode was read, the size
   is not stored. The call gets the error.
3. Then a transaction writes the size with the other stat data.

`map_lock` is dropped during step 1. If the file was cut off in that time, the
loop starts again.

A quota file is different. It gets its size and its blocks in the same
transaction, after all of them were cleared.

## Truncate

### A longer file

The rest of the old last block is cleared in the page cache, and the blocks
that the file has up to the new size are cleared on the device. Then the size
changes in memory. It reaches the volume as [above](#storing-the-size). A crash
before that leaves the old size.

### A shorter file

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | The rest of the block with the new end is cleared in the page cache | The old file, or a part of that block as zeros |
| 2 | The page cache behind the new end is dropped | As after step 1 |
| 3 | Transactions, from the last extent record on | See below |
| 4 | The other stat data are stored | The new size |

Each transaction of step 3:

- frees blocks in the bitmap, only so many pages of the bitmap at a time,
- ends the extent record there, or frees the mcell of a record that is empty,
- takes the blocks off the quota of the owners,
- stores the new size. If not all data up to there are written yet, it stores
  the smaller `safe_size`, see [above](#storing-the-size).

The first of them already stores that size. A crash between them leaves it, and
some blocks behind the end, which Tru64 allows. The next truncate frees
them, also one that does not change the size.

The freed blocks can be used again once the record is durable. A crash before
that leaves them in the old file, so no other file can have them yet.

## A larger BMT

This happens when a new mcell is needed and no page has a free one. It is a
transaction that is **alone**: it has a record of its own, and its changes are
in their places before there is another transaction.

The reason: the recovery finds the pages of the BMT with the extents in the
RBMT, and Tru64 reads those before it replays the log. So the new extent must be
in its place before any record changes a new page.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | What is in the open batch becomes durable. No other transaction can begin | The old BMT |
| 2 | Up to 128 pages are taken, at most an eighth of the free ones | The old BMT |
| 3 | The new pages, with lists of free mcells, are written to the device | The old BMT. The blocks are still free |
| 4 | One transaction: bitmap, extent of the BMT in the RBMT, first page with free mcells | Before the record is durable: the old BMT |
| 5 | The record is written, with a flush, which covers step 3 too | The log has the change. No record touches a new page |
| 6 | The changed pages are written to their places | The new BMT |
| 7 | The next record starts with a flush | |

The RBMT cannot grow. Its free mcells are in its last page only. If there are
none, the call gets `ENOSPC`.

## Chown

1. For each owner that changes, the quota file gets blocks for the entry of the
   new one, as in step 2 of a write.
2. One transaction: the blocks and the file count go from the old owner to the
   new one, in the quota of users and of groups, and the owner and group change
   in the stat data.

A crash leaves either the old owner with the old usage, or the new owner with
the new usage. The blocks that count are those of the file and its fragment. The
quota files are not counted.

## Lock order

From the outside in:

1. The inode lock (`i_rwsem`), and for truncate and write faults the invalidate
   lock of the page cache.
2. `map_lock` of the file.
3. `map_lock` of a quota file.
4. The transaction: the `trans` mutex of the log. An alone transaction takes
   the `io` mutex before it.
5. `space_lock` of the volume, for the bitmap in memory.

`map_sem` (the extents of a file in memory), `bmt_sem` (the extents of the BMT)
and `rsvd_sem` (the list of blocks that no other file may have) are held for
short times only, to read or change these.

The writeback never gets new blocks: a folio is locked there, and a transaction
can wait for I/O. It checks a counter of cuts, so that it does not use a mapping
from before a truncate.

## What is checked before a domain is written to

- The reasons for refusal in
  [tru64_layout.md](tru64_layout.md#safety-conditions).
- Every page of the bitmap has the right XOR word.
- The blocks of the reserved files, the tag directories and the frag files are
  used in the bitmap, and none of them is in two of these.
- Quota files that are kept have large limits, are not striped, have no
  fragment, cover their size with blocks, and share none with another of these
  files.

When a file is read in:

- If one of its blocks is free in the bitmap, it cannot be changed. There is a
  warning.
- If a file that could be written has a block of a reserved file, tag directory,
  frag file or quota file, it counts as damaged and cannot be opened.

## Known limits

| Limit | What it means |
|---|---|
| Two ordinary files with the same block | On a damaged volume this is not found without a scan of all files. Only the blocks of reserved files, tag directories, frag files and quota files are checked |
| A failed data write | After it, and after the page was dropped from memory, a read in the same mount can show what was in the block before |
| Size after a failed data write | A larger size of that file is not stored any more while its inode is in memory |
| Quota limits | Not enforced. Only the usage is kept |
| Preallocation | None. No `fallocate`, no direct I/O |
| Files whose end is in a fragment | Their size cannot change |
| Striped files, files whose data Tru64 logs | Cannot be written |
| The RBMT | Cannot grow |
| Quota files | Cannot be mapped with mmap on a writable mount |
| Creating and removing files | Not built yet |
