# Writing to Tru64 volumes: how each change goes to the disk

This is about the Linux kernel module and volumes in the Tru64 layout, version
4, mounted with `tru64_write`. The option is for tests only. All real Tru64 test
volumes are still refused.

**State:** all of this is on main. Using and freeing space is on main since
PR 73, new files and names since PR 78. Deleting files, renaming and fragments
came after that.

The layout facts that the code relies on are in
[tru64_layout.md](tru64_layout.md#what-the-module-relies-on-when-it-uses-and-frees-space)
and
[here for names](tru64_layout.md#what-the-module-relies-on-when-it-makes-files-and-names).
The test numbers are in
[results.md](../50_validation/results.md#using-and-freeing-space-2026-12-30) and
[results.md](../50_validation/results.md#new-files-and-names-2026-12-30).

| Code | What it does |
|---|---|
| `advfs_tru64_space.c` | Bitmap, mcells, extents, a larger BMT and tag directory, quota, truncate, chown |
| `advfs_tru64_name.c` | New files, directories and names, renaming |
| `advfs_tru64_write.c` | Writes, the size, mmap, fsync, mount and unmount |
| `advfs_tru64_jnl.c` | Transactions, the log, when freed blocks are given back |
| `advfs_unwritten.c` | Blocks whose data could not be written, also used for our own layout |
| `advfs_tru64_attr.c` | Property lists, as extended attributes |
| `advfs_tru64_del.c` | Deleting files |
| `advfs_tru64_frag.c` | Giving back fragments |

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
| 8 | The size is stored: see below | The new size with the new data. If a write of the data failed, see below |

Notes:

- Step 4 clears the blocks that begin before the end of the file, or before the
  position of the write, or before the size that is on the volume. That one can
  still be larger: a file that got shorter by only a hole gets no transaction
  for that, so its new size comes with the inode. The others are behind the end.
  The size on the volume does not move over them before the data are there.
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
have what was written to them, or zeros. In front of `safe_size`, a failed
write of a block leaves the size as it is.

A write of new data behind `safe_size` can fail. Its page is clean then, and
nobody writes it again. So the module notes the block before the page leaves
writeback (`struct advfs_unwritten`). It does the same if writeback finds no
place for a page.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | The range from `safe_size` to the size is written, and waited for | The old size |
| 2 | Noted blocks are cleared on the device | The old size |
| 3 | `safe_size` becomes the size, or the start of the first block that is still noted | The old size |
| 4 | A transaction stores the size, at most `safe_size`, with the other stat data | Before the record is durable: the old size. After that: the new size. Blocks that were cleared are zeros |

If a block cannot be cleared in step 2, the size on the volume stays in front of
it. The rest of the inode is stored nevertheless, and the call gets `EIO`. The
next one who stores the inode tries to clear it again. A later write of the
block that gets to the disk ends this too.

While a block is noted, a read that does not find it in the page cache gives
zeros. A block that also has good data, in front of `safe_size`, is read as it
is. A write to a noted block clears what it does not cover. Good data further
up in the file stays. Who wrote the lost data gets the error from `fsync`.

`map_lock` is dropped during steps 1 and 2. If the file was cut off in that
time, the loop starts again.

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
  the smaller `safe_size`, see [above](#storing-the-size). A cut also forgets
  the noted blocks behind the new end.

The first of them already stores that size. A crash between them leaves it, and
some blocks behind the end, which Tru64 allows. The next truncate frees
them, also one that does not change the size.

The freed blocks can be used again once the record is durable. A crash before
that leaves them in the old file, so no other file can have them yet.

## Reserved space and holes

`fallocate()` reserves space, makes a range read as zeros, or takes blocks out
of a file. The code is `t64_fallocate()` in `advfs_tru64_write.c`, with
`t64_fill()` and `t64_punch()` in `advfs_tru64_space.c`.

| Mode | What it does |
|---|---|
| Plain | The holes in the range get blocks. The file grows if the range ends behind it |
| `KEEP_SIZE` | The same. The size stays |
| `ZERO_RANGE` | The range reads as zeros and has blocks. With or without `KEEP_SIZE` |
| `PUNCH_HOLE` | The range reads as zeros, and its whole pages of 8 KiB lose their blocks |
| Collapse, insert and all others | Refused with `EOPNOTSUPP` |

A file that cannot change its size, such as a striped one, gets `EOPNOTSUPP`
too.

Tru64 has no mark for space without data. So zeros are written for all that is
reserved, also behind the end of the file. Tru64 does not clear those blocks
when the file grows.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | If the range reaches the page of a [fragment](#the-end-of-a-file-that-is-a-fragment) or goes behind it, the file gets a page of its own for it | The old contents |
| 2 | `ZERO_RANGE` and `PUNCH_HOLE`: parts of pages are cleared in the page cache. Whole pages are cleared on the device, or freed for `PUNCH_HOLE` | A part of the range as zeros or as a hole |
| 3 | If the file grows: what is behind the old end is cleared | The old size |
| 4 | Not for `PUNCH_HOLE`: blocks are taken for the holes and behind the end, cleared on the device, and put into the file in transactions | The old size. The file can have a part of the blocks, also behind its end |
| 5 | The new size, if the file grows. It reaches the volume as [above](#storing-the-size) | The old size or the new one |

Before `ZERO_RANGE` and `PUNCH_HOLE` drop the cached pages of the range in step
2, all dirty pages of the range are written out. New blocks behind the end of
the file on disk have old contents until writeback. If their pages were dropped
first, a failure or a crash could show those contents.

If reserving space fails while the file grows, the blocks that this call added
behind the last block of the file are freed again. What was reserved earlier
with `KEEP_SIZE` stays. Holes in front of the last block that this call had
filled already also keep their new blocks, which are zeros.

### Freeing pages in the middle of a file

One transaction changes the extent record that has the pages, and no more pages
of the bitmap than a transaction has room for. If the hole reaches the end of
that record and another record follows, it changes the next record too. Tru64
has no record that ends with a hole: HP's code (`imm_remove_page_map`) calls
that impossible. The hole belongs to what comes after it. So the record ends
where the hole begins, and the next record starts with the hole, merged with a
hole that it already began with. If nothing is left of a record, it leaves the
chain and its mcell is free. Only the first record of a file, in its primary
mcell, can be without extents.

A record can get up to two entries more by that, and the next record one. If a
record has too many entries then, a part of them moves to a new record, which
needs a new mcell. This can be the next record too. A hole at the place of the
split goes to the new record. An mcell is only asked for if it is needed, as the
volume can be full.

If the pages reach to the last block of the file, the blocks are cut off from
the first of these pages on instead. Tru64 has no record that ends with a hole
behind the last block.

## New files and names

The module can make files, directories, hard links, symbolic links, device
nodes, pipes and sockets.

### A new file

This is for everything but a hard link. A
[file without a name](#a-file-without-a-name) differs in a few points.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | A place for the name is found. If the directory has none, it gets one more page, in a transaction of its own that also stores the new size | No new name. The directory can be one empty page longer |
| 2 | For each quota that is kept, the quota file gets blocks for the entry of the owner, in transactions of their own | No new name. A longer quota file with zeros |
| 3 | For a directory or a long symbolic link: a block is taken in memory and written, with zeros or with the target | No new name. The block is still free |
| 4 | If no tag is free, the tag directory grows, and if there are too few free mcells, the BMT grows | No new name. A larger tag directory or BMT |
| 5 | One transaction: the new file | Before the record is durable: no new name. After that: the whole file |

The transaction of step 5 has:

- the tag, taken from the list of free tags of the fileset,
- the mcell of the file with `BSR_ATTR`, `BSR_XTNTS` and the stat data,
- a second mcell for a directory (`BSR_INHERIT`, what new files in it get) and
  for a short symbolic link (the target),
- the bit in the bitmap for the block of step 3,
- the file count and the blocks of the owners in the quota files,
- the first page of a new directory, with `.` and `..`,
- the name in the parent directory, and its times and link count.

So a new file is there with its name and its usage, or not at all.

A symbolic link of up to 260 bytes is in an mcell. A longer one has a block.
More than 1,023 bytes are refused with `ENAMETOOLONG`: Tru64 reads the target
into a buffer of `MAXPATHLEN` (1,024) bytes, and `msfs_readlink()` returns
`ERANGE` if it does not fit.

A new file is empty. Its data are written later, as [above](#a-write).

### The tag directory comes first

The record names each page by fileset, file and page number. The recovery finds
the block of a page of a file with the tag directory. The first page of a new
directory is in the same record as its tag. So the change of the tag directory
comes first in the record: when the recovery reaches the page of the new
directory, the tag already leads to it.

### A hard link

One transaction: the name in the directory, the times and link count of the
directory, and the link count and change time of the file. A place for the name
is found first, as in step 1. A link into another fileset gets `EXDEV`. A file
can have 65,533 links.

### A file without a name

`open()` with `O_TMPFILE` makes a file in the state of a
[deleted file](#deleting-a-file) that is open: its state is "deleting", its tag
is not in use, its link count is 0, and it is on the list of the files to
delete. All of that is in the one transaction that makes the file.

The steps are those of [a new file](#a-new-file), without the place for a name
and without the change of the directory. When nobody uses the file any more,
the module frees it. After a crash, the next writable mount does that, as for
any deleted file.

`linkat()` can give it a name. A place for the name is found first. Then one
transaction has the name, the times of the directory, the link count and change
time of the file, the state, the removal from the list, the tag, and the tag of
the directory in the stat data. The file can have been opened in another
directory. With `O_EXCL` it can never get a name, as the VFS refuses that.

| Step | A crash after it leaves |
|---|---|
| `open()`, once its record is durable | A file on the list. The next writable mount frees it |
| `linkat()`, before its record is durable | The same |
| `linkat()`, after that | The file with its name |

`open()` does not have the inode lock of the directory. So what new files
inherit is read with `attr_sem`.

Of the [directories that get no new name](#directories-that-get-no-new-name),
only one with a property of the system also refuses `open()` with `O_TMPFILE`.
The checks for the others run only when a name is made. So `open()` works
there, and `linkat()` into them is refused.

### Directories that get no new name

| Directory | New files | Hard links into it |
|---|---|---|
| With an index file | Refused | Refused |
| With a property of the system (`DEC_...`) | Refused | Allowed |
| Striped, not logged, or one of its blocks counts as free | Refused | Refused |
| `.tags` | Refused | Refused |

The call gets `EOPNOTSUPP`, or `EACCES` for `.tags`, as on Tru64. There a name
in `.tags` is the number of a file. The attributes of the fileset have the number
of `.tags`, so it cannot be removed either. A name added to a directory with an
index would have to go into the index too, which the module cannot write yet. A
[property of the system](#extended-attributes) can be an ACL that new files get,
which the module does not apply.

A large directory that the module made has no index. A lookup reads its pages
one after the other.

## A larger tag directory

This happens when no tag of the fileset is free. It is a transaction that is
alone, as for [the BMT](#a-larger-bmt), with a record of its own.

The reason: Tru64's recovery can keep the old number of pages of the tag
directory while it goes through the log. So the new number is in its place
before a record has a file with one of the new tags.

| Step | What happens |
|---|---|
| 1 | What is in the open batch becomes durable. No other transaction can begin |
| 2 | If the tag directory has no page left that is not initialized, up to 8 pages are taken and cleared on the device |
| 3 | One transaction: bitmap and extent for new pages, one page with free tags, and the list of free tags and the number of pages in page 0 |
| 4 | The record is written, and the changed pages are written to their places |

Only one page is initialized at a time. A crash before the record is durable
leaves the old tag directory.

## A larger BMT

This happens when a change needs new mcells and there are not enough free ones.
It is a transaction that is **alone**: it has a record of its own, and its changes are
in their places before there is another transaction.

The reason: the recovery finds the pages of the BMT with the extents in the
RBMT, and Tru64 reads those before it replays the log. So the new extent must be
in its place before any record changes a new page.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | What is in the open batch becomes durable. No other transaction can begin | The old BMT |
| 2 | Up to 128 pages are taken, at most an eighth of the free ones | The old BMT |
| 3 | The new pages, with lists of free mcells, are written to the device. The last one is followed by the pages that had free mcells before | The old BMT. The blocks are still free |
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

## Deleting a file

The code is in
`advfs_tru64_del.c`. It covers `unlink`, `rmdir` and a file that a rename
replaces.

Removing a name that is not the last one is one transaction: the name, the
times of the directory, and the link count and change time of the file.

For the last name, the same transaction also

- sets the state in `BSR_ATTR` to "deleting",
- marks the tag as not in use,
- puts the first mcell of the file on the deferred delete list of the volume.

The file keeps its blocks, its mcells and its fragment, because it can still be
open. When nobody uses it any more, the module frees them. After a crash, the
next writable mount does this for the files on the list.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | One transaction: the name goes, and the file is on the list | Before the record is durable: the old file with its name. After that: no name. The file is on the list with all that it has |
| 2 | If the file has a fragment, one transaction gives it back | On the list, without the fragment |
| 3 | Transactions free the blocks, from the last extent record on, and take them off the quota | On the list, with fewer blocks |
| 4 | Transactions free the mcells after the first one, up to 10 at a time | On the list, with fewer mcells |
| 5 | The last of these also takes the file off the list, frees the first mcell, makes the tag free with the next sequence number and counts one file less in the quota | Before the record is durable: as after step 4. After that: the file is gone |

A tag that was used too often is not used again.

If freeing fails, there is a message and the file stays on the list. The next
writable mount frees what it can. A file on the list that the module cannot
free (its state is not "deleting", or it is one of the refused kinds) stays
there, with a warning. Tru64 puts other things on this list too, such as blocks
that were cut off from a file.

A directory must be empty. The removal of the last name is refused with
`EOPNOTSUPP` for a directory with an index, for a striped file, for a file
whose first mcell is not on volume 1 and for a quota file (`t64_can_delete()`).
A file with a block that belongs to a reserved file gets `EUCLEAN`.
A file with blocks that are free in the bitmap gets `EUCLEAN`. A name in a
directory that the module cannot change (with an index, striped or not logged)
cannot be removed either.

## Renaming

The code is
`t64_rename()` in `advfs_tru64_name.c`.

All of a rename is in one transaction, also when the target is replaced. So a
crash leaves all old names or all new names. Before it, in transactions of
their own: if the new directory has no room for the name, it gets one more
page, and `RENAME_WHITEOUT` [makes its device](#a-whiteout). A crash then
leaves the old names, and the directory can be longer.

| Case | What the transaction changes |
|---|---|
| Plain rename | The name in the new directory, the old name, the times of the directories, and the change time and `dir_tag` of the file |
| Target exists | The entry of the target gets the tag of the moved file. The target loses a link. Without a link it goes on the deferred delete list, as [above](#deleting-a-file) |
| `RENAME_NOREPLACE` | As a plain rename. A target that exists is refused before |
| `RENAME_EXCHANGE` | The two entries get the tag of each other, and both files get a new `dir_tag` |
| `RENAME_WHITEOUT` | As a plain rename or a replaced target, but the old entry gets the tag of the whiteout. The whiteout gets a link, a valid state and its `dir_tag`, and leaves the deferred delete list |
| A directory gets another parent | Also its entry `..`, and the link counts of the old and the new parent |

A directory can only replace an empty directory.

Refused:

| Call | Error |
|---|---|
| Other flags | `EINVAL` |
| From one fileset into another | `EXDEV` |
| One of the two directories has an index, is striped or is not logged. The same for a directory that gets another parent | `EOPNOTSUPP` |
| The target would lose its last name and [cannot be deleted](#deleting-a-file) | `EOPNOTSUPP`, or `EUCLEAN` |
| `RENAME_WHITEOUT` from a directory with a property of the system (`DEC_...`) | `EOPNOTSUPP` |

### A whiteout

overlayfs renames with `RENAME_WHITEOUT`: a character device with the number
0, 0 takes the old name. First the device is made as a
[file without a name](#a-file-without-a-name), on the deferred delete list.
Then the transaction of the rename puts it into the old entry and takes it off
that list. If the rename fails, the device is deleted like any other file
without a name.

| A crash | Leaves |
|---|---|
| Before the record with the device is durable | The old names, no device |
| After that, before the record with the rename is durable | The old names. The device is on the list, and the next writable mount frees it |
| After the record with the rename is durable | The new name, and the device at the old one |

## The end of a file that is a fragment

The code is in
`advfs_tru64_frag.c`.

The last page of a small file can be a fragment of 1 to 7 KB in the frag file.
The module makes no new fragments. Before the page of a fragment changes, or
the file gets longer, the page moves to a page of its own. This is for a write
that reaches it or goes behind it, a write fault of mmap in it, and a truncate
that makes the file longer or ends inside the fragment.

| Step | What happens | A crash after it leaves |
|---|---|---|
| 1 | A free page is taken. What is in the fragment, and zeros, are written to it | The old file |
| 2 | One transaction: bitmap, extent and quota for the page, and the fragment is given back | Before the record is durable: the old file with its fragment. After that: the file with the page |

A truncate inside the fragment needs a free page too. So it can fail with
`ENOSPC` on a full volume.

A truncate to the start of that page or in front of it, and deleting the file,
give the fragment back in one transaction without a new page.

If the list of free fragments in a group is not right, the module takes nothing
back into it. A file with a fragment there cannot change its last page or get
longer. If it is deleted, it stays on the delete list with its blocks. Tru64
goes on in that case and leaves the fragment lost.

So the data in the frag file are never written. Only the headers of its groups
change, through the log. This matters because a header is in one 8 KB page with
data of other files. A free fragment keeps what it had.

HP gives a completely free group back to the list of free groups, if its
tunable `AdvfsFragGroupDealloc` is set and the group is not the only one in its
list
([`bs_frag_dealloc()`](../../advfs-bsd/legacy-msfs/dist/bs/bs_bitfile_sets.c)).
The module does not do that. Both are valid.

A crash in the middle of deleting a file can leave the file on the deferred
delete list with its fragment. The next writable mount of the module gives it
back. By HP's source, Tru64 does so too when it finishes the delete
(`ddl_complete_delete()` in
[`bs_delete.c`](../../advfs-bsd/legacy-msfs/dist/bs/bs_delete.c)). If that
function fails, Tru64 frees only the blocks and mcells, and the fragment stays
in use without a file. This has not been run with Tru64's code.

## Shutting down

A shut down volume is left as after a power failure. This happens in two cases:

- the ioctl `ADVFS_IOC_GOINGDOWN`, on a file or directory of the volume. It
  needs `CAP_SYS_ADMIN`,
- the block layer says that a device went away.

| Mode of the ioctl | What happens first |
|---|---|
| `ADVFS_GOING_DEFAULT` | The first volume is frozen, and thawed after the shutdown |
| `ADVFS_GOING_LOGFLUSH` | The file data are written, and the log is synced |
| `ADVFS_GOING_NOLOGFLUSH` | Nothing |

After that nothing is written. Reads and changes get `EIO`, and dirty pages are
dropped. A record of the log that has begun is finished. This lasts until the
next mount, which replays the log.

## Direct I/O

Reads and writes with `O_DIRECT` do not go through the page cache, as on the
project's own volumes. They work for regular files, except quota files, files
whose data Tru64 logs, and files that count as damaged. `statx()` reports the
alignment. Reads also work on a read-only mount.

A read-only mount after a crash replays the log only in memory. Files whose end
is in a fragment then have no direct I/O, as the volume can still have the old
fragment.

| Case | How it is done |
|---|---|
| A write inside the file, to blocks that it has | Direct. It can run together with others |
| A write that needs new blocks or makes the file longer | Direct. It has the file for itself, and the call waits for it |
| A write that reaches a fragment or goes behind it | The page of the fragment moves to [a page of its own](#the-end-of-a-file-that-is-a-fragment) first. Then as above |
| A write to a file with blocks that [could not be written](#storing-the-size) | Through the page cache |
| A read that ends in front of the last block of 1 KiB, or of a file that ends with a whole block | Direct |
| Any other read that reaches the last block | Through the page cache |

The reason for the last row: Tru64 can have left anything behind the end of a
file. A direct read of the whole block would put that into the buffer.

A write also goes through the page cache if the pages that the cache has of the
range cannot be dropped.

A write with `O_DSYNC` always syncs the inode and the log. Its blocks can be
new from a write before that is not stored yet.

Truncate and `fallocate` wait for direct writes that are running.

## Extended attributes

The code is in `advfs_tru64_attr.c`. Tru64 keeps a list of properties for a
file: names with values, in records of its mcells. The property `NAME` is the
extended attribute `user.NAME`. They are written on version 4 volumes that are
mounted with `tru64_write`. Setting an ACL, a `trusted.*` or a `security.*`
attribute gets `EOPNOTSUPP`, see
[why](tru64_layout.md#acls-and-other-namespaces).

### The records

An entry has a head record, `BSR_PROPLIST_HEAD`. A long entry also has data
records, `BSR_PROPLIST_DATA`. The body of an entry is the name with its NUL,
then the value, each padded to 8 bytes.

| Record | After the record header of 4 bytes |
|---|---|
| Head | Flags (8 bytes), number of the entry (4), 4 bytes of 0, length of the name with its NUL (4), length of the value (4), then the body or its start |
| Data | Number of the entry (4 bytes), number of the segment (4), then the next part of the body |

| Entry | Size of the body | Where it goes |
|---|---|---|
| Short | Up to 130 bytes | One head record, in any mcell of the file that has room and no part of a long entry. Else in a new mcell |
| Long (flag "large") | Up to 1,548 bytes | New mcells for itself, behind the first one of the file. The head record holds 236 bytes of the body, each data record 252. Each of these records fills its mcell |

A value that is too long gets `ENOSPC`. A file whose chain of mcells has about
1,000 of them gets `ENOSPC` too.

### A change

Setting, replacing or removing one attribute is one transaction, with the change
time of the file. So a crash leaves the old value or the new one.

- A short entry that keeps the length of its record is overwritten in place.
- Else a new short entry takes the place of a deleted one of the same size, or
  goes behind the records of an mcell.
- An old short entry is only marked as deleted, as Tru64 does. If its mcell has
  nothing but deleted entries, and is not the first one of the file, the mcell
  is freed.
- The mcells of an old long entry are freed.

### Names of the system

Names that begin with `DEC_` belong to the system, ACLs among them
(`DEC_ACL...`). What is in them is not known. They can be read, but setting and
removing them gets `EPERM`. A file with one keeps its mode: `chmod` gets
`EOPNOTSUPP`. A directory with one gets
[no new files](#directories-that-get-no-new-name). Other properties have no such
effect.

### What `fixfdmn` says about some sizes

`correct_chain_proplist()` of HP's `fixfdmn` counts the record header of 4 bytes
in the head record as data. So for a long entry whose padded name and padded
value are together 240, 744 or 1,248 bytes, it thinks that the entry is complete
one mcell early. It then reports "Missing Head of prop list", and a repair by it
removes all properties of that file. By HP's source, Tru64 writes these entries
the same way. So the module does too, and its
[test](../../tests/vm/tru64-space.sh) leaves these sizes out.

## Swap files

A file on a writable mount can be a swap file, as on the project's own volumes.
`swapon` syncs it first. It is refused for a file whose end is a fragment, and
for one with blocks that still have to be cleared. `FIBMAP` works too. On a
domain of several volumes it gives 0, as it cannot say which volume a block is
on.

## A damaged log after a crash

After a crash the log ends in front of the first page that is missing. A power
cut can leave such a gap, as pages reach the disk in any order. Then nothing
behind the gap is on the disk in its place, because metadata are written only
after their changes are in the log.

The page can also have been damaged later. Then the disk can have changes that
the replay leaves out, and the replay puts older contents over them. HP's
recovery does this too, and can leave a damaged domain.

So after a crash the module searches the records behind the end of the log
(`t64_log_newer()` in `advfs_tru64_log.c`). A byte counts as lost if the disk
has what a record there wrote, and the replay takes it away. A page of the
metadata looks newer on the disk if both of these are true:

- Of the bytes that one change of one record touches and that differ, more than
  half are lost.
- Of all bytes of the page that differ between the disk and the result of the
  replay, at least two fifths are lost.

This is not a proof. A change can put back what was there before, such as the
removal of a new file. Then a page that was never written looks newer. In
simulated power cuts on 6.18.44, these two conditions alone refused 137 of 540
healthy volumes. With more conditions on the records, 0 of 540 were refused.
That was measured before the last change of these conditions. All of these were
logs that the module wrote.

So more is needed than these two conditions. The module writes a record only
when the one before it is durable. So in a log that it wrote, a record that
begins behind the first missing one shows that the missing one was on the disk
and was damaged later. Tru64 can have several pages of the log on their way to
the disk at once, so there this shows nothing. A log counts as one of the
module only if both of these are true:

- All pages that the replay reads, and all readable pages behind the end of the
  log up to the newest one, look like pages of the module: one record begins at
  the start of the page and is the only one there. Pages of Tru64 from before
  the place where the replay begins do not matter, because none of their records
  is replayed.
- The record behind the gap is a whole transaction without an agent, without
  undo data and without an earlier record of the same transaction.

A page that Tru64 wrote can look like that by chance, so this is not a perfect
test.

Where the first missing record can begin depends on the last page that counts:

- If that page is complete, it begins on that page or the next one. Only a
  record that begins further on shows that it was durable.
- If that page has lost its own last record, that is the missing one. A record
  that begins on the next page shows that already.

A page that looks newer counts if one of these two rules says so:

- The module's rule, only for logs of the module and for each record: a record
  that begins behind the first missing record was seen, and no page lacks what
  the record that changed this page has changed. Later records are looked at
  first, and a byte that a later record has overwritten does not count as
  lacking.
- The rule of `fsck_advfs`, over all records that can be read whole: at least
  one record that begins behind the first missing record is on the disk and
  none of these is lacking, or at least 8 records are on the disk and at most a
  quarter as many are lacking.

For all other logs, also mixed ones, only the rule of `fsck_advfs` counts. So
the module refuses each log that `fsck_advfs -p` refuses as older than the
disk. It can also refuse one that `fsck_advfs -p` replays.

| Case | What happens |
|---|---|
| Writable mount, a page is newer | Refused with `EUCLEAN`. Nothing is written. The message says that a power cut can look like this too, that a read-only mount works, and that `fsck_advfs -y` replays the log |
| Read-only mount, a page is newer | It mounts, with a warning. With `norecovery` the log is not replayed |
| It is not known if a page is newer | As above. The search is too much work, or a page cannot be read |
| A gap, and no page is newer | Mounts as after any crash |
| After a clean unmount | No search. A log with a damaged end that has changes is not replayed, as before. The domain then does not get writable |

A real power cut can be refused too. This was measured with the simulator of
the fourth review of the repair by `fsck_advfs`, which makes logs as Tru64
writes them. Both got exactly the same power cuts. The code of the module ran in
userspace, not in a VM.

- With one log page on its way, neither refused any of 2,156 power cuts.
- With several pages on their way, `fsck_advfs -p` refused 27 of 4,144 power
  cuts (0.65 percent), and the module refused the same 27. When its own rule
  was used for all logs, it refused 310 (7.5 percent).
- All records in this simulation have an agent. If the agent is ignored, which
  is the worst case, the module refuses 38 (0.9 percent).

The replay gave the right contents in all 6,300 power cuts. Nothing is lost by
a refusal: a read-only mount works, and `fsck_advfs -y` replays the log.

The limits were measured in the simulator `tests/t64sim` with 3,200 random
histories. No crash without damage was refused. One page of the log among the
three before the newest was damaged after a crash:

- Where the disk already had all changes and the replay put pages back, a bit
  less than half of the cases were seen (2,597 of 5,779).
- Where the writes to their places were still going on at the crash, far fewer
  were seen (20 of 318, in a run with 5,000 histories).

The main reason, for about 3 of 4 of the unseen cases in a sample of 400
histories: no record begins behind the damaged page, because the last record is
longer than a page and only goes on there. That looks exactly like a power cut
in the middle of the last write, so nothing can tell them apart. Another reason
is that a page lacks some change of the later record because it had not been
written yet. In the unseen cases the mount works and some metadata is older
than before. Damage of the newest page or record can also make the mount fail,
because the bitmap of the free blocks does not fit.

The tests are `set_back()` and `torn_record()` in `tests/vm/tru64-space.sh`,
run by `tests/vm/tru64-names-crash.sh`, and `tests/t64sim`.

## Lock order

From the outside in:

1. The inode lock (`i_rwsem`), of the directory for a new name, and for
   truncate and write faults the invalidate lock of the page cache.
2. `map_lock` of the file. For extended attributes `attr_sem` of the file
   instead.
3. `map_lock` of a quota file.
4. The transaction: the `trans` mutex of the log. An alone transaction takes
   the `io` mutex before it.
5. `space_lock` of the volume, for the bitmap in memory.

`map_sem` (the extents of a file in memory), `bmt_sem` (the extents of the
BMT), `tags_sem` (the extents and the number of pages of the tag directories)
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

## A remount for writing

`mount -o remount,rw,tru64_write` makes a domain writable that was mounted
read-only. The option `tru64_write` is needed, unless the domain was writable
before. Then `remount,rw` only marks the volume as mounted again. A domain that
was shut down is refused.

The first time, `t64_start_writing()` does the same as for a mount, in this
order:

1. The reasons for refusal, also what the replay found about the log. The mount
   keeps that for a remount.
2. The checks of the reserved files, tag directories, frag files and bitmap.
3. The volume is marked as mounted.
4. The log starts. The pages that the replay changed go to their places, then a
   new record is written.
5. The quota files are checked and used.
6. The files in memory are checked, see below. Then the domain is writable, and
   deletions that were not finished are finished.

A domain whose log was not read is refused. That is one that was never used, so
all volumes are marked as virgin, or one mounted with `norecovery`. A domain
with newer pages on the disk is refused too, see
[above](#a-damaged-log-after-a-crash). A read-only mount of it works.

Files can be open, also with mmap. Each file in memory is checked again: its
blocks against the bitmap, and how they are read and written. Others can read
meanwhile. Nothing is written to files, as the domain stays read-only for the
VFS until the log and the quota files are ready.

After an error the domain stays read-only:

- Before the log is in use, what was set up for writing is freed. The remount
  can be tried again. The volume can stay marked as mounted, and a part of the
  replayed pages can be in their places. The log still has all of them.
- After that, open files can use the log already, so it stays. Another remount
  for writing is refused. Unmount, then mount with `tru64_write`. If the log
  could not be written, the volume stays marked as mounted. If the quota files
  cannot be used, it is marked as unmounted.

The test is `tests/vm/tru64-remount.sh`.

## Known limits

| Limit | What it means |
|---|---|
| Two ordinary files with the same block | On a damaged volume this is not found without a scan of all files. Only the blocks of reserved files, tag directories, frag files and quota files are checked |
| A failed data write behind `safe_size` | The data of that block is lost. The blocks are noted in memory only. The size on the volume does not move over a block that could not be cleared |
| A failed overwrite in front of `safe_size` | The block can keep old data of the same file, or a part of the new data |
| Quota limits | Not enforced. Only the usage is kept. A mount with `usrquota` or `grpquota` gets `EINVAL`. If a user, a group or the fileset has a limit from Tru64, a mount for writing says in the kernel log that it does not count |
| Collapsing or inserting a range | Refused |
| Making fragments | Not done. A file that had one has a whole page after the change |
| Deleting a directory with an index, or a striped file | Refused, see [above](#deleting-a-file) |
| Striped files, files whose data Tru64 logs | Cannot be written |
| The RBMT | Cannot grow |
| Quota files | Cannot be mapped with mmap on a writable mount |
| Directories with an index file or a `DEC_` property | Get no new files, see [above](#directories-that-get-no-new-name) |
| The mode of a file with a `DEC_` property | Cannot be changed |
| ACLs, `trusted.*` and `security.*` | Not supported for now, setting one gets `EOPNOTSUPP`. See [the decision](tru64_layout.md#acls-and-other-namespaces) |
| Large directories | No index is made |
| A damaged page or record near the end of the log | Often it looks like a crash. The mount works with some metadata older than before, or it is refused, see [above](#a-damaged-log-after-a-crash) |
