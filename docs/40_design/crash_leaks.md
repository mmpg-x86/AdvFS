# What a crash can leave without an owner (own layout, versions 4 and 5)

Status: mcells and attributes are done. Blocks are left as they are, on purpose.
[Version 5](format_v5.md) is paused and outside main.

A transaction holds at most 16 pages and 32 records. A change that does not fit
takes several, and a crash can come between them.

## 1. Mcells (done)

A map that needs more than 2 new mcells, or drops more than 3, takes several
transactions. An extent mcell only names one volume, so extents that alternate
between volumes need a mcell each, which makes this easy to reach.

Before, a crash between the transactions left mcells without an owner. No data
was lost, and `fsck_advfs -p` frees them.

Now there is a note in the primary mcell. The field `delRst` of `BSR_XTNTS`
(`mcid` at offset 36 of the record, `vdIndex` at 40, always 0 before; in Tru64
it is the restart state of a deletion, so the same idea) names the first mcell
of a chain that belongs to the file but not to its map: one that is being made,
or one that was replaced. The note moves in the same transaction as the mcells
that it gains or loses.

At mount after a crash, the search for files without links
(`advfs_delete_orphans()`) frees what notes name, also with a read-only mount. A
mcell is freed only if its tag, sequence number and record type fit. A note from
before the file was loaded counts only if no mcell of the noted chain is in the
current map. Otherwise only the note is dropped. The reason: an older module or
fsck ignores the note, fsck can free the mcells, and they can be in use again.

Older modules and fsck read such volumes and see mcells without an owner, as
before. A note left on a clean volume is settled before the next store or the
deletion of the file.

## 2. Attributes (done)

Replacing a long extended attribute (up to 7 mcells old and 7 new) did not fit
one transaction. Now the transaction that adds the new entry only marks the old
one as deleted (`ADVFS_PL_DELETED`), and it stays in the chain. A second
transaction takes its mcells out. A crash in between leaves a deleted entry in
the chain, which has an owner and does no harm.

## 3. Blocks (not done, on purpose)

A file with more than 8 new runs at one time (`ADVFS_SET_RUNS`), or with new
runs on more than 4 pages of the bitmap, gets the bits in transactions of their
own (`advfs_pending_commit()`) before the map. A crash in between leaves blocks
allocated that no file has. The same happens if more than 14 runs
(`ADVFS_CLEAR_RUNS`), or runs on more than 5 bitmap pages, are freed after the
map. No data is lost, and `fsck_advfs -p` gives the space back.

Measured: `tests/vm/crash-blocks.sh` of the machines for continuous tests (24
files, `fsync()` of 24 new runs each, then a shutdown) leaves lost blocks in 40
of 40 rounds.

### Design for later, for version 5

1. More than 8 new runs: before any bit is set, write the runs into a list on
   disk. It is made of ordinary `BSR_XTRA_XTNTS` mcells of the file, 31 runs
   each, named by the free field `delLink` of `BSR_XTNTS`. That field has two
   mcell numbers and no volume, so one of them would have to hold the volume.
   Then the bits, then the map, then free the list.
2. More than 14 runs to free: the list first, then the map without them, then
   the bits, then the list goes. Only then may the allocator give the blocks to
   others.
3. Recovery: of the listed blocks, those that the map of the file does not have
   get their bits cleared if still set, in the transactions that shorten the
   list. This works the same for a crash before or after the map.
4. The mcells of a list count in `map_need`. Without room a write gets `ENOSPC`
   before a bit is set. Freeing goes in steps of 14 runs, as truncate and delete
   do now.

### The hole in it

After a crash with a list on disk, an older module can mount the volume for
writing. It ignores the list, takes blocks that are free in the bitmap and gives
them to another file. A later mount with a module that knows the list clears
their bits although the other file has them. They are then given away twice.
That loses data, which is much worse than a leak.

A mcell has a tag that shows its owner. A block has none. So a list may only
count if no other writable mount or fsck came in between. It could hold a mount
id or log position that every older module changes too. If that does not match,
only the note goes. In version 5 an incompatible feature bit, or a format that
older modules refuse, could solve this.

Rejected: the map first and the bits later, with a flag "bits missing". It needs
no list, but an older module would give away blocks that are in use.

### Why not now

The leak loses no data, and the own version 4 layout goes away once Tru64
volumes pass the tests. The [Tru64 layout](tru64_layout.md) changes bits and map
in one transaction and has its own list of deleted files. This is from reading
the code (deletion is on the branch `kernel/tru64-delete`), and it is being
tested with `crash-blocks.sh` separately.

## Summary

| What | Before | Now | Test |
|---|---|---|---|
| Extent mcells | Without owner after a crash | Freed at the next mount | [crash-mcells.sh](../../tests/vm/crash-mcells.sh) |
| Long attributes | Did not fit one transaction | Marked deleted, then taken out | [crash-mcells.sh](../../tests/vm/crash-mcells.sh) |
| Blocks | Lost until `fsck_advfs -p` | The same | `crash-blocks.sh` (not on this branch) |
