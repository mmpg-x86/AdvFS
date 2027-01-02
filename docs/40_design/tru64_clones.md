# Writing to Tru64 volumes that have a clone

**State: a design. Nothing of it is built.** The module can read clones. It
refuses to write to a domain that has one. This is piece 10 of the [layout
plan](tru64_layout.md). [clones.md](clones.md) describes clones in general and
for version 5. File names with a line are HP's source in
`advfs-bsd/legacy-msfs/dist`.

## Scope

| Step | What | Needed for |
|---|---|---|
| 1 | Write, truncate, delete and all other changes in the original, while it has a clone | Real volumes with a clone |
| 2 | Delete a clone | Getting its space back without Tru64 |
| 3 | Make a clone | New backups on Linux |

Steps 1 and 2 belong together: with a clone, deleting files gives no space back,
so a full volume needs a way to delete the clone. Both are built before the
module writes to a domain with a clone. Step 3 is not planned in detail here. A
clone itself is never written to by a user. Tru64 allows one clone for a fileset (`BS_MAX_CLONES`).

Clones are not the only reason why a real volume is refused. The module also
refuses domains of several volumes, domains of version 3, and a log with
unfinished changes. It does not write to striped files or to directories with an
index file. Of the public volumes, some are of version 3 and one domain has two
volumes. So step 1 opens single volumes of version 4 with a clone, and the other
reasons stay.

## What is on the volume

The clone has its own tag directory, a full copy from when it was made. Its
entry for a file says who has the metadata:

| Clone's entry | `cloneCnt` of the file and of the fileset | State |
|---|---|---|
| The mcell of the original | Different | **Shared.** The file has not changed since, if the fileset is not [out of sync](#no-space) |
| An mcell of its own | Equal | **Split.** The clone has attributes, stat data, property list and a map of its own |
| None | Does not matter | The file is newer than the clone |

The map of a split file has three kinds of pages. They are only looked up below
`maxClonePgs`, the number of pages at the time of the split.

| In the map of the clone | A read of the clone gets |
|---|---|
| A block | That block |
| A permanent hole, -2 | Zeros |
| Nothing, or a hole, -1 | What the original has there now |

The delete list can have a third part of a file. After a crash in the middle of a
truncate by Tru64, it has the blocks that were cut off, with the state valid and
a `cloneId` that is not 0. Those below `maxClonePgs` that the clone lacks belong
to it, but its map does not have them yet (`del_dealloc_stg()`,
`bs/bs_delete.c:1921`). Until they are moved, a read of these pages in the clone
has to fail.

So a block has one owner. Either the original has it, and the clone may look at
it, or the clone has it. There are no reference counts.

## What Tru64 does

| Change in the original | Tru64 | Source |
|---|---|---|
| Any first change of a file | Splits it in one transaction: new mcell for the clone, a copy of all records but the map, the entry in the clone's tag directory, `cloneCnt` in the original | `bs_cow()` and `clone()`, `bs/bs_bitfile_sets.c:7149` and `:5916` |
| A page is overwritten | Takes a block for the clone, copies the old page, waits until the copy is on the disk, then ends the transaction with the clone's map. The write comes after that | `bs_cow_pg()`, `:6760` |
| A hole is filled | The clone gets a permanent hole, as long as the hole in the original | `make_perm_hole()`, `bs/bs_stg.c:5839` |
| A page is behind `maxClonePgs` | Nothing | `:6836` |
| Truncate to the middle of a page | Copies the page that is kept in part, before its rest is cleared | `msfs_setattr()`, `osf/msfs_vnops.c:1367` |
| Truncate | Splits the file. The blocks go to the delete list, and from there to the clone if it has no such page, otherwise they get free | `xfer_xtnts_to_clone()`, `bs/bs_delete.c:2331` |
| Delete | The name goes and the quota is given back. The file itself stays, with `deleteWithClone` set, until the clone is deleted | `rbf_delete()`, `bs/bs_delete.c:419` |
| No space for the clone | The write goes on. The clone gets a mark that it is out of sync, for the file and for the fileset. Reads of that file fail | `bs_cow_pg()`, `clone_out_of_sync` |
| Anything after that, in a fileset with the mark | Shared files are not split any more, and get a mark only in memory. Their changes show in the clone, without an error after the next mount | `bs_cow()`, `:7278` |
| A page cannot be read for the copy | The clone gets zeros, without an error | `bs_cow_pg()` |

Directories, index files, quota files and the frag file are files of the
fileset. Their pages are copied in the same way. That also keeps the fragments
of the clone right: a fragment that is given back and used again changes a page
of the frag file, which the clone gets first.

## What the module will do

**The rule:** nothing changes the contents, the map or the metadata of a file of
the original before the clone has what it needs of it. This is the list of all
ways to do that. Each has its hook and its test. A way that is not in the list
must not be possible on a domain with a clone: the functions that take or free
blocks, and the one that sends data to the disk, check in debug builds that the
file is split and that the clone has the page.

| Way to change a file | What the clone gets first | Where the hook is | Test |
|---|---|---|---|
| `write()`, also with `O_APPEND` and `splice()` | Split, copies of the pages | `t64_write_iter()`, before pages get dirty | write |
| Direct write, over old data or new | Split, copies | `t64_write_iter()`, before the I/O | direct |
| Write through a mapping | Split, copies | `t64_page_mkwrite()`, before `file_update_time()` | mmap |
| A write behind the end, or one that makes the file longer. It clears the rest of the last page, and the reserved pages up to the new end | Split, copies of all of these pages | `t64_clear_past_eof()` | append |
| Truncate to a multiple of 8 KiB | Split, the blocks | `t64_cut()` | truncate |
| Truncate to the middle of a page | Split, a copy of the page that stays, the blocks behind it | `t64_set_size()`, before the rest is cleared | truncate |
| `fallocate()`: hole punched, whole pages | Split, the blocks | `t64_punch()` | holes |
| `fallocate()`: hole punched or range zeroed, parts of a page | Split, a copy | `t64_zero_range()`, before `t64_zero_part()` | holes |
| `fallocate()`: range zeroed, whole pages | Split, copies | `t64_zero_range()`, before `t64_zero_blocks()` writes to the device | zero range |
| `fallocate()`: space reserved, or a hole filled by a write | Split, a permanent hole | The transaction that adds the block | holes |
| Undo of a `fallocate()` that failed | Nothing: the blocks are new, and the permanent holes stay. Both read as zeros | `t64_cut()` | full volume |
| The page that takes the place of a fragment, and the other way round | Split, a permanent hole or nothing, and a copy of the page of the frag file | `t64_txn_begin_*` of the fragment code | fragments |
| Size, times, owner, mode, flags | Split | Where the inode in memory changes: `t64_setattr()`, and before each `file_update_time()`. `t64_store_inode()` only checks, as writeback calls it | attributes |
| Link count: `link()`, `unlink()`, `rename()` | Split | The transaction of the name | names |
| Extended attributes | Split | `advfs_tru64_attr.c`, before the transaction | attributes |
| A name in a directory: made, removed, changed, also the `..` of a directory that moves | Split of the directory, a copy of its page | The transaction of the name | names |
| A directory gets a page more | Split | As above | names |
| The last name goes: `unlink()`, `rmdir()`, `rename()` over a file | Split, `deleteWithClone` | `t64_txn_delete()` | delete |
| A file without a name that is still open is written to | As a file with a name | As above | delete |
| Quota files: each change of an owner, a size or a number of files | Split, copies | The callers of `t64_txn_count()`, before `t64_txn_begin()`. It is in the transaction itself | quota |
| Frag file: fragments taken and given back, groups made | Split, copies | `advfs_tru64_frag.c`, before the transaction | fragments |
| Tag directory of the original | Nothing, the clone has its own | | |
| Swap file | Not possible, see [below](#swap-files) | `t64_swap_activate()` | swap |
| Files deleted before a crash, which the mount finishes | Nothing. They were not in the clone, or they would have `deleteWithClone` | `t64_finish_one()` checks that | crash |
| Blocks that the original gives up in an unfinished truncate of Tru64 | The blocks | The domain stays read-only, see [below](#what-keeps-a-domain-read-only) | refused |
| Replay of the log | What is in the log. It has the copies of Tru64 and of the module | | crash |
| Discard of free blocks | Nothing. Blocks of the clone are not free | | |

New features have to add a line here. Among the open branches these are files
without a name from `O_TMPFILE`, which the clone does not have, whiteouts, which
are names, and file handles. A handle can name a file with `deleteWithClone`.
That has to give `ESTALE`, as its tag is still in use.

### What is kept in memory

For each file of the clone that is in use there is one object, `t64_cow`, found
by the tag. The inode of the file in the clone has a reference to it, and so has
that of the original once it is about to change. Those of the quota files and the
frag file stay as long as the domain is mounted. It has

- `lock`, a mutex. It is held for a split, a copy, and each transaction that
  changes the map of the original, also if the clone gets nothing, and while
  these wait for the disk. Loading the object from the volume takes it too.
- the state: shared, split or out of sync, and the primary mcell
- the map of the clone, and a copy of the map that the original had when the
  object was loaded
- `map_sem`, for the state and the maps. It is only held to look at them or to
  change them, never for I/O.

The state only goes from shared to split to out of sync, and the map of the clone
only gets more pages. So if the clone has what it needs, that stays true, and
the change can come later without `lock`.

**The copy of the original's map does not get wrong.** It is only used for pages
that the clone does not have. Each change of the original's map below
`maxClonePgs` first gives the clone that page: the block, a copy or a permanent
hole. So for all pages that the clone does not have, the original still has the
map from the time of the split. The copy is loaded with `lock`, so the chain of
records does not change meanwhile.

### Splitting a file

One transaction, as on Tru64. It comes before the first change of anything in
the file, also for its times, its link count, its attributes or a name in a
directory. A crash leaves the file shared or split. The state in memory changes
after the transaction and before the change for which it was made.

An access time alone does not split a file. It stays in memory while the file is
shared, and gets written with the next other change. Otherwise reading all files
of a full volume would need an mcell for each.

Two inodes of the same file can be loaded at once, and one can be split while the
other is loaded. Both use the same `t64_cow`, which is loaded once. Nobody waits
for the other inode.

A file with many property list records needs more mcells than one transaction
can change. How long a chain can get, and what Tru64 does with one that does not
fit, is an [open point](#open-points).

### Overwriting pages

Steps 1 to 6 run with `lock` of the file's `t64_cow`.

1. Split the file if it is shared.
2. Find the pages below `maxClonePgs` that the map of the clone in memory does
   not have. If there are none, go to step 7.
3. Take blocks for them in memory. Copy the old contents from the disk to them.
   Flush the disk.
4. One transaction: the blocks in the bitmap and in the map of the clone.
5. Wait until this transaction is durable.
6. Put the blocks into the map of the clone in memory, with `map_sem`.
7. Without `lock`: make the page dirty, or send the direct write.

| A crash after step | Leaves |
|---|---|
| 3 | The old file. The copies are in free blocks |
| 4 | The old file. The clone may have its copy, and it is the same |
| 7 | The new file or the old one, and the clone with the old contents |

**Why no data can come too early.** A page in the map of the clone in memory is
a promise that its copy is durable. Nobody sees a copy between steps 4 and 6: a
second write to the same page, direct or not, waits for `lock`, and then finds
either no copy or a durable one. Writeback only sees pages that got dirty in step
7. So writeback needs neither a check nor a wait, and takes no lock.

**Why a reader of the clone cannot get new data.** No reader is waited for. Each
one looks at the map of the clone once more after its I/O, see
[below](#reading-the-clone-at-the-same-time).

A page that is dirty already has gone through this, because a clone cannot be
made while the domain is mounted here. When making a clone gets built, it has to
write all dirty pages first and make mapped pages read-only again.

Errors come back from `write()`, from the page fault and from the direct write,
where no memory has to be found to free memory. The source of the copy is the
disk, never the page cache of the original. Each page that got dirty after the
mount has gone through this, so the disk has the old contents.

A write with `IOCB_NOWAIT` only looks at the map of the clone. If a copy or a
split is needed, or if a lock is taken, it returns `EAGAIN`, and the caller comes
again from a thread that can wait. An asynchronous direct write waits for its
copies before it is sent, and is asynchronous after that.

A write copies as many pages as it is going to change, up to 1 MiB at once, so
that a large write needs one flush for each MiB and not for each page.

If the old page cannot be read, Tru64 gives the clone zeros without an error.
Here the file in the clone gets the mark that it is out of sync, and the write
goes on.

### Metadata pages

The pages of directories, of the quota files and of the frag file change in
transactions. Their copies must be durable before the transaction that changes
the page is written back. The change is found before the transaction begins, as
for a place for a new name now. Then the pages get copied as above, in a
transaction of their own that is durable before the other one begins. The source
is the page in the memory of the log, as it can be newer than the disk.

Somebody else can take that place in the meantime. So the transaction checks that
the clone has each page that it changes. If not, it ends without a change, and
all starts again with the search.

Quota files and the frag file change in nearly each transaction. So all of their
pages that the clone needs are copied when the first one changes, if the file
has at most 1 MiB. Larger ones are copied in pieces of 1 MiB.

### Filling a hole

The transaction that puts the block into the map of the original also puts a
permanent hole into that of the clone. It runs with `lock`. In memory the clone
gets its hole first, and the original its block after that. Nothing has to be
durable before, as both are in one transaction.

### Freeing blocks

Truncate, punching a hole, and the page that takes the place of a fragment. Each
transaction of `t64_cut()` takes a part of the blocks out of the map of the
original. It runs with `lock`. For each block it does one of two things in the
same transaction:

- The clone has the page, or the page is behind `maxClonePgs`: the bit in the
  bitmap is cleared, as now.
- It does not: the block goes into the map of the clone, and its bit stays.

Whole pages are not copied. A page that stays in part is: the end of the file
after a truncate to the middle of a page, and both ends of a hole that is
punched. Their rest is cleared through the page cache and then written over the
old block, so they go through [the steps above](#overwriting-pages) first.

In memory the clone gets the block first, and the original loses it after that.

If the file in the clone is out of sync, all blocks get free, as on Tru64. The
map of the clone can need one more mcell for the blocks. If there is none, the
truncate does not fail: the file in the clone gets the mark, and its blocks get
free. Tru64 does that too. The mark has a transaction of its own, which is
durable before the one that frees the first block begins, see [No
space](#no-space).

Tru64 needs its delete list for this, because its two halves
are two transactions. Here both are in one, so a crash leaves each block with
exactly one owner.

### Deleting a file

If the clone has an entry for the file, the transaction that takes its last name
away also splits it, takes it off the quota, and sets `deleteWithClone`. The
state stays valid, and it does not go on the list of deleted files. Nothing is
freed. This is what Tru64 does, so Tru64 frees the file when the clone is
deleted there.

If a program still has the file open and writes to it, the clone gets copies
like before. A file that is newer than the clone is deleted as now.

**The quota is given back once.** `deleteWithClone` is the mark for that, on the
disk and in the inode. A file that has it counts for nobody: blocks that it gets
or loses later change no quota, and neither does `fchown()` nor freeing it at the
end. That also holds after a crash, as the mark is in the same transaction as the quota.

When a program closes such a file, only its inode goes. Nothing is deleted.

The clone can be deleted at the same time. So the transaction that takes the last
name away looks itself, inside, whether the clone is still there and not marked as
deleted. If it is not, the file must not get `deleteWithClone`, as nobody would
free it then: the transaction ends without a change, and the file is deleted as
one without a clone. `clone_sem`, held shared from that look to the end of the
transaction, keeps the answer true.

### Swap files

The kernel writes to a swap file without the file system, so no hook sees it.

- `swapon` fails with `EINVAL` and a message if the file shares a block with a
  clone: if it is not split, or if a page below `maxClonePgs` is not in the map
  of the clone.
- A swap file that is newer than the clone has no entry there. It shares nothing,
  and works as now. So does a file of which each page was written again.
- A file in use for swap cannot be changed otherwise, as now.
- When making a clone gets built, it fails with `EBUSY` while a file of the
  fileset is in use for swap. The swap file can then be older than the clone
  after a new mount, and the first rule applies. To use it again, make a new one.

### Reading the clone at the same time

Both have one super block, and both can be mounted. HP holds its lock for copies
over the lookup in both maps and the read (`bs_refpg_int()`,
`bs/bs_buffer2.c:1112`). Here a read of the clone takes no lock for that long:

1. Look at the map of the clone. If it has the page, read that. The rest of this
   list is not needed then, as such a block never changes.
2. Look at the copy of the original's map, and read the block from the disk. If
   it has none, take zeros.
3. Wait for the I/O. Look at the state and the map of the clone again. If it
   still does not have the page, and the state is the same, the data are right.
   If not, throw them away and start again. A mark that it is out of sync gives
   an error.

Both sides use `map_sem`. The second look of a reader takes it after the wait for
the I/O. The one who switches the map releases it before the write is sent, and
before a block that the original gives up can be used again. Loading a pointer
or a counter without the lock would not be enough. No sequence counter is needed,
as the map of the clone only gets more pages.

This is right because the clone always gets its page before anything else
happens: before a write is sent, before a block is freed or moved, and before a
block comes into a hole. So if the clone does not have the page in step 3, none
of these had begun when the I/O ended. The maps do not have to be looked at in
one step either: whatever happens between the two lookups shows in step 3.

It cannot go on for ever, since a page comes into the map of the clone only once
and the state changes at most twice.

What this means for the code:

- A page of the clone gets valid in the page cache after step 3, and not in the
  end of the I/O, which cannot sleep. So clones get their own functions for
  reading and for read-ahead. They send the I/O for all pages, wait for it, and
  then check each page. Pages that are valid stay right, as a clone never changes.
- A direct read of a clone goes through the page cache, as some others do now. So
  its buffer can be a mapping of the original: no lock is held when that page is
  written to.
- The page of the frag file is read in the same way, with the `t64_cow` of the
  frag file.
- Property lists and all other records of a file in the clone are read from the
  mcell that the `t64_cow` names, with the same check after that.
- With pages of memory of more than 8 KiB, each part is checked.

### Locks

This is added to the [order of today](tru64_write_steps.md#lock-order), from the
outside in:

1. The inode lock, and the invalidate lock of the page cache
2. The lock of a folio of the original. A write fault fills a hole with it.
3. `clone_sem` of the fileset, shared. Only the start of
   [deleting the clone](#deleting-the-clone) takes it alone.
4. `lock` of a `t64_cow`, **of one file at a time**
5. `map_lock` or `attr_sem` of the file, `map_lock` of a quota file, the
   transaction, and `space_lock`, as today
6. `map_sem` of a `t64_cow`, for a short time, like the other `map_sem`

- A change of several files, for example `rename()` with two directories, the
  quota files and the frag file, asks for each of them one after the other. What
  the clone has got stays, so no two of these locks are needed at once.
- Who has `lock` takes no folio lock, touches no memory of a user and does not
  wait for a reader of the clone. Copies go from disk to disk through pages of
  their own. Clearing a part of a page goes through the page cache, so it comes
  after the copy and without `lock`.
- Who has the lock of a folio of the clone only takes `map_sem`.
- `lock` is only taken with `memalloc_nofs_save()`, and reading a clone allocates
  memory in the same way. Freeing memory can evict a deleted inode, and that
  needs `lock` of the quota files and the frag file.
- A hole in a quota file is filled before `lock` of the file that changes is taken.
  Today `t64_fill_locked()` and `t64_chown()` do that under the `map_lock` of the
  file. It needs `lock` of the quota file now, and only one `lock` is held at a
  time. So both get the blocks for the quota files first, with a check in the
  transaction that they are there, and start again if not.
- The hooks come before `t64_txn_begin()` and before `map_lock`. Lockdep checks
  it, and a function that changes a page checks that it was done.
- Writeback and the code of the log take none of the new locks and wait for no
  reader. An inode that writeback stores was split before it got dirty. If only
  its access time changed and it is shared, it is not stored.

### No space

If there is no block for a copy, the original goes on and the clone is damaged,
as on Tru64. Otherwise a forgotten backup stops a server. But the module goes
further than Tru64, so that no change that it makes itself can be read in the
clone without an error:

- The mark goes only to the file (`outOfSyncClone` in its attributes, in the mcell
  of the clone), not to the fileset. Tru64 also looks at the mark of each file,
  and reads of it fail there. The mark of the fileset would make Tru64 stop
  splitting other files, and their changes would show in the clone without an
  error.
- It is durable before the new data is written and before an old block can be used
  again. It takes the place of step 4, and step 5 waits for it. In step 6 the
  state in memory changes. It needs no block and no mcell, because the file is split already.
- **Whoever sets a mark makes it durable before they release `lock`**, with a sync
  of the log. That holds for each way to set it: no block for a copy, an old page
  that cannot be read, a truncate without an mcell, and a split or a change in a
  fileset that Tru64 has marked. With the mark in memory, nobody copies pages of
  this file any more. So if the mark got lost in a power cut, a later write could
  be on the disk, and the clone would show it without an error.
- The state in memory changes before a block of the file can be used again, also
  by the same transaction.
- If not even the split is possible, the change fails with `ENOSPC`. Tru64 goes on
  and marks only the fileset. The split needs an mcell, and with no free block the
  BMT cannot grow, so on a full volume this can happen often.
- Copies of file data do not use the blocks that are kept free for metadata.
  Splits and copies of metadata pages do.
- All other files are split and copied as before.

A message in the kernel log names the clone and the first file that lost its old
contents.

**A fileset that Tru64 has marked already.** Tru64 sets this mark in two cases:
when it found no space for a copy, and when the original changed while a deletion
of the clone was waiting, which it then could not do (`hold_cloneset()`,
`bs/bs_bitfile_sets.c:6332`). In both cases later changes of any file can show in
the clone without a mark of that file. There is no way to find out which files
that are. Pages that the clone has itself can be wrong too: while the deletion was
waiting, a page was changed without a copy, and that is only known in memory
(`noClone`). After the file is opened again, a truncate gives the changed page to
the clone, as it only looks at the mark of the file (`xfer_xtnts_to_clone()`,
`bs/bs_delete.c:2401`). So no page of such a clone can be shown to be right.

The module does what Tru64 does:

- A file with a mark of its own gives `EIO` for each page (`bs/bs_buffer2.c:1094`
  and `:1366`).
- All other files can be read. An error for a part of the pages would only look
  safe, and would take away data that can be read today. There is no option for
  it.
- The mount prints a warning with the name of the clone. It says that files of it
  may have newer data than at the time of the clone, and also newer sizes, owners,
  times and attributes. Tru64 prints "do not continue to use this clone fileset"
  (`bs/bs_bitfile_sets.c:3140`).
- Writing to the original goes on, and the module keeps splitting and copying. If
  it splits a shared file, or changes a split file that does not have all pages,
  the file in the clone gets its own mark. What the module writes never depends on
  the mark of the fileset.

### A full volume

With a clone, deleting a file that the clone has gives no space back. Truncating
it gives back only what the clone does not need. And each change can need an
mcell for a split:

| Action | Gives back | Can it fail on a full volume? |
|---|---|---|
| Delete a file that the clone has | Nothing | Yes, `ENOSPC`. It splits the file, and also the directory, the quota files and the frag file if they have not changed since the clone |
| Delete a file that is newer than the clone | All of its blocks | Yes, the first time for a directory: the directory, the quota files and the frag file can need the split. After that, no |
| Delete the clone | All blocks that only the clone has, and all files with `deleteWithClone` | No, see [below](#deleting-the-clone) |

A missing block for the copy of a page stops none of this, only missing mcells
do. The directory or the other file gets the mark in the clone instead. For the
frag file that is bad: the ends of all small files in the clone are lost. So its
copies, and those of directories, may use the blocks that are kept free for
metadata.

The quota files and the frag file change with nearly each operation. So they are
split when the domain gets writable, which takes three mcells for each fileset.
If that fails, the mount goes on and the next change tries it again.

Deleting the clone is the only sure way out. The error comes with one line in the
kernel log for each mount: the volume is full, the clone with this name holds
space, and deleting it gives the space back. The documentation says the same.
The number of blocks that only the clone has is not stored anywhere on a Tru64
volume, so the message cannot name it.

### Deleting the clone

With the ioctl and the tool `rmfset` from [clones.md](clones.md), for
`CAP_SYS_ADMIN`. A clone that is mounted gets `EBUSY`. The steps are those of
Tru64 (`bs_bfs_delete()`, `bs/bs_bitfile_sets.c:4379`, and
`delete_clone_set_tags()`, `:3633`):

1. One transaction marks the clone as deleted and puts it on the list of filesets
   to delete (`delPendingBfSet`). It is made with `clone_sem` taken alone, so no
   change is in the middle of a copy. From here on a change in the original copies
   nothing any more. Nobody reads the clone, as it is not mounted. Files of it
   that are still in memory are evicted first.
2. For each entry in the tag directory of the clone: a split file gives its
   blocks and mcells back, a shared one only loses its entry. If the original
   has `deleteWithClone`, it gets the state deleted and goes on the delete list
   in the same transaction. A file is split only if the mcell has the tag of the
   clone's fileset and that of the file. The original of a shared one can be
   deleted by now, and its mcell can belong to another file.
3. The last transactions free the tag directory of the clone, take the clone off
   the list and out of the original fileset, and set the number of clones to 0.

**Files of the clone are not freed like other files.** A split file of the clone
has a copy of the stat data, with the owner and the fragment of the original.
Neither is its own. Freeing it must change no quota, and must not give the
fragment back, which the original still uses. HP does nothing for a clone either
(`fs_delete_frag()`, `fs/fs_file_sets.c:1302`). So this is a function of its own,
which only frees blocks and mcells, and `t64_cut_some()` and `t64_free_some()`
refuse an inode of a clone.

An original with `deleteWithClone` does give its fragment back, as that is still
its own. Its quota was given back before. If a program still has it open, it is
freed when that closes it, as any deleted file.

None of these steps takes a block or an mcell. They only change records that
exist and free things, always from the end of a map, so no map gets longer. The
log has its own space. The fragment of an original changes a page of the frag
file, but from step 1 on nothing is copied. So it works on a full volume, and a
test does it with no free block and no free mcell.

After a crash, Tru64 finds the clone on the list and goes on with step 2. The
module does the same when it mounts for writing. A read-only mount does not show
such a clone.

### What keeps a domain read-only

The checks below come before the first write, and stay after the last pull
request:

| State | Why |
|---|---|
| The delete list has blocks of an unfinished truncate with a `cloneId` that is not 0 | They belong to the clone, and only Tru64 can move them |
| More than one clone for a fileset, a clone of a clone, or links between the two that do not agree: `origSetTag`, `nextCloneSetTag` and `numClones` | Damage |
| A clone that has no fileset as its original | Damage. Such a clone must not be taken for an original |
| A half-deleted clone, until pull request 7 is in | Finishing it is not tested enough before |
| A split file and its original that do not agree: `cloneCnt`, `maxClonePgs`. Found when the file is used | That file gives an error, the others go on |

On a read-only mount, a file of a clone gives an error for all of its data if it
lacks a page that is on the delete list. This is built already.

## How it is checked

| Check | What it shows |
|---|---|
| `tests/hp-tools/recover`, HP's recovery code, after a crash at any point | Tru64 can replay our log, with the same result as the module |
| `fixfdmn`, HP's repair program, on each volume | HP's tool finds nothing to repair. It looks up the names in a clone's directories, checks the fragments of a clone against those of the original, and accepts `deleteWithClone` if the fileset has a clone (`fixfdmn_metadata.c:9905`) |
| `tests/tru64-image/check.py` and `fsck_advfs -T` | Each block has one owner, `cloneCnt` and the entries agree. Both need more rules for split files |
| `advfs-fuse` with its patch, and the reader of `fsck_advfs -S` | Two readers that do not share code with the module show the clone as it was |
| A list with a checksum of each file in the clone, from before the first change | Each file in the clone reads as before, or gives an error because it has the mark. Nothing else is allowed. This is the main test, and it runs after each step and each crash |
| The quota files against a count of all files, after files are deleted and after the clone is deleted | The quota was given back once |

Tests in the VM: random operations as in `tru64-names.sh` and `tru64-space.sh`
on volumes with a clone, with the clone mounted and read at the same time. Power
cuts with `dm-log-writes`. A full volume, full of data and then also without a free
mcell. An old block that cannot be read, with `dm-dust`. Direct writes and
writes of several threads to the same page. A build option makes the steps of a
copy and of a read wait at each point between two of them, so that each order is
seen. A power cut right after a write to a page of a file that has just got the
mark, for each way to get it: after the mount the file gives an error, or its
old contents. A direct read of the clone into a mapping of the same page of the
original.
All of it with lockdep and with little memory. xfstests on an original that has a
clone.

The test volumes come from `tests/tru64-image`, which can make a clone, and from
copies of the public real volume with a clone, in local tests only. For more
cases the generator has to make split files with permanent holes, a deleted file
that the clone still has, a clone that is out of sync for a file and for the
fileset, and an unfinished truncate on the delete list.

**What only Tru64 can confirm.** HP's recovery and repair programs are run here,
but no part of HP's kernel that makes or reads a clone. By its source, all of
this should work, but only a real Tru64 system can show it:

- It reads a clone whose blocks came from the original in one step, without its
  delete list, and one with a mark for a file but not for the fileset.
- It finishes a deletion of a clone that the module has started, with the right
  quotas.
- It replays a log of the module on such a volume.

So the mount option stays needed for writing, and the documentation says to keep
a copy of the volume.

## Order of work

Each is a pull request that leaves main working. Until the last one a domain
with a clone stays read-only. Only a module that is built for tests can switch
that off: it is an option of the build and not of the mount.

1. Rules in `check.py` and `fsck_advfs`, more cases in the generator, the text of
   the [warning](#no-space) for a fileset that Tru64 has marked, and the checks of
   [what keeps a domain read-only](#what-keeps-a-domain-read-only).
2. Splitting a file, with a test that only changes attributes.
3. Copying pages and permanent holes, the mark for files that are out of sync,
   swap files, with reads of the clone at the same time.
4. Moving freed blocks to the clone.
5. Deleting files. Directories, quota files and the frag file.
6. Deleting the clone, also after a crash and on a full volume. A half-deleted
   clone is still refused outside of the tests.
7. Crash tests, full volumes, xfstests. Then domains with a clone can be
   written.

## Open points

- The longest chain of records that a split has to copy in one transaction, and
  what the module does if it does not fit. Refusing the change with `EOPNOTSUPP`
  is the safe answer. A transaction of the log has at most 24 pages.
- `fixfdmn` marks a clone as out of sync if one of its files is on the list of
  deleted files (`correct_clone_files_on_ddl()`). The module refuses such a
  volume. Whether it could move the blocks itself is for later.
- Whether `recover` needs a case for a log that ends in the middle of a copy by
  Tru64.
- Striped files and domains of several volumes are refused today. Both need a look
  at the clone code of Tru64 before that changes.
