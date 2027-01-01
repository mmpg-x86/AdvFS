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
| The mcell of the original | Different | **Shared.** The file has not changed since |
| An mcell of its own | Equal | **Split.** The clone has attributes, stat data, property list and a map of its own |
| None | Does not matter | The file is newer than the clone |

The map of a split file has three kinds of pages. They are only looked up below
`maxClonePgs`, the number of pages at the time of the split.

| In the map of the clone | A read of the clone gets |
|---|---|
| A block | That block |
| A permanent hole, -2 | Zeros |
| Nothing, or a hole, -1 | What the original has there now |

So a block has one owner. Either the original has it, and the clone may look at
it, or the clone has it. There are no reference counts.

## What Tru64 does

| Change in the original | Tru64 | Source |
|---|---|---|
| Any first change of a file | Splits it in one transaction: new mcell for the clone, a copy of all records but the map, the entry in the clone's tag directory, `cloneCnt` in the original | `bs_cow()` and `clone()`, `bs/bs_bitfile_sets.c:7149` and `:5916` |
| A page is overwritten | Takes a block for the clone, copies the old page, waits until the copy is on the disk, then ends the transaction with the clone's map. The write comes after that | `bs_cow_pg()`, `:6760` |
| A hole is filled | The clone gets a permanent hole, as long as the hole in the original | `make_perm_hole()`, `bs/bs_stg.c:5839` |
| A page is behind `maxClonePgs` | Nothing | `:6836` |
| Truncate | Splits the file. The blocks go to the delete list, and from there to the clone if it has no such page, otherwise they get free | `xfer_xtnts_to_clone()`, `bs/bs_delete.c:2331` |
| Delete | The name goes and the quota is given back. The file itself stays, with `deleteWithClone` set, until the clone is deleted | `rbf_delete()`, `bs/bs_delete.c:419` |
| No space for the clone | The write goes on. The clone gets a mark that it is out of sync, for the file and for the fileset. Reads of that file fail | `bs_cow_pg()`, `clone_out_of_sync` |

Directories, index files, quota files and the frag file are files of the
fileset. Their pages are copied in the same way. That also keeps the fragments
of the clone right: a fragment that is given back and used again changes a page
of the frag file, which the clone gets first.

## What the module will do

### Splitting a file

One transaction, as on Tru64. It comes before the first change of anything in
the file, also for its times, its link count, its attributes or a name in a
directory. A crash leaves the file shared or split.

A file with many property list records needs more mcells than one transaction
can change. How long a chain can get, and what Tru64 does with one that does not
fit, is an [open point](#open-points).

### Overwriting pages

1. Split the file if it is shared.
2. Find the pages below `maxClonePgs` that the clone does not have.
3. Take blocks for them in memory. Copy the old contents from the disk to them.
   Flush the disk.
4. One transaction: the blocks in the bitmap and in the map of the clone.
5. Wait until this transaction is durable, and until no read of the clone uses
   the old block any more.
6. Write the new data.

| A crash after step | Leaves |
|---|---|
| 3 | The old file. The copies are in free blocks |
| 4 | The old file. The clone has its copy, and it is the same |
| 6 | The new file, and the clone with the old contents |

Steps 1 to 4 happen when a page gets dirty, in `write()`, in the page fault of a
mapping and before a direct write, and not in writeback. There an error can
still be returned, and no memory has to be found to free memory. Step 5 happens
before the write is sent to the disk. The source of the copy is the disk, never
the page cache of the original. Each page that got dirty after the mount has
gone through this, so the disk has the old contents.

A write copies as many pages as it is going to change, up to 1 MiB at once, so
that a large write needs one flush for each MiB and not for each page.

### Metadata pages

The pages of directories, of the quota files and of the frag file change in
transactions. Their copies must be durable before the transaction that changes
the page is written back. The change is found before the transaction begins, as
for a place for a new name now. Then the pages get copied as above, in a
transaction of their own.

Quota files and the frag file change in nearly each transaction. So all of their
pages that the clone needs are copied when the first one changes, if the file
has at most 1 MiB. Larger ones are copied in pieces of 1 MiB.

### Filling a hole

The transaction that puts the block into the map of the original also puts a
permanent hole into that of the clone.

### Freeing blocks

Truncate, punching a hole, and the page that takes the place of a fragment. Each
transaction of `t64_cut()` takes a part of the blocks out of the map of the
original. For each of them it does one of two things in the same transaction:

- The clone has the page, or the page is behind `maxClonePgs`: the bit in the
  bitmap is cleared, as now.
- It does not: the block goes into the map of the clone, and its bit stays.

Nothing is copied. Tru64 needs its delete list for this, because its two halves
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

### Reading the clone at the same time

Both have one super block, and both can be mounted. Two things can go wrong:

- The clone has looked up a block in the original, which then gets overwritten
  or freed before the read is done. Each read of the clone from a block of the
  original counts on the inode of the original. Step 5, and giving blocks back,
  wait until that count is 0.
- The inode of the clone is in memory and the file gets split. The transaction
  that splits it, or adds to its map, also changes the map in memory, with
  `map_sem` of the clone's inode.

### No space

The decision is the same as on Tru64: the original goes on and the clone gets
the mark. Otherwise a forgotten backup stops a server.

One case is different. If not even the split is possible, Tru64 marks only the
fileset. The file then looks shared, and the clone shows the new contents
without an error for that file. Here the change fails with `ENOSPC` instead.
That needs only an mcell, so it is rare.

### A full volume

With a clone, deleting a file that the clone has gives no space back, and it can
even fail with `ENOSPC`, if there is no mcell for the split. Truncating it gives
back only what the clone does not need. This frees space:

| Action | Gives back | Can it fail on a full volume? |
|---|---|---|
| Delete a file that is newer than the clone | All of its blocks | No, as now |
| Delete the clone | All blocks that only the clone has, and all files with `deleteWithClone` | No, see [below](#deleting-the-clone) |

So the error for a file that cannot be deleted comes with one line in the kernel
log for each mount: the volume is full, the clone with this name holds space,
and deleting it gives the space back. The documentation says the same. The
number of blocks that only the clone has is not stored anywhere on a Tru64
volume, so the message cannot name it.

### Deleting the clone

With the ioctl and the tool `rmfset` from [clones.md](clones.md), for
`CAP_SYS_ADMIN`. A clone that is mounted gets `EBUSY`. The steps are those of
Tru64 (`bs_bfs_delete()`, `bs/bs_bitfile_sets.c:4379`, and
`delete_clone_set_tags()`, `:3633`):

1. One transaction marks the clone as deleted and puts it on the list of filesets
   to delete (`delPendingBfSet`). From here on a change in the original copies
   nothing any more.
2. For each entry in the tag directory of the clone: a split file gives its
   blocks and mcells back, a shared one only loses its entry. If the original
   has `deleteWithClone`, it is deleted in the same transaction, as a file
   without names is now.
3. The last transactions free the tag directory of the clone, take the clone off
   the list and out of the original fileset, and set the number of clones to 0.

None of these steps takes a block or an mcell. They only change records that
exist and free things, always from the end of a map, so no map gets longer. The
log has its own space. So it works on a full volume, and a test does it with no
free block and no free mcell.

After a crash, Tru64 finds the clone on the list and goes on with step 2. The
module does the same when it mounts for writing. A read-only mount does not show
such a clone.

## How it is checked

| Check | What it shows |
|---|---|
| `tests/hp-tools/recover`, HP's recovery code, after a crash at any point | Tru64 can replay our log, with the same result as the module |
| `fixfdmn`, HP's repair program, on each volume | HP's tool finds nothing to repair. It looks up the names in a clone's directories, checks the fragments of a clone against those of the original, and accepts `deleteWithClone` only with a `cloneCnt` above 0 (`fixfdmn_bmt.c:1838`) |
| `tests/tru64-image/check.py` and `fsck_advfs -T` | Each block has one owner, `cloneCnt` and the entries agree. Both need more rules for split files |
| `advfs-fuse` with its patch, and the reader of `fsck_advfs -S` | Two readers that do not share code with the module show the clone as it was |
| A list with a checksum of each file in the clone, from before the first change | The clone did not change. This is the main test, and it runs after each step and each crash |

Tests in the VM: random operations as in `tru64-names.sh` and `tru64-space.sh`
on volumes with a clone, with the clone mounted and read at the same time. Power
cuts with `dm-log-writes`. A full volume. xfstests on an original that has a
clone.

The test volumes come from `tests/tru64-image`, which can make a clone, and from
copies of the public real volume with a clone, in local tests only. For more
cases the generator has to make split files with permanent holes, a deleted file
that the clone still has, and a clone that is out of sync.

No check replaces Tru64 itself. HP's recovery and repair programs are run here,
but no part of HP's kernel that makes or reads a clone. So the mount option
stays needed for writing, and the documentation says to keep a copy of the
volume.

## Order of work

Each is a pull request that leaves main working. Until the last one a domain
with a clone stays read-only, and only the tests can switch that off.

1. Rules in `check.py` and `fsck_advfs`, and more cases in the generator.
2. Splitting a file, with a test that only changes attributes.
3. Copying pages and permanent holes, with reads of the clone at the same time.
4. Moving freed blocks to the clone.
5. Deleting files. Directories, quota files and the frag file.
6. Deleting the clone, also after a crash and on a full volume.
7. Crash tests, full volumes, xfstests. Then domains with a clone can be
   written.

## Open points

- The longest chain of records that a split has to copy in one transaction, and
  what the module does if it does not fit. Refusing the change with `EOPNOTSUPP`
  is the safe answer.
- `fixfdmn` marks a clone as out of sync if one of its files is on the list of
  deleted files (`correct_clone_files_on_ddl()`). The module never makes that
  state, but a volume that Tru64 left after a crash can have it. Such a volume
  has to stay refused.
- Whether `recover` needs a case for a log that ends in the middle of a copy by
  Tru64.
- If a fileset is already out of sync when it is mounted, its clone is of no use
  for the files that changed. Tru64 does not copy for it any more. The module
  would do the same.
