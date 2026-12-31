# advfsdb: look into an AdvFS domain

**Audience:** developers who debug volumes, and users with a damaged one.
**Source:** [`tools/advfsdb/main.c`](../../tools/advfsdb/main.c).

---

## Synopsis

```
advfsdb [-r] [-V volume]... [-v index] [--rw] <volume> <command> [args]
```

`advfsdb` runs one command and exits.  It shows what is on the volumes of a
domain, down to single records.  Without `--rw` nothing is written.

Of a volume made by Tru64 UNIX, `advfsdb` can only
[copy the metadata](#volumes-made-by-tru64-unix).  `metadump` is the only
command for such a volume.

## Options

Options come before the volume.

| Option | Meaning |
|--------|---------|
| `-r` | Replay the journal in memory first, as a mount would.  Without it, the commands show the disk as it is.  Not together with `--rw`. |
| `-V volume` | Another volume of the domain.  Can be given several times. |
| `-v index` | The volume that block numbers are on.  Default: 1. |
| `--rw` | Allow commands that write. |

A file is named by its path or by `#<tag>`.  Block numbers count blocks of
8 KiB.  Numbers are decimal, or hex with `0x`.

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
| `metadump [-n [-l]] <image>...` | [Copy the metadata](#a-copy-of-the-metadata) into images that can be sent to others. |
| `salvage <dir>` | Copy all files to a new or empty directory, as [`fsck_advfs -S`](fsck_advfs.md#copying-files-out) does. |
| `repair tag <n> <field> <value>` | Set one attribute of a file.  Needs `--rw`. |
| `poke <n> <offset> <hex>` | Write bytes into a block.  Needs `--rw`. |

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
something is wrong with the volume.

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
`-n` or `-l` was used.

### Volumes made by Tru64 UNIX

`metadump` also takes volumes of the on-disk versions 2, 3 and 4 of Tru64 UNIX.
It is the only command of `advfsdb` that does.  The other commands, and
`metadump` with `--rw`, refuse such a volume and exit with 2.  `-r` is refused
with `only Tru64 UNIX can replay the log of this volume`, also with exit status
2.  The volumes are only read.

```
$ advfsdb old.img metadump old.meta
old.meta: volume 1, 525 of 8192 pages
Names are scrambled, but their lengths, dots, sizes, times and owners are as they were.

$ fsck_advfs -S saved old.meta
Fileset 1, to ERKBD:
Set-id bits or capabilities of 1 files were left out.
10 files copied, 0 problems
```

Give all volumes of the domain, with `-V` for those after the first one.  What
is said under [The images](#the-images) holds, too.  `525 of 8192 pages` counts
pages of 8 KB.  Block numbers in messages count blocks of 512 bytes.

`fsck_advfs -S` reads the images.  It gives the same tree as for the volumes,
but the files have only zeros.  Without `-n` the names are scrambled.  Without
`-l` the image has an empty log.  Then the tree lacks the changes that were only
in the log.  If the domain was not unmounted, `-S` also says `The log has no
record, and the domain was not unmounted.` and exits with 4.

An image has:

- the magic number of the superblock, and nothing else of the first 16 KB,
- the RBMT, the BMT, the storage bitmap and the tag directories,
- the directories and the targets of symbolic links,
- the headers of the frag groups.

Without `-l` it has nothing of regular files, frags or free space.  Pages that
a tag directory or a directory has set aside but never used are not copied
either.

A long link target is copied only if it fills one page as described
[above](#what-is-in-an-image), with mode 0777.  A target in a frag is not
copied.  Both count as pages that are left out, and the exit status is 1.
Other pages that do not look like what they should be are left out too.  The
message is `<n> pages of metadata do not look like that, and are left out.`
The storage bitmap is treated as [above](#a-damaged-volume).

Without `-n`:

- Names are scrambled as [above](#names), also the names of filesets and those
  in property lists.  Values are zeros.
- The indexes of directories (version 4) are zeros, because they have hashes of
  names.  HP's `fixfdmn` reports the indexes of such an image.

With `-n`, names and indexes are as they are on the volume.  Pages of metadata
are copied whole, so unused parts of them, such as deleted names, are copied
too.  The exceptions are the headers of the frag groups and the index pages,
where the unused parts are zeros.

The image has an empty log, also with `-n`.  Tru64 writes the data of files
that have atomic write data logging (`chfile -L on`) into the log, so a copied
log can have contents of files.

`-l` copies the log as it is.  Use it for a problem in the log or in its
replay.  Such an image can have contents of files.  Send it only to people who
may see them.  `metadump` then prints first:

```
WARNING: the log is copied, too.  It can have contents of files.
```

`-l` needs `-n`.  Without it `metadump` says `-l only works with -n: the log has
names`.  On a volume that is not of Tru64 UNIX it says `-l is only for volumes
made by Tru64 UNIX`.  Both exit with 1.

`metadump` does not apply the log.  It copies what is on the disk.  It reads
the log to see if the disk lacks changes.  If so, it says how many pages and
exits with 1, also with `-l`:

```
The last changes of <n> pages are only in the log.
```

It also exits with 1 if the log cannot be used, with the messages of
[`fsck_advfs -S`](fsck_advfs.md#volumes-of-tru64-unix).  The image lacks what
is only in the log, unless `-l` is used.

Frag groups of the versions before 3 lose their lists of free frags, because
these are in the frags.

Problems that are found while the domain is read are printed first, with the
same messages as [`fsck_advfs -S`](fsck_advfs.md#volumes-of-tru64-unix).  The
exit status is then 1, and the images are still written.  For example:

```
The domain has 2 volumes, but only 1 were given.
```

If no fileset can be found in the domain, `metadump` says `there is no fileset
in the domain`, writes no image and exits with 1.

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
| 2 | Wrong usage, a write command without `--rw`, or a volume that cannot be opened. |

`verify` exits with 0 if there are only leaks.

## Limits

- One command for each run.  There is no interactive mode.
- A device that is mounted can be read but not written.
- `--rw` is refused while another program is changing the volume:
  `<volume>: another program is changing it`.
- Domains with more than two volumes have not been tested.
