# Format version 5: design and why (paused)

> **Paused.** Version 5 is the project's own format and the backup option. It is
> **not on main**: main only refuses such a volume. Its code is on branches
> outside main (168 commits for the kernel and 137 for the tools). Nothing of it
> is offered to the Linux kernel community. The work on
> [Tru64 volumes](tru64_layout.md) comes first.

This file summarises the design. It is not the full specification, and the full
text is not in the repository. Sizes are those of the reviewed design. Test
numbers are in [results.md](../50_validation/results.md).

## Why it was designed

The project's own version 4 keeps the limits of the old layout. Version 5 was
to match current file systems, with XFS as the measure.

| Limit | Own version 4 | Version 5 |
|---|---|---|
| Volume and file size | 32 TiB (32-bit block and page numbers) | 8 EiB |
| Block size | 8 KiB, from the Alpha page size. No current hardware has it | 4 KiB, or 16 or 64 KiB |
| File numbers | About 2.1 billion (31 bits) | 64 bits |
| Attribute value | About 1,290 bytes | 64 KiB |
| Times | 64-bit seconds, in microseconds | Nanoseconds, and a creation time |
| Unwritten space | None, space is written with zeros | Marked as unwritten |
| Journal size and numbering | 512 MiB, and numbers that run out after 32 TiB of writes | 64-bit numbers |
| Checksums | First metadata block only | All metadata |
| Ids | Made from 32-bit time | 128-bit UUIDs |
| Quotas | Users and groups | Users, groups and projects |

Creating files was slow too, because one transaction ran at a time. Measured on
2026-12-25 on one machine, as reported: own version 4 about 14,000 empty files
per second with 1 process and 11,000 with 16, an early version 5 branch 44,000
and 39,000, XFS 36,000 and 125,000.

Version 5 is built for NVMe drives. Hard disks keep working, but no longer steer
the design.

## The structures, and why

### General rules

- Numbers are little-endian, checksums are CRC32C.
- AdvFS updates in place with a journal, like XFS. It is not a copy-on-write
  file system like btrfs.
- Version 5 has a magic number of its own, `ADVFS_MAGIC_V5`, so it is never
  taken for a Tru64 volume. HP used the number 5 for another format of its own,
  which never shipped.

### Block sizes

The volume header names the block size: 4, 16 or 64 KiB. 4 KiB is the default.
64 KiB is for some ARM systems. If the physical sector of a drive is larger than
the block, mkfs warns, because a torn write could damage a neighbour block that
the log does not hold.

### Volume header and copies

The header fits in one sector of 512 bytes, which a disk writes completely or
not at all. It is at byte 131,072, with a near copy at byte 196,608 and a far
copy in the last 64 KiB unit of the volume. A change writes the far copy, the
near copy and then the header, with a flush after each.

### Block header and checksums

Every metadata block starts with 128 bytes: magic number for its kind, CRC32C
of the block, UUID of the metadata, its own address, owner and reuse counter,
journal number and position in the owner. Damage and misplaced writes are found.
File contents have no checksums. A lost write, which leaves an old version of a
block at its own address, passes every check. This is a named limit.

### Feature marks

There are three kinds: a volume with an unknown mark is refused, or only read,
or refused only as far as the log is concerned (every mount except
`norecovery`). Records in a file and kinds of unfinished work carry their own
rules for code that does not know them.

### B+trees changed in place

- One tree code serves the pieces of badly fragmented files and the index of
  large folders. Counts of shared blocks would use it too.
- The trees are changed in place and protected by the log.
- A piece of a file is an entry of 16 bytes: offset in the file, block number
  (52 bits), volume (8 bits), and the marks hole, unwritten and shared. It has
  no length, a piece runs to the next offset.
- A tree block of 4, 16 or 64 KiB holds 244, 1,012 or 4,084 entries. The height
  is at most 8.

Version 4 stops at about 320,000 pieces for a file and 2 million names for a
folder. The trees remove both limits.

### Free space: bitmap with a summary

- Free space stays a bitmap, one bit for each block. A delete then never needs a
  new block, and fsck can rebuild it.
- A summary file on top has, for each bitmap block, the free blocks and free
  runs (24 bytes), and upper levels that are hints. A mount reads the top level
  only, not the whole bitmap.
- One bitmap block covers 31,744 blocks (124 MiB at 4 KiB). That area is the
  unit of locks.
- Trees for free space were left for later. Numbers are reserved.

### The merged log, and why it is not an LSM tree

Changes of many transactions are collected and merged in memory, and written as
one segment that holds whole transactions. A transaction changes at most 64
different blocks.

The idea of merging comes from log-structured merge trees. It is **not** an LSM
tree: the main structures are not rewritten by compaction, and reads never search
several levels. The log is only for recovery.

| Part | Size or rule |
|---|---|
| Place | One area on volume 1, with an anchor at each end |
| Anchor | 128 bytes inside one sector, two of them |
| Page | 4 KiB at every block size, header of 64 bytes |
| Segment | Header of 64 bytes, footer of 32, valid only if every page is |
| Record | Header of 24 bytes: a whole block, or a piece of one |
| Size | mkfs takes 1/2048 of the volume, between 64 MiB and 256 MiB. Small volumes get less. The format allows 1 GiB |

Rules that make it safe:

- The first change to a block after it went to its place puts the whole block
  into the log. Replay never reads the old block, so a half-written block does
  no harm.
- A block goes to its place only when something durable says that its segment
  was durable.
- A freed block is used again only when its release is durable and the tail has
  passed its last record. This replaces revoke records.
- Epochs and segment numbers never start again.
- Recovery flushes the log device before it writes anything, and refuses the
  mount if damage lies in the part that was durable. fsck is the way out.

### Cells and file records

- Metadata of files is in cells of 496 bytes, 8 in a 4 KiB block. A cell address
  has 64 bits and names a block of the cell file, so cell blocks can move.
- A cell holds records with a length, a version and a rule for unknown code.
- The file record has 160 bytes: size, blocks, four times with nanoseconds, a
  change counter, parent folder, owner, group, project and marks.
- A file directory maps a file number to its first cell (16 bytes each). Maps of
  full blocks let several writers create files at once.
- Tiny files, up to half a block and at most 4 KiB, live in their cells. They
  need no data block and no second read. They are written twice, through the
  log.
- Attribute values above a quarter of a block get blocks of their own, up to
  64 KiB.
- Fragments as in Tru64 were not taken over. Every write at the end of a small
  file would touch blocks that other files use too.

### Folders and the folder index

The folder stays a list of blocks with names, in no order, so positions of
readdir stay valid. Each entry has the file number, reuse counter, type and
name. A folder gets an index on disk when it gets its fourth block: a B+tree of
a SipHash-2-4 hash with the seed of the volume, at most 6 levels. The index is
only a help: the names count, and fsck rebuilds it from them.

### Several volumes

Up to 255 volumes. The log and the table of volumes are on volume 1. Every
volume gets a member number that is never used again, so an old disk is not
taken for a new one. A mount needs every volume of the table.

## Several transactions at a time

The design passed its review, and the code was written and reviewed on a
branch. Nothing on disk changes for it.

- A transaction works on private copies and owns the parts it changes (a cell,
  an entry, a tree or folder block) until its commit.
- If two wait for each other, the younger one gives way and runs again. After
  four tries it runs alone.
- The commit is one short serial step. Bitmap, summary and quota use are never
  owned. They are booked as differences at the commit.
- Rare operations run alone.

## Shared blocks (reflink): design only

Closed as a design, not written.

| Rule | In short |
|---|---|
| S1 | A tree per volume counts only blocks that two or more pieces share |
| S2 | A mark in a piece means "look into the tree" |
| S4 | One transaction per step, no new log record |
| S5 | A hold of free blocks for the tree |
| S6 | A block is written in place only when it is durably known to be unshared |

A missing mark would let one file write into the blocks of another. So S6 has
to hold for every writer in place, including swap files, zeroing and writeback.

## Snapshots: design only

Closed as a design, not written.

| Rule | In short |
|---|---|
| N1 | A snapshot is a read-only fileset made in one transaction that copies nothing |
| N2 | The metadata of a file is copied before its first change |
| | Data blocks are shared through the counts of shared blocks |
| N5, N6 | Large files are copied in the background, with space held when the snapshot is made |

On a full volume a write to the original gets "no space". Tru64 let the original
go on and marked the clone as out of sync.

## Upgrade from the own version 4

fsck upgrades an unmounted volume of the project's own version 4, one way, only
on request, with an undo file. It is written on branches.

- Each block of 8 KiB becomes two of 4 KiB at the same place, so the contents
  of files stay where they are. All metadata is built anew in free space.
- It refuses a volume with a journal to replay, with errors, with too little
  space, or with several volumes.
- The switch is one write of 512 bytes. Before it the volume is version 4,
  after it version 5.

Tru64 volumes have no upgrade. Their files are copied to a new volume.

## Later features

Swapping the contents of two files, atomic writes, fs-verity and encryption were
analysed. None needs a new format. Numbers for their marks and records are
reserved. Checksums of contents and compression are not planned.

## What the format review found

The whole format was reviewed on 2026-12-26. **No byte on disk had to change.**
No order of crash, device cache and full ring was found that loses confirmed
data or replays old data, apart from the named limit that damage to the newest
segments of the log can go unnoticed.

Four rules of the text had to be corrected, because the text was weaker than or
different from the code, and tools and a second implementation are written from
the text:

1. When a freed block can be used again.
2. Numbers of the log never start again.
3. The checksum and journal number of a whole block copy in the log mean
   nothing.
4. What the third kind of feature mark does.
