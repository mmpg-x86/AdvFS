# AdvFS userspace tools

**Audience:** users of AdvFS volumes and developers of the port.
**Scope:** which tool to use, how to approach a damaged volume, and how the
tools are tested.

---

## Which tool

| Task | Tool | Page |
|------|------|------|
| Make a new volume | `mkfs_advfs` | [mkfs_advfs.md](mkfs_advfs.md) |
| Make a new volume in the layout of Tru64 UNIX | `mkfs_advfs -T` | [mkfs_advfs.md](mkfs_advfs.md#volumes-in-the-layout-of-tru64-unix) |
| Check and repair, copy files out | `fsck_advfs` | [fsck_advfs.md](fsck_advfs.md) |
| Check a volume made by Tru64 UNIX | `fsck_advfs -n` | [fsck_advfs.md](fsck_advfs.md#the-check) |
| Write the log of a Tru64 volume after a crash (make a copy first) | `fsck_advfs -p` | [fsck_advfs.md](fsck_advfs.md#writing-the-log--p-and--y) |
| Copy files off a volume made by Tru64 UNIX | `fsck_advfs -S` | [fsck_advfs.md](fsck_advfs.md#volumes-of-tru64-unix) |
| Look at what is on such a volume | `advfsdb` | [advfsdb.md](advfsdb.md#volumes-made-by-tru64-unix) |
| Copy the metadata of such a volume, to send it to others | `advfsdb metadump` | [advfsdb.md](advfsdb.md#copying-volumes-of-tru64-unix) |
| Move an old volume, also one of Tru64 UNIX, to a new one | `advfs-migrate` | [advfs-migrate.md](advfs-migrate.md) |
| Look at what is on disk, change single fields | `advfsdb` | [advfsdb.md](advfsdb.md) |
| Look at the journal, replay it | `advfs-replay` | [advfs-replay.md](advfs-replay.md) |
| Copy files out of a `vdump` backup of Tru64 UNIX | `advfs-vrestore` | [advfs-vrestore.md](advfs-vrestore.md) |

Build all of them with `make all` in the top directory.  The programs are
then in `tools/<name>/`.

`tools/advfsimg-populate` is a helper for tests.  It puts a fixed set of
files and directories on a new volume.  It refuses a volume that has files,
errors, leaks or a journal to replay:

```
$ tools/mkfs/mkfs_advfs -s 64m x.img
$ tools/advfsimg-populate/advfsimg-populate x.img
```

Most examples in these pages use such a volume.

## Words used here

- A **domain** is one or more volumes.  A volume is a block device or an
  image file.
- A **block** is 8 KiB (8192 bytes).  All block numbers that the tools take
  and print count blocks of this size from the start of a volume.
- A **tag** is the number of a file.  The root directory is tag 2.
- **Extended attributes** of a file are stored in its property list.  POSIX
  ACLs that the Linux module sets are the attributes `system.posix_acl_access`
  and `system.posix_acl_default`.
- The **journal** holds the last metadata changes.  After a crash it has to
  be **replayed**.  Mounting does that.  So do the tools.

## A damaged volume

1. Unmount it.  Make a copy of the whole volume, and work on the copy:

   ```
   $ cp --sparse=always volume.img copy.img
   ```

   For a device, use `dd` to make an image of it.

2. Look.  This writes nothing:

   ```
   $ fsck_advfs -n copy.img
   ```

3. Copy the files out before any repair:

   ```
   $ fsck_advfs -S /some/empty/dir copy.img
   ```

   `advfsdb copy.img salvage <dir>` does the same.  Set-user-ID and
   set-group-ID bits and file capabilities are not restored, and of the extended
   attributes only `user.*` and the ACLs are.  See
   [Copying files out](fsck_advfs.md#copying-files-out).

4. Repair.  Start with `-p`, which makes only repairs that cannot lose
   anything:

   ```
   $ fsck_advfs -p copy.img
   ```

   If it stops because more is needed, decide, and then use `-y`.  `-y` can
   remove damaged files, names and parts of files.  Some files can still be
   there although nothing leads to them.  `-p` does not free them, and `-y`
   gets them back.  See
   [A file that nothing leads to](fsck_advfs.md#a-file-that-nothing-leads-to).

5. Check again with `fsck_advfs -n`.

`-p` can write the replayed journal to the volume even when it then repairs
nothing else.  See
[When the volume is written](fsck_advfs.md#when-the-volume-is-written).  This
is one more reason for the copy.

## Format version 5

Format version 5 has its own magic number in the superblock.  The tools cannot
read it, and nothing makes volumes of version 5 yet.

`fsck_advfs`, in every mode, and `advfs-replay` and `advfsdb`, with every
command, refuse a volume of version 5 or newer and change nothing.
`fsck_advfs` exits with 8, the others with 1.  The superblock has a magic
number at its start, and a second old one further on.  A volume is refused if

- the first magic number is that of version 5,
- or it is the old one, the version is above 4 and the checksum is right,
- or it is neither of the two and block 24 has a copy of a superblock of
  version 5.  The second magic number does not matter here.

In the first two cases the message is
`<volume>: this volume has version 5 of the format, or a newer one, which these
tools do not know; nothing was changed`.  In the last one it is
`<volume>: the superblock is damaged, and there is a copy of one of version 5:
the volume has version 5 of the format, which these tools do not know, or
version 4 and its change to version 5 was interrupted; nothing was changed`.

A change to version 5 writes that copy first.  If it is interrupted before the
new superblock is written, the volume is still one of version 4 and is
accepted.

[`mkfs_advfs`](mkfs_advfs.md#what-happens-to-old-data) replaces such a volume
only with `-F` or after a yes.  `advfsimg-populate` refuses it with the same
message as the others.

Limit: if a change to version 5 was interrupted, and the first magic number of
the old superblock is damaged later, the volume is refused, although it is still
one of version 4.

## Limits

- Domains with several volumes are supported: give all volumes to the tool.
  `fsck_advfs` takes them as arguments.  `advfsdb` and `advfs-replay` take the
  others with `-V`.  This has been tested with domains of two volumes that the
  Linux module made, not with more.
- `mkfs_advfs` makes single volumes only.
- Only one program at a time can change an image or a device through
  `mkfs_advfs`, `fsck_advfs -p` or `-y`, `advfsdb --rw`, `advfs-replay replay`
  or `advfsimg-populate`.  Others are told `another program is changing it`.  On
  a file system without locks nothing is checked.
- Extended attributes are only read if the mcells that hold them are on BMT
  pages of version 4.  For version 3 the tools only say that there are some.
  This does not hold for volumes of Tru64 UNIX.
- The `Makefile.netbsd` builds have not been run.
- Block devices have only been tested in VMs, as virtio disks.
- Volumes made by Tru64 UNIX (on-disk versions 2 to 4) can only be read, by
  `fsck_advfs -n`, to check them, by `fsck_advfs -S` and `advfs-migrate`, to
  copy their files out, and by `advfsdb`, to look at them, to copy their files
  or their metadata.  Besides these,
  [`advfs-replay`](advfs-replay.md#volumes-made-by-tru64-unix) shows their log,
  and `fsck_advfs -p` and `-y`
  [write it to the volume](fsck_advfs.md#writing-the-log--p-and--y).  They
  also make [safe repairs](fsck_advfs.md#safe-repairs).  Other damage is not
  repaired yet.  `advfsdb` refuses `log`, `export`, `frag`, `repair`,
  `poke` and `--rw` for them.  The other tools and modes refuse them.  Support is
  limited to
  [what was tested](../50_validation/tru64_images.md#what-was-tested), and no
  Tru64 system was available.
- A mounted device is noticed through `O_EXCL`, and an image on a loop
  device through `/sys/block`.  Both rely on Linux.  Elsewhere images are not
  checked.  Unmount first.

## Testing the tools

### Unit tests

```
$ make test
```

`make test` checks that the headers compile on their own, builds the tools,
and runs the tests in `tests/unit/`.  No VM is needed.

`test_layout`, `test_corrupt` and `test_fsck` use images in `tests/images/`,
which are made anew for each run.  `test_fsck` checks the exit status of
`fsck_advfs` and what `-S` copies.  See
[tests/images/README.md](../../tests/images/README.md).

### Volumes in the Tru64 layout

```
$ make tru64
$ make tru64 SEED=5 RUNS=1
```

This needs `python3`.  It makes 32 domains in the on-disk layout of Tru64
UNIX in `tests/tru64-image/images/`, and compares what `fsck_advfs -S` copies
out of them with their listings.  It also checks that `-p` and `-y` refuse
such a volume, and that `-S` does not change it.  `test-check.py` checks that
`-n` finds the images clean, apart from leaks in the quotas of those that were
not unmounted, and that it names the damage that the test makes.  Then it damages the
single-volume images at random and runs `-S` again.  `fsck_advfs` is built
with the address and undefined behaviour sanitizers for this.  Then
`test-migrate.py` does the like with `advfs-migrate`.  `SEED` is the
seed of the first run with damage (default 1) and `RUNS` their number (default
200).  See [NOTES.md](../../tests/tru64-image/NOTES.md).

It also compares new volumes of `mkfs_advfs -T` with those that the generator
of these images makes.

```
$ make tru64-judge
```

This gives the same volumes to HP's own `fixfdmn -n`, built for Linux.  The
first run loads HP's source, 2 MB, from SourceForge.  See
[tests/hp-tools/README.md](../../tests/hp-tools/README.md).

### Random damage

```
$ make fuzz
$ make fuzz SEED=5 RUNS=1
$ make fuzz IMAGE=/absolute/path/to/volume.img RUNS=100
$ make fuzz IMAGE="/absolute/path/to/vol1.img /absolute/path/to/vol2.img"
```

`make fuzz` uses three volumes: a new one of 64 MiB, and two of
[tests/old-volumes](../../tests/old-volumes/README.md) that the kernel module
wrote, one of them with two devices.  `tests/fuzz/fuzz_fsck` is built with the
address and undefined behaviour sanitizers.  It has two parts.

**Random damage**, on all three volumes.  Each run damages a few places of the
metadata in memory, repairs them, and checks again.

**References**, on the two volumes of the kernel module.  Every reference
between mcells is damaged in turn, and each time the safe repairs and then all
repairs are run.  `JOBS` processes share the files.

It fails if

- a repair that says it is complete leaves something behind,
- the journal is not clean after a repair,
- repairs do not come to an end, or the checker crashes,
- a wrong reference changes a file and no repair reports it,
- with one wrong reference, all repairs give up, or end well and a file is not
  what it was.  Extended attributes that they give up after a report are
  allowed.

Some damage has no repair.  It also fails if this is too frequent.  Each limit
is 3 plus a part of the number of runs:

| Runs | Limit |
|------|-------|
| random, with errors left | 3 + 10 % |
| random, which left only parts of files that have a name, but no start | 3 + 8 %, and 3 + 25 % with more than one volume |
| random, which did not repair an extent map, as pages of a file would be missing | 3 + 8 % |
| random, beyond repair | 3 + 8 % |
| random, in which all repairs lost files that the damage did not touch | 3 + 1 % |
| wrong references that all repairs did not put right | 3 + 3 % |

Runs that leave only such parts, or an extent map that was not repaired, are
counted on their own, not with those that have errors left.  See
[A file without its start](fsck_advfs.md#a-file-without-its-start).

`make fuzz` also fails if a volume is not clean at the start, or if no run
could be checked.

| Variable | Meaning | Default |
|----------|---------|---------|
| `SEED` | seed of the first run with random damage | 1 |
| `RUNS` | number of runs with random damage, for each volume | 1000 |
| `JOBS` | number of processes for the references | the number of CPUs |
| `STEP` | process `N` takes the files `N`, `N` + `STEP`, and so on | `JOBS`, so that all files are taken |
| `IMAGE` | all volumes of a clean domain to start from, in place of the three; they are not changed | not set |

Both parts run on `IMAGE`.  It needs files with more than two mcells of
extents, and files with extended attributes in more than one mcell.  Without
them the second part fails.  A volume that `advfsimg-populate` filled has
neither.  Relative paths in `IMAGE` are taken from `tests/fuzz/`.

With `RUNS=1` the messages of the checker are printed.  The random part ends
with lines like these:

```
20 runs: 19 repaired (1 in more than one round), 1 with errors left, 0 beyond repair, 0 FAILED
0 files with undamaged mcells were lost by all repairs
0 files had a damaged extent map that makes sense, and lost blocks by the safe repairs
```

Each process of the second part prints:

```
165 files, 3 with a long extent map, 1 with attributes in other mcells
520 wrong references: 0 lost something without a word, 6 were not put right by all repairs, 330 made them give up extended attributes
```

### Comparison with an older fsck

```
$ make -C tests/fuzz compare OLD_FSCK=/absolute/path/to/older/fsck_advfs
```

A new `fsck_advfs` must not lose a file that an older one keeps.
`tests/fuzz/compare.py` lets `tests/fuzz/damage` damage a volume.  Then the
older and the current `fsck_advfs` each repair a copy of it, once with `-p`
and once with `-y`.  Both run `-y` twice on their copy, and after that `-p`.

There are nine kinds of damage.  With `dir` and `any`, another file mostly
gets the blocks of one file, and the tag of that file is damaged.  `dir` also
damages one directory and its parent.  `any` also damages other files, and
sometimes the root.  `map` mixes up two extent maps: one to three mcells get
the tag of the other file, or a reference leads to an mcell of the other one.
`tags` damages sectors of the tag directory, often one of the BMT too, and often
does more damage.  `first` takes a file with more than one mcell in its extent
map and mostly gives its first mcell the tag of another file, or one that no
file has.  Mostly the file's own tag slot is cleared too, and sometimes another
of its mcells gets a wrong tag.  `strange` also takes a file with more than one
mcell in its extent map.  Mostly some of its mcells, often the first one, get
the tags of other files, or tags that no file has, and mostly the file's own tag
slot is damaged.  In half of the volumes one or two of its mcells also lead to
the wrong next mcell, of another file or of the same one.  `parts` damages one
or two files with at least 3 mcells: mostly the tag slot and the tag in the
first mcell, and then 1 to 3 other things, such as the tag, page numbers or
next mcell of an mcell, or the size.  `number` takes a file with at least 3
mcells and gives the first of them all the same wrong tag number, mostly that
of another file, but not all the same sequence number.  Mostly the file's own
tag slot is damaged too.  In some volumes one of these mcells in the middle
also has no extents, or begins with the last page of the one in front of
it.  `word` changes only one word of 4 bytes: mostly in an mcell that is in
use, else in the first page of a directory.

For `dir`, `any`, `tags` and `word` the volumes are 60 small new ones, to which
`damage build` adds files and directories, and volumes of
[tests/old-volumes](../../tests/old-volumes/README.md).  For `map` they are 40
new ones from `damage long`, with two or three files whose extent maps have 3
to 6 mcells.  For `first`, `strange`, `parts` and `number` about 70 % are
volumes of `tests/old-volumes` with two devices, where the module writes first
mcells without extents, and the rest are those of `damage long`.

It fails if the current `fsck_advfs` loses a file that the older one keeps, or
ends with a status other than 0, 1, 4 or 8.  A file under another tag is not
lost, one with another size or other contents is.  A file that is again what it
was before the damage is not lost either, even if the older one made something
else of it.  A directory counts if it was one before the damage and is not one
afterwards, and if no other directory has its names.  A `-p` that the current
one refuses, with status 4 and nothing written, is no loss, as `-y` is still
possible.  With `tags`, what is left of a damaged file is not lost, nor is a
second file made from a copy of an mcell.  With `first` and `parts`, a file of
the older one counts only if it is as it was before the damage.  So a file with
only the first pages of one that the current one has whole is not lost.

With `strange`, `word` and `number` the files are also compared page by
page.  The current `fsck_advfs` copies out all files with `-S`: once from the
volume before the damage, and once from each of the two repaired ones.  Only
the contents of the pages of 8 KiB count, not in which file or at which place
they are.  Zeros at the end of a page are ignored, and so are pages with only
zeros.  A page is `less` if a file had it before the damage and a file of the
older one still has it, but no file of the current one.  A page that the
current one names is not counted.  For this, `-n -v` is run on the volume that
it repaired, and the blocks of the lines with `are in blocks` are read.  A
repair that the current one refuses, with status 4 or 8 and nothing written, is
not compared.  Any page that is `less` makes the run fail.

For these three kinds, a file that is missing counts as lost only if some page
of the volume is `less`, of this file or of another one.  Directories count as
with the other kinds.

It also fails with these results:

- `NO MOUNT`: the current one ends with status 0 or 1, but the module would not
  take a superblock.
- `GAVE AWAY`: after `-y`, a page of a file from before the damage is still in
  an allocated block of the older one's volume, but in none of the current
  one's.  `damage blocks` lists the allocated blocks and those of files.
- `NO NAME`: with `parts`, the current one ends with status 0 or 1, but a name
  that the older one has kept no longer leads to its file.
- `AGAIN`: the second `-y` of the current one frees something, that of the
  older one does not.
- `STUCK`: the first `-y` ends with status 0 or 1, but `-p` after the second
  one, as at the next boot, does not end with 0.  It fails only if the older one
  does not have the same.

If the current one ends with status 4 and frees nothing, all blocks are still
there.  Then what a file lacks is counted as `left`, not as lost, and a page
that would be `less` as `not named`.  Neither makes the run fail.

Damage of the `map` kind can leave neither one with all of a file.  So with
`map` a file that the older `fsck_advfs` does not fully restore either is not
lost if all files of the current one have together at least as many of their
original pages.

With `tags` it also fails if the current `fsck_advfs` has `freed` something,
even if the older one does the same.  This is a file that had a name and that
the damage left complete, or an mcell of a file that has a name but no tag.  If
another file got the blocks, only files that still have a name count.  `old
freed` is the same for the older one, and is only information.

With `map` and `first`, `changed` counts the repairs that end with status 0 or 1
although a file is not what it was before the damage.  `changed before` is the
same for the older `fsck_advfs`.  It fails, with `CHANGED`, only if
the current one does this and the older one does not.

At the end there is a table of counts for each kind, with `-p` and `-y` apart.
`unmountable` is `NO MOUNT`, `nameless` is `NO NAME`, and `stuck` is `STUCK`.
`stuck before` is `STUCK` of the older one.  Some lines are only information:
`repaired later` for a second `-y` of the current one that changes the volume,
`more` for files that only the current one keeps, `names` for
names that are gone (not the `#<tag>` names), `refuses` for refused repairs
where the older one wrote, and `writes` where only the current one wrote.

`SEED` is the number of the first volume, 1 if not set.  `RUNS` is how many
numbers are taken, 1000 if not set.  Each is run with all nine kinds.
`JOBS` is the number of processes, by default the number of CPUs.

The script has `-k dir`, `any`, `map`, `tags`, `first`, `strange`, `parts`,
`number`, `word` or `all`, the default, and `-o file`, which writes a line for
each volume with a difference.  To repeat one volume, give its number, a count
of 1 and its kind, after `make compare` has built the programs:

```
$ cd tests/fuzz
$ ./compare.py -k dir -o diff.log /absolute/path/to/older/fsck_advfs \
    ../../tools/fsck/fsck_advfs 17 1
```

### Moving volumes

`tests/vm/migrate.sh` moves volumes to new ones in a VM.  See
[advfs-migrate.md](advfs-migrate.md#tests).

### A collection of volumes

```
$ make tru64
$ make -C tests/corpus check
```

It runs the tools on small volumes of all formats, also damaged ones, and checks
that they change nothing that they should not.  See
[tests/corpus/README.md](../../tests/corpus/README.md).

### The tools against the kernel module

```
$ tests/vm/tools-vs-kernel.sh <bzImage> <advfs.ko> [timeout_sec]
```

The script boots a VM with QEMU.  The kernel module fills one volume and
unmounts it, and crashes while it uses a second one.  Then the script checks
that:

- `advfsdb` shows the names and attributes that the kernel had, including
  extended attributes and ACLs,
- `fsck_advfs -S` copies out the same contents, keeps hard links and copies an
  extended attribute,
- `advfs-replay` leaves the crashed volume as a mount does,
- the kernel mounts what `advfs-replay` and `fsck_advfs -p` wrote.

If the module can add a volume, the script does the same with domains of two
volumes: one that was unmounted and one that crashed.  It adds the second
volume, balances the domain and writes files that are on both.  It checks
names, attributes and contents, that a missing second volume is noticed, the
journal replay, and the repair of extent maps that are spread over both
volumes.  The kernel then mounts the results and writes to them.  If the module
cannot add a volume, the script prints a `skip` line.

It needs no root.  The tools must be built.  It uses `qemu-system-x86_64`,
a static `busybox`, `python3` and `cpio`.  It sets extended attributes with
`setfattr` and `setfacl` if the host has them.  The checks of extended
attributes need `getfattr` too.  They are skipped if the volume ends up with no
attributes to compare.  It prints one line for each check and then
`PASS` or `FAIL`.  Images and logs stay in `$ADVFS_LOG_DIR`.  The default is a
new directory below `$ADVFS_DATA_DIR/results/tools/`, and `ADVFS_DATA_DIR` is
`/data-srv/advfs-dev` if it is not set.
