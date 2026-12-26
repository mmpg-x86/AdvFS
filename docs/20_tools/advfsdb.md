# advfsdb: look into an AdvFS domain

**Audience:** developers who debug volumes, and users with a damaged one.
**Source:** [`tools/advfsdb/main.c`](../../tools/advfsdb/main.c).

---

## Synopsis

```
advfsdb [-r] [-V volume]... [-v index] [-f fileset] [--rw]
        <volume> <command> [args]
```

`advfsdb` runs one command and exits.  It shows what is on the volumes of a
domain, down to single records.  Without `--rw` nothing is written.

## Options

Options come before the volume.

| Option | Meaning |
|--------|---------|
| `-r` | Replay the journal in memory first, as a mount would.  Without it, the commands show the disk as it is.  Not together with `--rw`. |
| `-V volume` | Another volume of the domain.  Can be given several times. |
| `-v index` | The volume that block numbers are on, from 1.  Default: 1.  `-v 0` is wrong usage. |
| `-f fileset` | [Version 5](#volumes-of-version-5) only: the fileset, by name or as `#<number>`.  Default: the first one. |
| `--rw` | Allow commands that write. |

A file is named by its path or by `#<tag>`.  Block numbers count blocks of
8 KiB.  Numbers are decimal, or hex with `0x`.  A volume of
[format version 5](#volumes-of-version-5) has its own block size and not all of
the commands.

## Commands

| Command | What it does |
|---------|--------------|
| `verify` | The check of `fsck_advfs -n`.  It replays the journal in memory. |
| `domain` | Identity and attributes of the domain. |
| `volumes` | Volume table, where the metadata files are, free space. |
| `fileset` | The fileset. |
| `ls [-l] [file]` | List a directory.  Default: `/`. |
| `dir <tag>` | List a directory by its tag. |
| `stat <file>` | Attributes, extended attributes and extent map. |
| `cat <file>` | Write the content to standard output. |
| `tag <tag\|file>` | Tag, mcells and records.  A bare number is a tag here. |
| `names [tag]` | All paths, or those of one tag. |
| `block <n> [as <type>]` | Hex dump of a block, or a view of it.  Types: `bmt`, `tagdir`, `dir`, `sbm`, `log`, `super`. |
| `owner <n>` | What a block is used for. |
| `frag` | Fragmentation of files and free space. |
| `orphans` | Files that cannot be reached from the root directory. |
| `log` | Print the journal. |
| `log replay [--dry-run]` | Replay the journal, then empty it.  Without `--dry-run` it needs `--rw`.  With it nothing is written. |
| `export json` | All metadata as JSON. |
| `metadump [-n] <image>...` | [Copy the metadata](#a-copy-of-the-metadata) into images that can be sent to others. |
| `salvage <dir>` | Copy all files to a new or empty directory, as [`fsck_advfs -S`](fsck_advfs.md#copying-files-out) does. |
| `repair tag <n> <field> <value>` | Set one attribute of a file.  Needs `--rw`. |
| `poke <n> <offset> <hex>` | Write bytes into a block.  Needs `--rw`. |
| `header` | [Version 5](#header): the header and its copies. |

## Examples

### The domain

```
$ advfsdb x.img verify
[OK]  journal: clean
[OK]  tagdir page 0: nextFreeMap=122 numAllocTMaps=121
115 files, 4 directories, 1 other, 448 of 8192 blocks allocated, 0 leaks
verify: OK

$ advfsdb x.img domain
Domain root (block 16)
  magic          11081953
  version        4
  domain id      6b2ce972.5dc70
  uuid           be6d72c4-e75e-4e62-b953-9b48f2314866
  RBMT block     32
  volumes        1
Domain attributes
  domain id      6b2ce972.5dc70
  max volumes    1
Changeable domain attributes
  sequence       1
  volumes        1
  owner          0:0 mode 0755
  recovery       ok
  log pages      512

$ advfsdb x.img volumes
Volume table (block 16)
  entry 1: volume 1 state MOUNTED blocks 8192
Volume 1: x.img, 8192 blocks
  RBMT                 1 pages, 32-32
  storage bitmap       1 pages, 3248-3248
  tag directory        1 pages, 400-400
  log                  0 pages
  BMT                 20 pages, 48-67
  misc                 2 pages, 0-1
  free              7744 blocks in 2 areas, the longest has 4928

$ advfsdb x.img fileset
Fileset "default"
  tag          1
  state        1
  owner        0:0 mode 0755
  clones       0
  tags         120 in use, room for 1021
```

### Several volumes

Give the other volumes with `-V`:

```
$ advfsdb -V two2.img two1.img volumes
Volume table (block 16)
  entry 1: volume 1 state MOUNTED blocks 8192
  entry 2: volume 2 state MOUNTED blocks 12288
Volume 1: two1.img, 8192 blocks
...
Volume 2: two2.img, 12288 blocks
...
```

Without `-V two2.img`, `volumes` lists volume 2 in the volume table only, and
`verify` prints `Volume 2 of the domain was not given.` and fails.

### Files

```
$ advfsdb x.img ls -l /subdir
  tag=6       d0755     3     0:0             8192  .
  tag=2       d0755     3     0:0             8192  ..
  tag=9       d0755     3     0:0             8192  nested

$ advfsdb x.img stat /bigfile.dat
Tag 8.8008
Attributes: file
  mode=0100644 uid=0 gid=0 nlink=1 size=24576 rdev=0 parent=2
  atime  1710018000.000000 (2024-03-09 21:00:00 UTC)
  mtime  1710018000.000000 (2024-03-09 21:00:00 UTC)
  ctime  1710018000.000000 (2024-03-09 21:00:00 UTC)
Extent map: 3 pages, 3 blocks, 1 runs, 1 mcells
  pages 0-2: volume 1 blocks 133-135

$ advfsdb x.img cat /hello.txt
Hello, AdvFS!

$ advfsdb x.img tag /hello.txt
Tag 3.8003: mcell 0.2 on volume 1
  Mcell 0.2 on volume 1
    tag 3.8003, set 1.8001, next mcell 0.0 on volume 0, segment 0
    record: type=XTNTS (1) version=0 bCnt=78
      xCnt=2 mcellCnt=1 blksPerPage=16 chain 0.0 on volume 0
      [0] bfPage=0 vdBlk=128
      [1] bfPage=1 end or hole
    record: type=BMTR_FS_STAT (255) version=0 bCnt=100
      mode=0100644 uid=0 gid=0 size=14 nlink=1 rdev=0 parent=2
...
```

`parent` is the tag of the directory in the attributes of the file.  It is 0
for a file that was deleted while it was in use.

### Extended attributes, ACLs and flags

On a volume where the Linux module has set extended attributes:

```
$ advfsdb k.img stat /small
Tag 4.8001
Attributes: file
  mode=0104751 uid=0 gid=0 nlink=2 size=6 rdev=0 parent=2
  atime  1798118408.188000 (2026-12-24 13:20:08 UTC)
  mtime  1798118403.428000 (2026-12-24 13:20:03 UTC)
  ctime  1798118407.012000 (2026-12-24 13:20:07 UTC)
Extended attributes: 2 in 2 mcells
  user.comment = "a comment"
  user.empty = ""
Extent map: 1 pages, 1 blocks, 1 runs, 1 mcells
  pages 0-0: volume 1 blocks 944-944
```

A value is shown in quotes if all its bytes are printable ASCII, and in hex
otherwise.  This includes ACLs:

```
  trusted.x = 0x00ff10
```

A damaged attribute or list is shown with `[ERR]`, and `stat` and `tag` then
exit with 1.

`tag` prints the same, and also the mcells of the list with their records,
`PROPLIST_HEAD` and `PROPLIST_DATA`:

```
  Mcell 0.20 on volume 1
    tag 4.8001, set 1.8001, next mcell 1.25 on volume 1, segment 1
    record: type=PROPLIST_HEAD (19) version=0 bCnt=60
      entry 1 name 13 bytes, value 9 bytes
```

In `export json`, a file with extended attributes has `xattrs`, a list of
`name` and `value`.  The value is always in hex:

```
"xattrs": [{"name": "user.comment", "value": "6120636f6d6d656e74"}, {"name": "user.empty", "value": ""}]
```

A file or directory has `"damaged": true` if its attributes or its extent map
are damaged, or if a directory has damaged pages or entries.  `export` then
exits with 1.

Every file in the JSON has `parent` and `flags`, both numbers.  `stat` and
`tag` print the flags only if one is set.  The values are those of BSD `chflags`:

| Value | Name shown |
|-------|------------|
| `0x1` | `nodump` |
| `0x2` | `uimmutable` |
| `0x4` | `uappend` |
| `0x20000` | `simmutable` |
| `0x40000` | `sappend` |

```
  flags=0x2 uimmutable
```

### Blocks

```
$ advfsdb x.img owner 133
Volume 1 block 133: allocated
  page 0 of tag 8 (file)
8        /bigfile.dat

$ advfsdb x.img owner 48
Volume 1 block 48: allocated
  page 0 of the BMT

$ advfsdb x.img block 16 as super
Block 16 (byte offset 0x20000) as super:
  magic 11081953 at 1372
  domain root: magic 11081953, version 4, RBMT 32, volumes 1, crc d3e8918c (computed d3e8918c)

$ advfsdb x.img block 3248 as sbm
Block 3248 (byte offset 0x1960000) as sbm:
  sequence 0, xor 00000000 (computed 00000000)
  allocated 0-431
  allocated 3248-3263

$ advfsdb x.img block 416 as dir
Block 416 (byte offset 0x340000) as dir:
     0: size 20    tag 2.8002 "."
    20: size 20    tag 2.8002 ".."
    40: size 28    tag 3.8003 "hello.txt"
...
```

The kernel module does not write the xor of a storage bitmap page.  If it
differs from the computed one, `block <n> as sbm` prints `not current`.  This
is not damage, and the exit status is 0.

`owner` prints the paths of the files that use the block, each with its tag.
If directories are damaged, `names`, `owner` and `orphans` warn:
`advfsdb: <n> damaged pages or entries in directories: names can be missing`.

If the mcell of a tag in use cannot be read, `export`, `orphans`, `frag` and
`owner` print `advfsdb: tag <n> has no valid mcell` on standard error and exit
with 1.

### A volume that was not unmounted

`ls`, `stat` and the other commands show the disk as it is, without the
journal.  Use `-r` to see it as after a mount.

```
$ advfsdb c.img log
Journal: 512 pages, 512 with records, lsn up to 9008, needs replay
transaction 2090: 0 records, incomplete, commit lsn 8497
transaction 2091: 2 records, commit lsn 8500
  lsn 8498     page 305  redo blocks-alloc    volume 1 blocks 1325+1
...

$ advfsdb -r c.img verify
[OK]  journal: clean
[OK]  tagdir page 0: nextFreeMap=429 numAllocTMaps=429
329 files, 96 directories, 3 other, 1673 of 32768 blocks allocated, 0 leaks
verify: OK
```

Here `journal: clean` refers to the replayed copy in memory.

`log replay` replays a journal that needs it, and then zeroes the old records,
so that they are not replayed again.  A journal that is clean is left as it
is.

If files were deleted while they were in use, the journal is not marked clean.
It keeps one empty transaction, so that the next mount frees these files, as
with [`advfs-replay`](advfs-replay.md#deleted-files).  Also with `--dry-run`,
`log replay` says:

```
1 files were deleted while they were in use: the next mount or fsck_advfs -p frees them
```

The old records stay if a page of the journal has something else than a journal
in it.  The replay is written all the same, the exit status is 0, and
`log replay` says:

```
The old records are left in the journal: it has a page with other data.
```

If they cannot be zeroed for another reason, it says `the journal is replayed,
but its old records cannot be cleared` and exits with 1.

Like `advfs-replay`, `log replay` writes nothing if pages of a journal that has
to be replayed are damaged.  It then exits with 1.  With `--dry-run` it still
shows what a replay would do, says that a replay writes nothing, and exits
with 1.

`log replay` without `--dry-run` also writes nothing, and exits with 1, if the
journal has to be replayed and a volume given with `-V` does not say in its
superblock that it is in the same domain as volume 1.  The same is so if fewer
volumes are given than the domain has: `advfsdb: give all volumes of the
domain`.

## A copy of the metadata

`metadump` makes an image of a volume that has its metadata and not the
contents of its files.  Others can look into it with the same tools when
something is wrong with the volume.  This section is about version 4.  For
version 5 see [metadump on version 5](#metadump-on-version-5).

```
$ advfsdb x.img metadump x.meta
x.meta: volume 1, 29 of 8192 blocks
Names are scrambled, but their lengths, dots, sizes, times and owners are as they were.

$ fsck_advfs x.meta
115 files, 4 directories, 1 other, 448 of 8192 blocks allocated
CLEAN

$ advfsdb x.meta names 3
/CcbhK.tID

$ advfsdb x.meta stat '#7'
...
Target: CcbhK.tID
```

Here tag 3 is `/hello.txt` on `x.img`, and tag 7 is a symbolic link to it.

### The images

- Give one image for each volume: first the one for the volume in front of
  `metadump`, then those for the `-V` volumes in their order.
- Give all volumes of the domain.  If one is missing, `metadump` says
  `A volume of the domain is missing.`, copies the others and exits with 1.
- An image must not exist.  Else `metadump` says `<image>: File exists` and
  exits with 1.  The existing file is not changed.
- If an image cannot be written, the images that this run made are removed.
- An image has the size of the volume and is sparse.  Its mode is 0600.  The
  blocks are at the same numbers as on the volume.
- The volume is not changed.

### What is in an image

An image has the superblock, the metadata files (RBMT, BMT, tag directory and
storage bitmap), the directories and the targets of symbolic links.  A target
is copied only if it is as the Linux module writes it: mode 0777, one page, with
less than 4096 bytes, no control characters, and zeros behind it.  All other blocks are
zeros, so the data of files is not in it.  A damaged volume can be an
exception, see [below](#a-damaged-volume).

### Names

Without `-n`:

- Each character of a file name, of a part of a link target and of the name of
  an extended attribute is changed, as a rule.  A name is changed in the same
  way everywhere in the images of one run, and differently in the next run.
- Dots stay, and so does the length in bytes.  Letters, digits, `-` and `_`
  stay in this group, but change among each other.  The same is so for other
  punctuation, and for bytes that are not ASCII.
- `lost+found`, a fileset name `default`, the prefixes `user.` and `security.`
  and the names `system.posix_acl_access` and `system.posix_acl_default` stay.
  What is behind a prefix is changed.
- The values of extended attributes become zeros of the same length.  The
  values of these two ACLs stay, with the user and group numbers in them.
- Unused parts of directories and mcells are zeros, so deleted names are not
  in the image.  The same is so for the unused parts of the superblock, of the
  tag directory and of fileset names, and for what is behind the numbers in a
  record.

Sizes, times, owners, modes, the tree of directories and the ids of the domain
are as they were.

With `-n`, names, link targets and extended attributes, with their values, are
as they are on the volume.  The pages are copied whole, so what was deleted
from them can still be there.  The journal is copied too, except for pages that
[do not look like a page of it](#a-damaged-volume).

### The journal

Without `-n`, the journal is replayed into the copy and then left out, because
it has names in it.  `fsck_advfs` then says the same of the copy as of the
volume, without the line about the replay.  With `-n`, the copy needs a replay
if the volume does.

If pages of the journal are damaged, `metadump` without `-n` says so and exits
with 1.  The images are still written:

```
1 of 512 pages of the journal are damaged.
```

### A damaged volume

Damage in what is copied is in the image too.  But `metadump` leaves out a
block that does not look like what it should be, or that is also part of a
regular file: it can be the data of a file.  The image then has less of what is
wrong than the volume.

```
journal: the mcell-write record at LSN 9618 cannot be replayed (error 7)
The journal cannot be used completely, and it is left out.
j.meta: volume 1, 115 of 32768 blocks
1 blocks of metadata do not look like that, and are left out.
Names are scrambled, but their lengths, dots, sizes, times and owners are as they were.
```

The exit status is then 1, and the images are still written.  The same blocks
are left out with and without `-n`:

- a block that is also part of a regular file,
- a BMT page that is not valid,
- a tag directory page whose header is not valid, or that does not have the
  number of its place,
- a page of the storage bitmap that does not agree with the blocks in use,
- the target of a symbolic link that is not as described
  [above](#what-is-in-an-image),
- a superblock without its magic number,
- a page of a directory that does not look like one,
- with `-n`, a page of the journal that has no valid header and is not all
  zeros.

A block that cannot be read is left out too, and is reported as
`Volume <v>, block <n> cannot be read.`

Nothing in a page of the storage bitmap says that it is one.  So it is
compared with the blocks that are in use, as they are after a replay of the
journal.  Words of 32 bits that differ are changed to what the blocks in use
say, if there are at most 16 in a page.  With more the page is left out.  Words
that are all 0 or all 1 stay as they are and are not counted.  In the header of
each page the sequence number is set to 0 and the xor is computed again.  So the image can have less of small
leaks than the volume.

If words were changed, the exit status is 1, and `metadump` says:

```
3 words of the storage bitmap do not agree with the blocks in use, and are changed.
```

If a map of the storage bitmap is wrong and leads to the data of a file, only
words of it that are all 0 or all 1 can be in the image as they were.

Limit: the type of a small file without control characters and with mode 0777
was damaged to that of a symbolic link.  The two cannot be told apart.  With
`-n` the content of the file is in the image.  Without `-n` it is scrambled like
a link target.  The exit status can be 0.

### Sending it

Pack the images so that they stay sparse, for example with GNU tar:

```
$ tar -cSzf x.tar.gz x.meta
```

For this example the archive has 10 KiB, for an image of 64 MiB.  `tar -xzf`
unpacks it as a sparse file again.  Say which tools made the image and whether
`-n` was used.

## Volumes of version 5

[Format version 5](README.md#format-version-5) is shown by these commands:

| Command | What it does on version 5 |
|---------|---------------------------|
| `header` | [The header and its copies](#header). |
| `block <n>` | [One block of metadata](#block). |
| `log` | [The log](#log). |
| `verify` | [The complete check](#verify-volumes-and-fileset). |
| `volumes` | [The volumes, their metadata files and free space](#verify-volumes-and-fileset). |
| `fileset` | [All filesets](#verify-volumes-and-fileset). |
| `ls [-l] [file]`, `stat <file>`, `tag <file>`, `cat <file>` | [Folders and files](#files-on-version-5). |
| `metadump [-n] <image>...` | [A copy of the metadata](#metadump-on-version-5). |

`domain`, `dir`, `names`, `owner`, `frag`, `orphans`, `export`, `salvage`,
`repair` and `poke` are not there yet.  They say `<volume> has
version 5 of the format, and "<command>" does not know it yet` and exit with 2.
Nothing can be written to the volumes yet.

[`mkfs_advfs -x v5`](mkfs_advfs.md#volumes-of-version-5) makes such volumes.
The examples of `header` and `block` are from one of 64 MiB.

`advfsdb` uses these commands on a volume that [has version
5](README.md#which-version-a-volume-has).  A volume [in
doubt](README.md#a-volume-in-doubt) is read as one of version 4, and `--rw`
exits with 2.  Before `--rw` opens a volume with a damaged superblock, it can
[search the whole volume](README.md#the-search-before-a-write).  The command
`header` reads any volume as one of version 5.

- A disk that [does not belong to the file system any more, or was being
  added](fsck_advfs.md#volumes-that-are-added-or-removed), is left out, with a
  line on the error output that says so.  `header`, `block` and `metadump` leave
  out nothing.
- The log is always replayed in memory.  `-r` and `--rw` exit with 2.  This is
  so for `header` on any volume.
- `-V` gives more volumes of the same file system.  `header` takes one volume
  only.
- `-f` is for `ls`, `stat`, `tag` and `cat`.  Other commands exit with 2.  On a
  volume of version 4 `-f` exits with 2 too.
- `-v` has to be the number of a volume that is given.  `block` reads from that
  volume.  `header` does not look at it.
- If there is no good header, every command but `header` exits with 2.  It says
  to look with `header`, and that the volume can also have version 4 with an
  interrupted change to version 5.
- If the header has an incompatible feature that `advfsdb` does not know, it
  warns that what is shown can be wrong.
- The volume is only read.  If it is in use, a warning says that what is shown
  can be wrong.

### header

```
$ advfsdb v.img header
header    at byte 131072: generation 1, used
near copy at byte 196608: generation 1
far copy  at byte 67043328: generation 1

  layout         2
  generation     1
  uuid           4d99d7a9-6c26-4795-96a9-4baf3292be29
  metadata uuid  4d99d7a9-6c26-4795-96a9-4baf3292be29
  volume         1
  member         1
  block size     4096 bytes
  blocks         16384
  alignment      4096 bytes
  device size    67108864 bytes
  log            512 blocks at block 80
  metadata at    65
  copy of it at  16367
  features       0x0 incompatible, 0x0 read-only, 0x0 log
  name hash      1 (SipHash-2-4)
```

The first three lines are the three places of the header.  The far copy is at a
place that the header names.  If neither of the first two places is good, it is
looked for in the last whole 64 KiB.  `far copy  none` means that there is no
place for it.

The near copy can lead to metadata that is damaged or of another file system,
for example one that an older file system has left.  If it is the one that
counts so far, and the last whole 64 KiB has a good header with good metadata
of its own, that one is shown and used as the far copy.

A line says what is wrong with its place, for example `wrong checksum`,
`not a header of version 5` or `of an upgrade that has not finished`.  A good
one shows its generation, and can add:

| Text | Meaning |
|------|---------|
| `used` | The fields below are from this one.  It is the header at byte 131072, or a copy that is one generation newer.  Without a good header, it is one of the copies. |
| `used, of a change that was interrupted` | A copy with a higher generation than the good header is used. |
| `from before the last change` | Its generation is one lower than that of the one used. |
| `contradicts the one that is used` | It differs in a way that an interrupted change does not leave.  See [`fsck_advfs`](fsck_advfs.md#the-header-and-its-copies). |
| `its metadata: <what>` | The first block of the metadata that it leads to is damaged or cannot be read.  `its metadata (copy)` says the same of the copy of that block. |

A damaged header that still has the magic number of version 5 and is of the same
file system as the one used also shows `it says generation <n>`.  It adds `,
newer than the one that is used` if that is so.  This number comes from a damaged
block and can be wrong.

`of another file system` stands for a good header that does not belong to the
one used.  `log` says `on volume 1` if the volume has no log of its own.
`blocks` says `more than the device has` if the device is too small.

The exit status is 1 if

- there is no good header,
- a place is damaged, or is not equal to the one that is used,
- the metadata behind a good header is damaged or cannot be read,
- or the volume has more blocks than the device.

Else it is 0.

### block

Block numbers are in the block size of the volume.  `as <type>` is not known.

```
$ advfsdb v.img block 65
Block 65 (byte offset 0x41000) of volume 1: metadata
  kind           cells
  address        0x10000000000041 (volume 1, block 65)
  fileset        0
  file           256
  reuse          0
  position       1
  log segment    0
  0000  41 56 35 43 70 BF FC DC  4D 99 D7 A9 6C 26 47 95  |AV5Cp...M...l&G.|
...
```

The first line says what the block is.  For a block of metadata, also a damaged
one, the fields that it has of itself follow.  Then come its bytes.  A block that is not metadata is shown as
`not a block of metadata`, without fields, and the exit status is 0.  A damaged
one shows what is wrong in the first line, and the exit status is 1.  So is it
for a block behind the end of the volume, or one that cannot be read.

### log

`log` shows [the log](advfs-replay.md#volumes-of-version-5) and changes nothing.
It takes no arguments, so there is no `log replay`.  The log is on volume 1.

```
$ advfsdb one.img log
log: 254 pages of 4096 bytes from byte 1052672 on
anchor A: generation 4, epoch 3, tail is segment 1 at page 252, durable up to 2
anchor B: the same
  segment 1: page 252, 1 pages, 0 records, transactions 0 to 0, durable up to 0
  segment 2: page 253, 2 pages, 1 records, transactions 1 to 5, durable up to 1
  segment 3: page 1, 1 pages, 1 records, transactions 6 to 6, durable up to 2
  volume 1 block 600: segments 2 to 3, ok
log: 3 segments in use, 1 blocks to write
```

The exit status is 1 if the log is damaged or cannot be read, or if volume 1 is
not given.

`log` also says [whether the blocks are in place](advfs-replay.md#the-output),
and if the log cannot be replayed to the disk, why.  This does not change the
exit status.  If the log changes blocks of another volume, give that one with
`-V`, or the reason is `it changes a volume that is not given`.

### verify, volumes and fileset

These and the file commands below see the file system with the log replayed in
memory.  The log is on volume 1, so volume 1 has to be given.

`verify` checks everything.  It ends with `verify: OK`, with
`verify: FAILED (<n> error(s))` or with `verify: INCOMPLETE, <reason>`, if not
all could be checked.  It exits with 0 only for `OK`.  Leaks alone are still
`OK`.

A damaged header at byte 131072, for which a copy was used, is an error.  So are
places of the header that contradict each other: `[ERR]  <volume>: the header
and its copies contradict each other`.  Places that are not equal otherwise, also
after an interrupted change, are named with `[OLD]  <volume>: the copies of the
header are not equal to it`, which is not an error.  A wrong [index of a
folder](fsck_advfs.md#indexes-of-large-folders) is an error.  One that is not
kept up any more is not.

`verify` prints the same [lines about volumes that are being added or
removed](fsck_advfs.md#volumes-that-are-added-or-removed) as `fsck_advfs`.
`volumes` says `being added` or `being removed` for such a volume.
The [unknown marks](fsck_advfs.md#what-is-done) in a header make `verify` end
with `INCOMPLETE`.

A volume has a copy of the metadata block with its fixed cells.  If one of the
two is damaged, all commands read from the good one.  `verify` still counts it
as an error.  [`fsck_advfs -p`](fsck_advfs.md#format-version-5) writes both
again.  If the line ends with `from an earlier time`, only `fsck_advfs -y` does.

```
$ advfsdb f.img verify
3 files, 2 folders, 1 other, 615 of 65536 blocks in use, 0 leaks
verify: OK
```

The image of this and the next examples has 256 MiB.  It was made by `mkfs_advfs
-x v5`, and the files were added as `tests/unit/test_mkfs5.c` does it.

```
$ advfsdb f.img volumes
Filesystem "", 1 volume(s)
  volume 1: in use, member 1, 65536 blocks
Volume 1: f.img, 65536 blocks of 4096 bytes
  cell file             3 blocks, 64-66
  bitmap                3 blocks, 74-76
  free              64921 blocks in 3 areas, the longest has 32742
  summary               2 blocks, 72-72, hole, 73-73
  held back          3276 blocks

$ advfsdb f.img fileset
Fileset 1 "default"
  files        6
  blocks       10
  numbers      248
```

For `cell file`, `bitmap` and `summary` the number is how many blocks the file
has, without holes.  The ranges behind it are blocks of the volume.
`held back` is what is reserved for metadata.  `numbers` is how many file
numbers the file directory has room for.

A damaged block of the directory of filesets, or a whole piece of it on a volume
that is not given, gives one message, `directory of filesets: <why>`.
`fileset` still shows the other filesets and exits with 1.  `-f <name>` looks
on behind it, and the message alone does not change the exit status.  Without
`-f`, the [file commands](#files-on-version-5) stop if the first fileset cannot
be read.

### metadump on version 5

The command and its arguments are those of [version 4](#the-images).  Give one
image for each volume: first the one for the volume in front of `metadump`, then
those for the `-V` volumes in their order.  Volume 1 has the log and must be
given.  An image must not exist.  After an error that stops the run, no image of
it is left.  An image has the size of the volume, is sparse and has mode 0600.

```
$ advfsdb f.img metadump f.meta
f.meta: volume 1, 18 of 65536 blocks
Names are scrambled, but their lengths, dots, sizes, times and owners are as they were.

$ fsck_advfs -n f.meta
3 files, 2 folders, 1 other, 615 of 65536 blocks in use
CLEAN
```

The image has the headers and the blocks of metadata that the check finds.  The
rest is zeros, so the data of files is not in it.

Without `-n`:

- The log is replayed first, and the image has an empty log.
- Names of files, extended attributes, filesets and the file system get other
  characters.  Lengths and dots stay.  `lost+found` and the prefixes such as
  `user.` stay.
- The values of extended attributes and ACLs, the targets of symbolic links and
  the contents of tiny files are not in the image.  Only their lengths are.
- Sizes, times, owners and block numbers are as they were.
- Spare fields and the unused parts of blocks of metadata are zeros.
- Bits of the bitmap behind the end of the volume are set.
- A block or cell that does not look like metadata is left out.
- A damaged copy of the header is left out.
- [Indexes of folders](fsck_advfs.md#indexes-of-large-folders) are written for
  the new names, because the hashes could tell the old ones.  The blocks of an
  index that is wrong, or has a kind of hash that `advfsdb` does not know, are
  left out.

`fsck_advfs` says about the same of the images as of the volumes, but not for
what is left out.

With `-n` names, the contents of tiny files, extended attributes and targets of
links are in the image, as they are on the volume, with the log.  A block of
metadata with a right checksum is copied whole.  Only these are copied:

- blocks of metadata with a right checksum,
- the blocks of a value of an attribute, if the value has a right checksum.
  What follows the value in its last block is zeros.
- pages and anchors of the log with a right checksum,
- the 512 bytes of each place of the header that has the magic number, also of a
  damaged one.

A target of a symbolic link that is in blocks of its own is never copied.  No
program writes a target in this way.

A block that only the log has is not copied, and this is no error.  Other damaged
blocks, values and targets, and places of the header without the magic number,
are left out.  So `fsck_advfs` can say something else of the image than of the
volume at these places.  Use `-n` for a damaged volume, if its owner agrees to
share all this.

In both cases `metadump` says `<n> blocks or cells do not look like metadata, and
are left out.` if it counts something that it left out.  With `-n`, blocks and
places of the header that are all zeros are not counted.  The log anchors are at
the start of the first and of the last unit of the log.  Such a place that is
neither all zeros nor a valid anchor is counted.  Other pages of the log are not
counted, because `mkfs_advfs` does not clear them.

The exit status is 1 if a volume is missing, something cannot be read, the check
finds errors or something is counted as left out.  Blocks of metadata can then be
missing in the images, but the images are written.  Errors that
[`fsck_advfs`](fsck_advfs.md#format-version-5) can repair do not count as errors
of the check here.  So the exit status can be 0 for a volume with wrong entries
in a block of metadata that has a right checksum.  A damaged block that is left
out and counted makes it 1.

### Files on version 5

A file is a path from the root folder, or `#<number>`.  Symbolic links are not
followed.  `-f` chooses the fileset.

```
$ advfsdb f.img ls -l
  tag=2       d0755     3     0:0             4096  .
  tag=2       d0755     3     0:0             4096  ..
  tag=16      -0644     1     0:0            20380  tree
  tag=17      -0644     2     0:0                5  tiny
  tag=18      l0644     1     0:0                6  link
  tag=19      d0644     2     0:0             4096  folder
  tag=20      -0644     1     0:0                0  attr

$ advfsdb f.img stat /tiny
File 17, reuse 5, 1 cells, the first is 0x10000000000103
Attributes: file
  mode=0100644 uid=0 gid=0 project=0 nlink=2 size=5 blks=0 parent=2
  atime  0.000000 (1970-01-01 00:00:00 UTC)
  mtime  0.000000 (1970-01-01 00:00:00 UTC)
  ctime  0.000000 (1970-01-01 00:00:00 UTC)
Extended attributes:
  user.test = "short"
Contents: in the cells

$ advfsdb f.img tag /attr
File 20, reuse 5
Cell 0: volume 1 block 2 cell 6, 400 bytes of records
  record 1 (file), version 1, 168 bytes
  record 5 (attribute), version 1, 232 bytes
Cell 1: volume 1 block 2 cell 7, 320 bytes of records
  record 6 (more of an attribute), version 1, 316 bytes
```

The contents of a small file can be in its cells.  For another file `stat` ends
with its extent map:

```
Extent map: 5 blocks, 5 pieces, 3 blocks of a tree
  blocks 0-0: volume 1 blocks 32771-32771
  blocks 1-1: hole
  blocks 2-2: volume 1 blocks 32772-32772
  blocks 3-3: hole
  blocks 4-4: volume 1 blocks 32773-32773
```

For a folder with an [index](fsck_advfs.md#indexes-of-large-folders), `stat`
also prints a line like `Index: 601 names, 2 levels, 5 blocks`.  It ends with
`, not kept up any more` if that is so.  `tag` names the record of the index
`index of a folder`.

`stat` also shows the target of a symbolic link.  `cat` writes the contents to
standard output.

What is damaged is named, the rest is shown, and the exit status is 1.  A
damaged attribute has `[ERR]`.  `cat` writes zeros for blocks that cannot be
read, and says how many.  `ls -l` marks a name whose number belongs to another
file now with `STALE`.  If the log is damaged, these commands, and `volumes` and
`fileset`, say `The log is damaged: the blocks are shown as they are on the
disk`, and exit with 1.

## Changing a volume

Work on a copy.

`repair` sets one of `mode`, `uid`, `gid`, `rdev`, `nlink`, `flags`, `parent`,
`size`, `atime`, `mtime` or `ctime`.  A value is decimal, octal with a leading
`0`, or hex with a leading `0x`.  A `mode` of up to 07777 changes the permissions and keeps the file type.  A
larger value sets the whole mode.

`repair tag <n> parent <tag>` sets the tag of the directory in the attributes.
It does not change any name, or the sequence number that is stored with the
tag.

`repair` refuses a volume whose journal needs replay, because a replay would
overwrite the change.  Like `log replay`, it writes nothing, and exits with 1,
if a volume given with `-V` is not of the same domain or has a damaged
superblock.

```
$ advfsdb x.img repair tag 3 mode 0600
advfsdb: this needs --rw

$ advfsdb --rw x.img repair tag 3 nlink 5
tag 3: nlink was 1 (01), is now 5 (05)

$ advfsdb --rw k.img repair tag 4 flags 2
tag 4: flags was 0 (00), is now 2 (02)
```

Extended attributes cannot be changed with `repair`.

`poke` writes any bytes into a block.  It checks neither the content nor the
journal.  It prints the old bytes.

```
$ advfsdb --rw x.img poke 3248 633 01
block 3248 offset 633 was 00
```

## Exit codes

| Code | Meaning |
|------|---------|
| 0 | Done. |
| 1 | Something is wrong with the volume or was not found, or the command failed. |
| 2 | Wrong usage, a write command without `--rw`, a volume that cannot be opened, or something that is [not known on version 5](#volumes-of-version-5). |

`verify` exits with 0 if there are only leaks.

## Limits

- One command for each run.  There is no interactive mode.
- A device that is mounted can be read but not written.
- `--rw` is refused while another program is changing the volume:
  `<volume>: another program is changing it`.
- Domains with more than two volumes have not been tested.
