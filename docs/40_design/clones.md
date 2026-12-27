# Fileset clones

This file describes clones as the format of Tru64 has them. Writing to Tru64
volumes with clones is piece 10 of the [roadmap](linux_production_roadmap.md).
The snapshot design of version 5 is summarised in [format_v5.md](format_v5.md).

Status: design, not implemented. Clones need format version 5, which is planned
and not implemented either, see [Compatibility](#compatibility).

A clone is a read-only image of a fileset at one point in time. It takes little
space at first and grows as the original changes. Backups are what it is for:
the files in it do not change while they are read.

The format has had clones since Tru64 (`cloneId`, `origSetTag`,
`nextCloneSetTag`, `ADVFS_PERM_HOLE_START`). This design keeps to that format
and to its main idea: the original stays where it is, and what is about to be
overwritten is copied for the clone first. No block ever has two owners that
both could free it, so there are no reference counts.

## State on disk

Our mkfs makes one tag directory for the domain. It has the entry of the
fileset (tag 1) next to those of the files, the root directory being tag 2.
Tru64 has two levels: a tag directory of filesets, each with a tag directory for
its files. A clone uses that second form: a bitfile in the tag directory of the
domain, whose pages are the tag directory of the clone. Its `BSR_BFS_ATTR`
record has a `cloneId` above 0 and `origSetTag`. As in Tru64 there is one clone of a
fileset at a time to start with. The format has a chain for more.

The entry for a file in the tag directory of the clone says what state the file
is in:

| Entry in the clone | Entry in the original | State |
|---|---|---|
| mcell A | mcell A, same sequence number | shared: the file has not changed |
| mcell B | mcell A, same sequence number | split: it has changed since |
| mcell A | free, or another sequence number | the clone has the file for itself |

A split file has a primary mcell for each of the two. That of the clone has the
attributes and the extended attributes of the time of the clone, and an extent
map in which a page is one of these:

- mapped: the clone has a copy of the page, or got the block from the original,
- a permanent hole: the page was a hole,
- not there: the page is the same in the original, whose map says where it is.

## Operations

**Create.** Write all dirty data and metadata, and keep transactions out. Copy
the tag directory: 8 KB for each 1022 files, so 8 MB for a million of them.
Then one transaction makes the new fileset known and counts it in the original.
A crash before that leaves blocks that only have to be freed.

**First change of a shared file.** One transaction makes the primary mcell of
the clone, copies the records, and puts it into the tag directory of the clone.
Every change of a file goes through this: data, attributes, extended
attributes, link count, names in a directory.

**Overwrite a page.** If the page is not in the map of the clone, copy it to a
new block, add that to the map, and only then write. The order on disk is:
copy, transaction with the map of the clone, new data. Writeback of a page that
was copied first makes sure that the transaction is on disk.

**Free a page** (truncate, punch a hole, delete). Nothing is copied. The block
moves from the map of the original to that of the clone, in the transaction
that takes it out.

**Fill a hole.** The clone gets a permanent hole there.

**Delete a file.** If it is shared, its entry in the original goes away and all
else stays, for the clone. If it is split, blocks that the clone does not have
yet move to it, and the rest is freed.

**Directories.** All pages are copied at the first change. They are few, and it
keeps the copies out of the transactions that change names.

**Read a page of the clone.** Look at the map of the clone first, then at the
one of the original. The original must not write to the block before this read is
done. A read that uses a block of the original counts as in flight on the inode
of the clone. Whoever has added a page to the map of the clone waits for that
count to get to 0 before the block is written or freed.

**Delete the clone.** Mark it as deleted, which is what a mount looks for to go
on after a crash. Then go through its tag directory: leave shared files alone,
and free the mcells and blocks of all others. The tag directory is last.

**No space for a copy.** The original goes on, as in Tru64, and the clone gets
`ADVFS_BFS_OD_OUT_OF_SYNC`. Reads from it give an error from then on. The other
choice, an error for the write to the original, would let a forgotten backup
stop a server.

**Move blocks** (defragment, empty a volume). The original can move a block
that a clone reads, after it has waited for reads of the clone as above. To
empty a volume the blocks and mcells of the clone have to move as well.

## Interface

- `ADVFS_IOC_CLONE_CREATE`, `_DELETE` and `_LIST`, for `CAP_SYS_ADMIN`, and
  tools with the names from Tru64: `clonefset`, `rmfset`, `showfsets`.
- `mount -o ro,fileset=NAME <device> <dir>` mounts a clone while the original is
  mounted. Both have one super block, since they share volumes, log and
  allocator. The mount starts at the root directory of the clone.
- An inode is known by fileset and tag, not by the tag alone. That goes for the
  inode cache and for NFS file handles.
- `stat` shows another device number for a clone, or programs would take a file
  and its image for hard links of each other.
- Inodes of a clone cannot be changed, whatever the mount says.
- Blocks of a clone do not count for quotas. `df` shows them as used.

## Compatibility

A module that does not know clones would mount a domain with a clone without a
complaint and overwrite blocks that the clone needs. fsck would find blocks that
are in no file, or in two. So clones need format version 5. Version 5 is planned
to record which features a volume uses, so that a module or tool that does not
know clones refuses the volume. Its design is still being written, and details
may change. See the [roadmap](linux_production_roadmap.md).

## Order of work

1. Inodes known by fileset and tag, mount option, one super block for two roots.
   Can be tested with a clone that nobody changes.
2. Create and delete.
3. The split, for attributes, extended attributes and directories.
4. Data: overwrite, free, fill, reads of the clone.
5. fsck and advfsdb. fsck has to know shared mcells before any test can check
   its result, so this goes along with step 2.
6. Move blocks, remove a volume.

Tests: a clone is compared with a copy of the original from the same moment
while fsstress and fsx run on the original, with crashes in between
(dm-log-writes), on a full disk, and while a volume is emptied.
