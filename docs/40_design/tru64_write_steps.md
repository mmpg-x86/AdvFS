# Writing to Tru64 volumes: state and next steps

Stopped on 2026-12-27, to be continued. This is about the kernel module and
volumes in the layout of Tru64 UNIX, version 4. Everything here is only active
with the mount option `tru64_write`.

## Done

| Part | Branch | Where |
|---|---|---|
| Cache for metadata pages | in main | `advfs_tru64_buf.c` |
| Records of the log | `m/tru64-log-format-3` | `lib/advfs/advfs_t64_log.c` |
| Transactions, log writer, simulator | `m/tru64-log-write-2` | `advfs_tru64_jnl.c`, `tests/t64sim` |
| Writable mount, overwriting in place, times, mode | `m/tru64-write-in-place` | `advfs_tru64_write.c`, `tests/vm/tru64-write.sh` |

A mount for writing is refused for other versions than 4, several volumes,
clones, damaged filesets, unfinished transactions, and devices with logical
blocks above 512 bytes. All real volumes that we have are refused for one of
these reasons, so writes were only tested on generated volumes.

## Known small points

- `t64_vol_write_pinned()` looks at a buffer that is not pinned without a
  reference. The shrinker could free it at that moment. It needs
  `refcount_inc_not_zero()` under RCU, as `t64_buf_find()` has it. Only possible
  during a mount for writing.
- The warning of `t64_replay()` also counts transactions that have their root
  record and only miss work after it. The text is too strong for these.
- `t64_load_map()` takes the volume of the first mcell for a record
  `BSR_XTNTS` that is in a later mcell. `t64_find_rec_at()` gives the right one.
- Pages that do not begin at 4 KB cannot be read from devices with logical
  blocks of 4 KB.

## Step 5: use and free space (begun)

`advfs_tru64_space.c` in this branch has the lower half. It is **not finished,
not in Kbuild, was never compiled and never run**. It has the bitmap, free
mcells, extent records, the extents in memory, and a larger BMT.

It still needs from other files:

- `advfs_tru64.h`: `space_lock`, `sbm`, `used`, `clusters`, `idle`, `cursor` and
  `bmt_lock` in `struct t64_vol`; `T64_BSR_MCELL_FREE_LIST` (7),
  `T64_BMT_PAGE_ID` (27 bits), `T64_BMT_VERSION_SHIFT`; the prototypes.
- `advfs_tru64_jnl.c`: `t64_txn_add_run()`. The runs that a transaction frees go
  to its batch, and `t64_runs_done()` gives them back once the record of the
  batch is durable. After an abort they are only forgotten. Also
  `t64_txn_begin_alone()`, `t64_txn_commit_alone()` and `t64_txn_abort_alone()`:
  they hold `io` and `trans` until all is in its place.
- `advfs_tru64_write.c`: `t64_txn_rec()` must not be static.
- `t64_mcell_blk()` has to take `bmt_lock` for the map of the BMT.
- The simulator needs a stub for `t64_runs_done()`.

The upper half, all of it still to be written:

1. `t64_fill(inode, page, want, zero)`: with a mutex per inode, look the page up,
   take blocks in memory, clear them on the device if a part of them could be
   seen, then one transaction with bitmap, extents and quota, then the map in
   memory. Called from `t64_iomap_begin()` for writes to holes and behind the
   end, also from page faults. There are no unwritten extents in this layout.
2. The size on the volume may only move after the data is there. The inode code
   of our own layout does that with `safe_size`, `size_cuts` and `tail_clear`;
   do the same. A file that grows gets the space behind its old end cleared
   first, as blocks there can have old contents.
3. `t64_cut(inode, page)` for truncate and later for unlink: first the new size,
   then the extents from the end, some of them in each transaction. A crash in
   between leaves blocks behind the end, which Tru64 allows.
4. A file with a frag may not change its size before step 6.
5. Quota usage in the same transaction, if the fileset maintains it
   (`quotaStatus` 0x4 for users, 0x8 for groups). An entry of version 4 has 48
   bytes at id * 48; `blocks` (64 bits, in units of 512 bytes, with frags) is at
   16, the number of files (32 bits) at 32. An entry can cross a page. The quota
   files themselves are not counted. Their pages have to exist before the
   transaction begins. Then `chown` can be allowed.
6. Quota files are written through the log, so reads of them may not come from
   an old page cache.
7. Before data is written to a file, all of its blocks must be set in the bitmap
   (`t64_all_used()`), else that file stays read-only.

Rules from the source of HP that are easy to miss:

- The BMT grows in a transaction of its own, and its new extents go to their
  place in the RBMT before any record changes a new page. The new pages are
  written to the device before that transaction.
- Free mcells of the RBMT are only in its last page. If there are none the BMT
  cannot grow; a larger RBMT needs records of pass 3 and is not written yet.
- Mcells of extents have the link segment 0. The pages in a record rise
  strictly, and each record begins where the one before it ends.
- Blocks that a transaction frees may not be used again before it is durable.

Tests to add: the write test with files that grow, shrink and have holes, on
volumes of the generator and of `mkfs_advfs -T`; HP's `fixfdmn` and recovery as
judges after each run; full volumes; damaged volumes; the simulator with freed
and reused blocks.

## After that

6. Create, delete and rename without the index of folders, and giving frags
   back. Then the first run of xfstests on this layout. Pages of the frag file
   have headers that are in the log and data that are not, so only the changed
   blocks of such a page may go to its place. Pages of metadata that are freed
   must leave the cache without a write.
7. Clones: copy on write. This lets the first real volumes be written, as copies.
8. The index of folders.
9. Property lists, new frags, quota limits, ACLs.
10. Several volumes and striped files.
11. Version 3.

Our own version 4 can go when xfstests runs on this layout.

Real volumes stay outside the repository, are never written, and tests only use
copies of them.
