# AdvFS userspace tools

**Audience:** users of AdvFS volumes and developers of the port.
**Scope:** which tool to use, how to approach a damaged volume, and how the
tools are tested.

---

## Which tool

| Task | Tool | Page |
|------|------|------|
| Make a new volume | `mkfs_advfs` | [mkfs_advfs.md](mkfs_advfs.md) |
| List, add and remove the volumes of a mounted filesystem | `advfs-volume` | [advfs-volume.md](advfs-volume.md) |
| Check and repair, copy files out | `fsck_advfs` | [fsck_advfs.md](fsck_advfs.md) |
| Copy files off a volume made by Tru64 UNIX | `fsck_advfs -S` | [fsck_advfs.md](fsck_advfs.md#volumes-of-tru64-unix) |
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

Format version 5 has its own magic number in the superblock, which it calls the
header.  The tools can show such a volume, list and read its files, check it and
replay its log.  They can repair only little in it.  Only `mkfs_advfs -x v5`
makes such volumes.  It is EXPERIMENTAL: the format can still change.  The
Linux module mounts them read-only.  It writes them only with the mount option
`experimental`, on Linux 6.17 or later.

| Tool | On a volume of version 5 |
|------|--------------------------|
| `mkfs_advfs -x v5` | [Makes one](mkfs_advfs.md#volumes-of-version-5). |
| `advfsdb` | [Shows and checks it](advfsdb.md#volumes-of-version-5).  It cannot write it, and not all commands are there yet. |
| `fsck_advfs` | [Checks it](fsck_advfs.md#format-version-5).  If there is no error, `-p` and `-y` replay the log, write the copies of the header and free leaks.  `-y` also writes a damaged header again.  `-S` [copies the files out](fsck_advfs.md#volumes-of-version-5). |
| `advfs-replay` | [Shows and replays the log](advfs-replay.md#volumes-of-version-5). |

Of the others, only `advfs-replay ... replay` and `fsck_advfs -p` and `-y`
write to such a volume.

### Which version a volume has

The superblock at byte 131072 has a magic number at its start, and a second old
one further on.  The first one and the checksum of the superblock decide:

- The first magic number is that of version 5: the volume has version 5.
- It is the old one and the checksum is right: the volume has version 4, or, if
  the version there is above 4, a newer one.  No copy of a header is looked at.

Else the tools look for a trace of version 5 in three places: at byte 196608
(block 24), where the near copy of the header is; at the place that this copy
names for the far copy, if the copy is good or has the mark of an unfinished
change; and in the last whole 64 KiB of the device.  The volume has version 5 if
there is

- a good header in one of these places,
- or a damaged one at byte 196608.

It is [in doubt](#a-volume-in-doubt) if there is no such header, but

- one of these places or the one at byte 131072 cannot be read,
- or one has a header with the mark of an unfinished change,
- or one of the two far places has a damaged header,
- or at byte 131072 or in one of these places only the magic number of a
  version 5 header is damaged.

It is also in doubt if there is such a header, but the first magic number is the
old one, with a wrong checksum.  Without any of these, the volume is taken as
one of version 4.  The second magic number does not count here.

Before a repair writes to a volume without a good superblock, the start of each
64 KiB of the device is read, to find a lost header of version 5.  That takes
hours on a very large device.  A place that cannot be read there is a doubt,
too, so the repair is refused.

The other tools refuse a volume of version 5 or newer, and change nothing.  The
message is `<volume>: this volume has version 5 of the format, or a newer one, which
these tools do not know; nothing was changed`.  If the first magic number is
neither of the two, it is `<volume>: the superblock is damaged, and there is a
copy of one of version 5: the volume has version 5 of the format, which these
tools do not know, or version 4 and its change to version 5 was interrupted;
nothing was changed`.

`advfsdb`, `advfs-replay` and `fsck_advfs` handle a volume of version 5 with
code of their own.  A newer version with the old magic number is refused with the first
message: `advfsdb` exits with 2, except for `header`, and `advfs-replay` with 1.

[`mkfs_advfs`](mkfs_advfs.md#what-happens-to-old-data) replaces a volume of
version 5 only with `-F` or after a yes.

### The search before a write

A volume with a damaged superblock can have copies of a header at other places,
for example after the device has grown.  So before such a volume is opened for
writing, and nothing above speaks for version 5, the tools look at the start of
every 64 KiB of the device.  They say `<volume>: the superblock is damaged:
looking for a header of version 5 on the whole volume, which can take long`.
The volume is in doubt if one of these places has a header of version 5, a
damaged one too, or cannot be read.  A good header that was made for another
place does not count, as a file can hold an image.

This concerns `fsck_advfs -p` and `-y`, `advfs-replay ... replay`,
`advfsdb --rw` and `advfsimg-populate`.  Reading does not search.

### A volume in doubt

A change to version 5 writes copies of the new header first, with a mark that
says it is not finished.  The mark is no proof that the volume still has version
4.  So a volume in doubt can be read, but nothing is written to it.

| Command | On a volume in doubt |
|---------|----------------------|
| `fsck_advfs -n` and `-S`, `advfs-migrate`, `advfsdb` without `--rw`, `advfs-replay` with `scan`, `dump`, `verify` or `replay --dry-run` | Read it as one of version 4, with a message. |
| `fsck_advfs -p` and `-y` | Refuse, exit status 8. |
| `advfs-replay ... replay` | Refuses, exit status 1. |
| `advfsdb --rw` | Refuses, exit status 2. |
| `advfsimg-populate` | Refuses. |

The message is `<volume>: the superblock is damaged, and there is a header of
version 5 or a place for one that cannot be read: the volume can have version 5
of the format, or version 4`.  It ends with `.  It is read as one of version 4,
and must not be repaired`, or with `; nothing was changed`.

`fsck_advfs` also prints what is known of the headers of version 5, with `-n`
and `-S`, too.  If a copy has the mark of an unfinished change, it names the way
back to version 4: `-R` with the undo file, or without it the 96 bytes that the
upgrade has printed.  If the upgrade had begun to clear version 4, it names
`--finish-upgrade` instead of the 96 bytes, which leads on to version 5.  See
[After a power cut](fsck_advfs.md#after-a-power-cut).

A header at byte 131072 that starts with the magic number of version 5 is not
this case, even if the rest of it is damaged: the volume has version 5.  If no
copy of the header is good either, as after a change that was cut off,
`fsck_advfs -n` does not read it as version 4.  It refuses, with exit status 8,
and prints the same help.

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
- Volumes made by Tru64 UNIX (on-disk versions 2 to 4, and 1 as an experiment)
  can only be read by `fsck_advfs -S` and `advfs-migrate`, to copy their files out.  The other
  tools and modes, `advfsdb <volume> salvage` too, refuse them.  Support is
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

`test_upgrade` and `test_upgrade_plan` test what forbids an upgrade to version 5
and the plan of the new metadata.  `test_upgrade_run` upgrades volumes and
simulates power cuts: each state that can be left has to be a good volume of
version 4 or of version 5.  `test_upgrade_back` goes back from the states that
an upgrade can leave, also with simulated power cuts, and checks that there is
no way back after other writes.  `test_upgrade_plan` and `test_upgrade_run`
also use volumes that the module has filled.  See
[tests/upgrade/README.md](../../tests/upgrade/README.md).

### Volumes in the Tru64 layout

```
$ make tru64
$ make tru64 SEED=5 RUNS=1
```

This needs `python3`.  It makes 26 domains in the on-disk layout of Tru64
UNIX in `tests/tru64-image/images/`, and compares what `fsck_advfs -S` copies
out of them with their listings.  It also checks that `-n`, `-p` and `-y`
refuse such a volume, and that `-S` does not change it.  Then it damages the
single-volume images at random and runs `-S` again.  `fsck_advfs` is built
with the address and undefined behaviour sanitizers for this.  Then
`test-migrate.py` does the like with `advfs-migrate`.  `SEED` is the
seed of the first run with damage (default 1) and `RUNS` their number (default
200).  See [NOTES.md](../../tests/tru64-image/NOTES.md).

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
| random, beyond repair | 3 + 8 % |
| random, in which all repairs lost files that the damage did not touch | 3 + 1 % |
| wrong references that all repairs did not put right | 3 + 3 % |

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

**Old formats** (`make -C tests/fuzz check-old`), on all volumes of
tests/old-volumes and some more with the layout of Tru64 UNIX, which needs
python3.  One piece of damage at a time goes into the metadata, in memory, or
two that belong together.  For example, one file gets the blocks of another
one, which loses its tag.  A repair must keep every file and folder that the
damage did not hurt, with its name, and nothing may write to a volume of Tru64
UNIX.  A repair must also not give the contents of a file to another one, and
not make a new device or a new file with a set-user-ID or set-group-ID bit.
After a full repair no block has two files.  For each volume `OLD_COUNT` pieces
or pairs of damage are used (300, in about 40 seconds), or 2000 with
`check-old-long`, in about five minutes, from number `OLD_FIRST` (0) of a fixed
list.

**Copies** (`make -C tests/fuzz check-copy`), of the same volumes with the same
damage, `COPY_COUNT` pieces (100).  `fsck_advfs -S` and `advfs-migrate` take
turns to copy the files to a new folder in `/dev/shm`, or in `ADVFS_FUZZ_TMP`.
The copy has to be the same as what can be read on the damaged volume, or the
program has to say which files are not, and why.  Each kind of loss needs its
own message, and the number of problems has to be right.  First in the list are
pages of the tag directory, the BMT and files that are damaged or that the
drive cannot read, and damaged maps of the BMT and of folders.  Nothing may be
made outside of the folder.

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

### Random histories

`tests/fuzz/hist5.c` tests `fsck_advfs -y` on volumes of version 5 with a
damaged log.  It is not part of `make test`.

```
$ make
$ make -C tests/fuzz histories
$ make -C tests/fuzz histories HISTS=1000 SEEDS="7 8" JOBS=2
```

| Variable | Meaning | Default |
|----------|---------|---------|
| `HISTS` | Runs in each process. | 200 |
| `SEEDS` | One process for each seed and each block size, 16 and 64 KiB. | `1 2 3 4 5 6` |
| `JOBS` | Processes at a time. | the number of processors |
| `FSCK` | The `fsck_advfs` to test.  Use another one to compare two versions with the same volumes. | `tools/fsck/fsck_advfs` |

A run makes a new volume, and makes, links, renames and deletes files in a few
commits of the log.  Each block is then in its place as one of these commits
left it, and a segment in the middle of the log is damaged.  So the blocks can
be from different times, as after a drive has lost writes.  Then `fsck_advfs -y`
runs.  A run fails if the exit status is not 0, 1 or 4, or if the status is 0 or
1 and `fsck_advfs -n` does not find the volume clean.  It also fails if a file
that still had a cell has another number, owner, mode or contents afterwards, if
a name of such a file is gone, or if the output does not have a name or number
that is gone.  A process stops after 5 failures.

Each process prints a line like `16 KiB, seed 1: <n> repaired, <n> given up, <n>
failed`, and a `FAIL:` line for each failed run. `make` returns an error if a
run has failed or if a process has repaired nothing. A run is given up if the
exit status is 4. That is not a failure. The number shows how much `-y` cannot
repair yet.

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
