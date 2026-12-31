# fsck_advfs: check and repair an AdvFS domain

**Audience:** users of AdvFS volumes and developers of the port.
**Source:** [`tools/fsck/main.c`](../../tools/fsck/main.c),
[`tools/fsck/v5.c`](../../tools/fsck/v5.c) and
[`lib/userspace/advfs5_check.c`](../../lib/userspace/advfs5_check.c) and
[`lib/userspace/advfs5_fix.c`](../../lib/userspace/advfs5_fix.c) (version 5),
[`lib/userspace/advfs5_salvage.c`](../../lib/userspace/advfs5_salvage.c)
(`-S` of version 5),
[`lib/userspace/advfs_check.c`](../../lib/userspace/advfs_check.c),
[`lib/userspace/advfs_salvage.c`](../../lib/userspace/advfs_salvage.c),
[`lib/userspace/advfs_t64.c`](../../lib/userspace/advfs_t64.c),
[`lib/userspace/advfs_upgrade.c`](../../lib/userspace/advfs_upgrade.c) and
[`lib/userspace/advfs_vfsquota.c`](../../lib/userspace/advfs_vfsquota.c)
(`--upgrade`),
[`lib/userspace/advfs_upgrade_run.c`](../../lib/userspace/advfs_upgrade_run.c),
[`lib/userspace/advfs_upgrade_end.c`](../../lib/userspace/advfs_upgrade_end.c),
[`lib/userspace/advfs_upgrade_back.c`](../../lib/userspace/advfs_upgrade_back.c),
[`lib/userspace/advfs_upgrade_restore.c`](../../lib/userspace/advfs_upgrade_restore.c)
and
[`lib/userspace/advfs_upgrade_undo.c`](../../lib/userspace/advfs_upgrade_undo.c)
(`-U`, `-R`, `--finish-upgrade`).

---

Read [A damaged volume](README.md#a-damaged-volume) before a repair.

## Synopsis

```
fsck_advfs [-n | -p | -y] [-v] [--strict] volume ...
fsck_advfs -S directory volume ...
fsck_advfs -n --upgrade [-l size] volume
fsck_advfs -U undo-file [-l size] volume
fsck_advfs -R undo-file volume
fsck_advfs [-n] --finish-upgrade volume
```

Give all volumes of the domain.  See [Several volumes](#several-volumes).

Of a volume made by Tru64 UNIX only the files can be copied out, with `-S`.
See [Volumes of Tru64 UNIX](#volumes-of-tru64-unix).

## Options

| Option | Meaning |
|--------|---------|
| `-n` | Check only.  Nothing is written.  This is the default. |
| `-p`, `-a` | Make the repairs that cannot lose anything. |
| `-y`, `--repair` | Make all repairs. |
| `-S dir` | [Copy all files](#copying-files-out) that can be read to `dir`.  The volume is not changed.  Not together with `-p` or `-y`.  `-v` and `--strict` have no effect. |
| `--upgrade` | [Tell whether the volume can be upgraded](#whether-a-volume-can-be-upgraded) to version 5.  Only together with `-n`.  Nothing is written. |
| `-U file` | [Upgrade the volume](#upgrading-a-volume-to-version-5) to version 5, and save in `file` what leads back.  `-U none` saves nothing. |
| `-R file` | [Go back](#going-back-to-version-4) to version 4 with the undo file of the upgrade. |
| `--finish-upgrade` | [Write the header again](#writing-the-header-again) that a power cut during an upgrade has damaged, and finish the upgrade.  With `-n`, only tell whether that can be done. |
| `-l size` | [Size of the log](#size-of-the-log) of version 5.  Only with `--upgrade` or `-U`. |
| `-v` | Print every message.  Without it, at most 20 messages of one kind are printed in a round. |
| `--strict` | Leaks make the volume not clean.  With `-p` and `-y`, these are the leaks that are left after the repairs. |
| `-f` | Accepted and ignored. |

One-letter options can be combined, as in `-fy` or `-nv`.  `-S`, `--repair`,
`--strict` and `--upgrade` are given on their own.  Two different ones of `-n`, `-p` and
`-y` are refused, together or apart.  `-p` and `-a` are the same.

`-R` takes exactly one volume, and `-U` works only on [a filesystem with one
volume](#what-it-needs).  They cannot be used with each other or with `-n`,
`-p`, `-y`, `-S`, `--strict` or `--upgrade`.

`--finish-upgrade` takes exactly one volume.  The only other option that goes
with it is `-n`.

## Format version 5

[Format version 5](README.md#format-version-5) is EXPERIMENTAL.  `fsck_advfs`
checks such a volume and frees leaks.  It can repair only these errors: a
damaged header, copies of the header that contradict each other, damaged fixed
cells that have a good copy, errors in the bitmap and the summary of the free space, wrong use in the quotas, a damaged log, and
[some errors in files and folders](#errors-in-files-and-folders).  Some damage
of these kinds [cannot be repaired](#what-is-done).  `-S` [copies its files
out](#volumes-of-version-5).  The rest of this page is about version 4, unless
it says otherwise.

`fsck_advfs` does this if the first volume that is given certainly [has version
5](README.md#which-version-a-volume-has) and has a header that can be used.
Give all volumes.

### What is done

The check is the one of [`advfsdb verify`](advfsdb.md#verify-volumes-and-fileset),
made on what the log says after a replay in memory.  The header and its copies
are looked at too.

| Line | Meaning |
|------|---------|
| `[ERR]` | An error. |
| `[LEAK]` | Blocks that are marked as used, but nothing uses them. |
| `[OLD]` | A copy of the header or a sum of the free space summary that is out of date, a change of the header that was interrupted, or an [index of a folder](#indexes-of-large-folders) that is not kept up any more.  It is not an error. |
| `[NOTE]` | [Spare fields](#spare-fields) that are not zero, or [too little memory](#memory) for the check.  It is not an error. |

A `[NOTE]` line does not change the exit status.

The cell file, the bitmap and the summary of a volume must be on that volume.
If one of them has blocks on another one, that is an error, for example `bitmap
of volume 2: it has blocks on volume 1`.  It is never repaired.

#### Spare fields

Spare fields of version 5 are written as zeros.  A newer program can use them,
and the module does not look at them.  `fsck_advfs` looks at those in the blocks
of metadata that it reads, in the headers and in the anchors of the log.  It
does not look at those in the pages and records of the log.

| Line, after `[NOTE]` | |
|----------------------|-|
| `volume <n>: spare fields of the header are not zero` | |
| `log: spare fields of anchor <A or B> are not zero` | |
| `volume <n>, block <n>: spare fields are not zero` | At most 8 blocks are listed.  The eighth line ends with `, and there can be more like it`. |

After these lines it says `That is no damage: a newer program can have written
them.`  No repair is made for them.  A repair keeps them in the blocks that it
changes, but what it makes anew has zeros.  This is so for the anchors, too:
each time they are written, their spare fields get zeros.

#### Memory

The memory that the check needs grows with what is on the volumes.

| What | Memory |
|------|--------|
| Blocks in use | 1 bit each: for each TiB in use 32 MiB with blocks of 4 KiB, 8 MiB with 16 KiB, 2 MiB with 64 KiB |
| A file with its name | about 330 bytes |
| Each further name of a file (hard link) | about 100 bytes |
| Each piece of a file | about 32 bytes |

To estimate the need, multiply each number by how many the file system has, and
add the results.  Large volumes that were measured needed less than that.

Before the check, `fsck_advfs` estimates the need from the blocks in use and the
size of the cell files.  If that is more than the memory of the computer, it
prints `[NOTE]  the check can need <n> MiB of memory, and there are <n> MiB`.
The estimate leaves out further names of hard links, files with very many
pieces, and the memory that other programs use.  The check goes on, as there can
be swap space.

If memory runs out during the check, the result is `NOT KNOWN: not enough
memory`, the exit status is 8, and that pass has written nothing.  On Linux the
kernel can kill the program instead, as it gives out more memory than it has.
The check of each pass only reads.  The repairs are written after it.

These are measurements of one machine, with volumes on one NVMe drive.  The
volumes were sparse, and little more than their metadata was in use.

- `fsck_advfs -n` of a volume of 64 TiB with 10 million files, one file with 50
  million names and one with 20 million pieces needed 6.6 GiB and took 50 to 60
  seconds, with each block size.
- A repair of a full volume of 256 TiB with blocks of 4 KiB, with a file with 1
  million names, needed 8.1 GiB.

#### The header and its copies

The header is in three places: at byte 131072, in the near copy and in the far
copy.  Each change of it raises its generation by one and writes the far copy
first, then the near copy, then the header.  So after a power cut a copy can be
one generation newer than the header.  Then the copy is used.  If the header is
damaged, a copy is used too.

| Line, after `<volume>:` | When | Repair |
|-------------------------|------|--------|
| `[OLD]` `a change of the header was interrupted, and a copy has it already` | A copy that is one generation newer than the header is used. | `-p` and `-y` |
| `[OLD]` `the copies of the header are not equal to it` | The header is used, and a copy is damaged, missing or one generation older. | `-p` and `-y` |
| `[ERR]` `the header is damaged, and one of its copies was used` | | `-y` |
| `[ERR]` `the header and its copies contradict each other` | A good place differs from the one that is used in a way that an interrupted change does not leave. | `-y`, or none |

With each of these lines the state of the three places is printed, as [`advfsdb
header`](advfsdb.md#header) does it.  For a damaged header it can show the
generation that the header claims.

Places contradict each other if their generations differ by two or more, if they
have the same generation and other contents, or if they name another volume or
member number.  `-y` writes them equal only if the one that is used and at least
one other place are equal, and no place that contradicts them is newer.  Else no
run writes anything, and `fsck_advfs` prints `The header cannot be written
again: the places contradict each other, and nothing tells which one is right.
A read-only mount still works, to copy the files`.  If the header at byte 131072
is damaged, too, the text is `the copies contradict each other, and nothing
tells which one is right`.  In both cases the last line of `-p` and `-y` ends
with `nothing was written`.

```
$ fsck_advfs -n int.img
[OLD]  int.img: a change of the header was interrupted, and a copy has it already
header    at byte 131072: generation 1, from before the last change
near copy at byte 196608: generation 1, from before the last change
far copy  at byte 67043328: generation 2, used, of a change that was interrupted
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
CLEAN

$ fsck_advfs -p int.img
[OLD]  int.img: a change of the header was interrupted, and a copy has it already
header    at byte 131072: generation 1, from before the last change
near copy at byte 196608: generation 1, from before the last change
far copy  at byte 67043328: generation 2, used, of a change that was interrupted
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
The copies of the header were written again.
CLEAN: repaired

$ fsck_advfs -p clear.img
[ERR]  clear.img: the header and its copies contradict each other
header    at byte 131072: generation 9, used
near copy at byte 196608: generation 9
far copy  at byte 67043328: generation 3, contradicts the one that is used
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
NOT CLEAN: 1 errors, 0 leaks; nothing was written; "fsck_advfs -y" writes the header again

$ fsck_advfs -y clear.img
[ERR]  clear.img: the header and its copies contradict each other
header    at byte 131072: generation 9, used
near copy at byte 196608: generation 9
far copy  at byte 67043328: generation 3, contradicts the one that is used
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
The copies of the header were written again.
CLEAN: repaired
```

These four commands exit with 0, 1, 4 and 1.

#### Volumes that are added or removed

The table of volumes says of each volume whether it is in use, being added or
being removed.  A crash can leave each of these, and none is an error.  For the
last two, `fsck_advfs` prints a line:

- `Volume <n> was being added when that was interrupted.  The next writable
  mount takes it out of the table; then it can be added again.`  The volume has
  nothing yet, and need not be given.
- `Volume <n> is being removed, and that is not finished.  It is still needed.
  Mount the filesystem, and start the removal again or cancel it.`  The volume
  must be given.  `-y` takes no blocks on it for `lost+found`, except for more
  of its own cells.  The kernel module takes both requests as an ioctl.  No tool
  in this repository sends them.

A disk can also look like a volume of the filesystem and not be one.  The table
of volume 1 tells this by the member number, which is not used again.  Such a
disk is left out of the check, and nothing is written to it:

```
<volume>: it is not used.  As volume <n> with member number <n> it does not belong to the filesystem any more.
<volume>: it is not used.  As volume <n> with member number <n> it was being added to the filesystem when that was interrupted, and has nothing yet.
```

If the table has another member with that number, that volume is still missing.
No disk is left out if volume 1 is not given, or given twice, or its log is
damaged, or the table cannot be read.

A disk that was removed can have no good header.  Then nothing is checked, the
exit status is 8, and `fsck_advfs` prints `<volume>: there is no good header of
version 5.  Leave it out if it was removed from the filesystem.`

The metadata block with the fixed cells of a volume leads to everything else.
The volume has a copy of it in another place.  If one of the two is damaged, the
tools read from the good one.  This is an error, `fixed cells of volume <n>:
..., but block <b> has them, too`.

The line ends with `, from an earlier time` if the damaged block has a higher
log sequence number than the good one.  The good one is then older.  Only `-y`
goes back to it.  `-n` and `-p` write nothing and exit with 4.

The header and the map of the cell file must give the same block for the first
fixed cells.  If they do not, it is an error, `cell file of volume <n>: its block
1 is block <b> of volume <v>, but the header says block <w>`, or `... it has no
block 1`.  It is not repaired.

A block that is behind the size of its volume in the volume table is an error.
The size in the header does not count here.

The list of unfinished work is checked.  A file in it must exist, and its
fileset must be usable.  A file that is to be deleted must have no name, and must
not be in the list twice for this.  A file that is to be truncated must be a
regular file and must have a name.  `-y` removes an entry that cannot be right.
An entry for a fileset that cannot be used, and an entry of an unknown kind,
stay.

The bitmap and the summary of the free space follow from the owners of the
blocks.  If the rest of the check finds no error, the owner of each block is
known.  So these can be repaired: damaged blocks of both, blocks that are in use
but marked free, and wrong entries.

The use in the quotas of users, groups and projects is compared with the files.
This is done only for a fileset whose quota is on, which its record says.  What a
quota that is off says does not matter.  Counted are the root folder and all
files with a number from 16 up, also deleted ones that are still open, each with
the blocks in its record.

A wrong entry is an `[ERR]` line, for example `fileset 1: user 1000 has 2 files
with 5 blocks, and not 1 with 4 as in the quotas`.  `-p` and `-y` correct it.
Limits are never changed.  The end of a grace time is cleared if there is no
more than the soft limit.  It is not started.  Then `fsck_advfs` prints `The use
of <n> users, groups and projects was corrected in the quotas.`

A header can have marks for features.  An unknown read-only mark on any volume
is `volume <n> has features that are not known here`.  An unknown mark for the
log is `log: it has features that are not known here`, but only if the log is not
clean.  Both end with `NOT KNOWN: ...` and exit status 8 in all modes, and
nothing is written.  The same is true for an unknown record in any cell of the
volume table.

A record in a cell of a file or fileset can have a type or a version that this
program does not know.  It has a mark that says what such a program may do:

- Do not use the file, or only read it.  For a file, every mode prints `[ERR]
  file <n> of fileset <m>: it has something that is not known here`, ends with
  `NOT KNOWN: the volume has something that this program does not know`, exits
  with 8 and writes nothing.
- Change the file too, and keep the record.  The file is checked as usual.

A fileset can also have a mark that this program does not know.  Then every mode
prints `[ERR]  fileset <n>: it has something that is not known here`, ends with
the same `NOT KNOWN` line, exits with 8 and writes nothing to the volume.  The
files of the fileset are not looked at, because even the list of files can mean
something else.  Other filesets are still checked.

If a file or a fileset is not understood in this way, cells that nothing seems
to lead to are not reported.  They can belong to that file or fileset.

With any mark, what looks wrong can be right because of such a record.  So no
run frees leaks or corrects anything that follows from the records.  The reason
it prints is `there are records that this program does not know, and what looks
wrong can be right because of them.  Use a newer fsck_advfs`.

- If there are errors and something could be repaired or freed, the last line is
  `NOT CLEAN: <n> errors, <n> leaks: this cannot be repaired: <reason>; nothing
  was written`, and the exit status is 4.
- If only leaks and old sums are wrong, they are left.  `fsck_advfs` prints `The
  free space is left as it is: <reason>` and then `CLEAN: <n> leaks`, or `NOT
  CLEAN: <n> leaks` with `--strict`.  `-p` and `-y` still replay the log and
  write the copies of the header.

`fsck_advfs` may only read a volume if the drive has larger sectors than the log
was made for, or if the header has an unknown mark for the log and the log is
clean.

A mount refuses a volume if its log is damaged: a segment that was durable is
missing, the first segment is damaged, no anchor is valid, or a page cannot be
read.  `fsck_advfs` then checks what there is if the good part of the log is
replayed.  It prints `[ERR]  log: <why>`, the pages that cannot be read and what
is lost.  Only `-y` makes a new log, because changes can be lost that a program
has synced.  A log of a newer version, a record that makes no sense and read
errors that say nothing about the log are not repaired.

A block can be newer on the disk than what the good part of the log makes of it.
It was written from a segment that is lost now.  It stays as it is if it has the
same owner and its segment number can be right.  That number is at most twice
the number of pages of the log ring higher than that of the last known segment.
Else the block is replaced.  A wrong number inside that range is still kept.
Without a valid anchor nothing is replayed, and no block is replaced by this
rule.  If only one of the two blocks with the fixed cells is that new, the other
one gets the same contents.

These lines can also follow `[ERR]  log: <why>`:

| Line | When |
|------|------|
| `The anchors are at byte <a> and <b>` | Neither anchor is valid. |
| `The last segment that is known is <n>.` | A segment is known that is later than the last one that can be replayed. |
| `<n> segments are there, at least in part, but not all that comes before them.` | There are segments behind the damage. |
| `<n> segments are there, at least in part, but without an anchor nobody knows where to start.` | The same, but no anchor is valid and nothing can be replayed. |
| `<n> blocks are newer on the disk, and stay as they are.` | There are such blocks. |
| `<n> blocks are newer on the disk, but belong to something else or to no segment that can be, and are replaced.` | There are newer blocks with another owner, or with a number that is too high. |
| `Files can have old contents, or some of other files.` | The log was not marked as clean. |

None of them is printed for a log that was marked as clean.

`-n` writes nothing.  `-p` and `-y` write only if there is no error that cannot
be repaired, no volume is missing and nothing on the volume is unknown to
`fsck_advfs`, except for records as described above.  Errors in the fixed cells, the free space and the use in the
quotas can be repaired by both.  `-p` writes nothing if a line ends with `from
an earlier time`, or if there is an error in files and folders.  It does not
free leaks then.  Errors in files and folders, a damaged header that can be
written again, places of the header that contradict each other and a damaged log
are repaired only by `-y`.  [Indexes of
folders](#indexes-of-large-folders) are repaired by both.  A summary whose
header has a newer version is not touched: it is an error that stays.

1. `-y` writes a damaged header at byte 131072 again, from its newest good
   copy.  The check is made with that copy.  It also writes places of the header
   that contradict each other equal, as far as
   [they can be](#the-header-and-its-copies).
2. They replay the log to the disk, if it needs it.
3. They write each place of the header that is not equal to the one that is
   used again.
4. They write both blocks of damaged fixed cells again, from the good one.
5. They repair the bitmap and the summary, free leaks, correct the sums of
   the summary and the use in the quotas.
6. `-y` corrects the errors in files and folders.
7. If they have written, they check the volume once more.

A repair can show other errors.  If errors are left after step 7, `-y` prints
`There is more to repair now:` and starts again with the check.  Each such pass
prints its own errors and last lines.  It makes at most 16 passes.  Then it says
`NOT CLEAN: run fsck again` and exits with 4.  If a later pass finds an error
that cannot be repaired, the last line says `nothing more was written` in place
of `nothing was written`.

[Files without a name](#files-without-a-name) get their names last, in a pass in
which nothing else is wrong, because this takes space.  [Indexes of
folders](#indexes-of-large-folders) are made again in such a pass, too.

Steps 4 to 6 go through the log of the volume.  A power cut in step 5 or 6 can
leave some of the errors that the step repairs.  The next run repairs them.

A kernel that has the volume mounted read-only can notice a repair at the
anchors of the log.  Before a run replays the log or writes a repair through it,
it writes both anchors with a higher generation.  Writing the header and its
copies does not change the anchors.  With a damaged log, the replayed blocks and
the repairs of steps 4 and 5 are written first, and the anchors of the new log
after them.

With a damaged log, `-y` does not do step 2.  After step 3 it writes the good
part of the log to its place, does steps 4 and 5 without the log, and makes a
new log.  Until then every mount refuses the volume, so after a power cut the
next run starts again.  Pages of the log that cannot be read are written with
zeros first and read back.  If that fails, `fsck_advfs` says
`writing the repairs failed; run fsck again, and replace the drive if that does
not help`, the exit status is 8 and the volume stays refused.

Step 6 comes after the new log and goes through it.  A power cut in step 6
leaves a volume that can be mounted, with some of the errors in files and
folders left.  Another `-y` repairs them.

With any other error they write nothing, not even the replay.

A damaged header at byte 131072 is written again only if all of this is true:

- all places of the header could be read,
- no place has the mark of an upgrade that has not finished,
- at least one of the two blocks of the fixed cells that the copy leads to is
  good,
- the volume is not larger than its device,
- the drive has no larger sectors than the volume was made for,
- the header has no mark that is not known,
- and the log allows writes.

Else `fsck_advfs` prints `The header cannot be written again: <why>`.

If `fsck_advfs` may only read the volume and only leaks or old sums are wrong,
`-p` and `-y` leave them.  They print `The free space is left as it is: <why>`.

`-v` has no effect.  After 1000 lines, more are only counted.  For `-S` see
[Volumes of version 5](#volumes-of-version-5).

```
$ fsck_advfs -n near.img
[OLD]  near.img: the copies of the header are not equal to it
header    at byte 131072: generation 1, used
near copy at byte 196608: wrong checksum
far copy  at byte 268369920: generation 1
3 files, 2 folders, 1 other, 615 of 65536 blocks in use
CLEAN

$ fsck_advfs -p near.img
[OLD]  near.img: the copies of the header are not equal to it
header    at byte 131072: generation 1, used
near copy at byte 196608: wrong checksum
far copy  at byte 268369920: generation 1
3 files, 2 folders, 1 other, 615 of 65536 blocks in use
The copies of the header were written again.
CLEAN: repaired
```

The first command exits with 0, the second one with 1.

A leak is freed in the same way:

```
$ fsck_advfs -n leak.img
[LEAK] volume 1: blocks 32777-32779 are marked as used, but nothing uses them
3 files, 2 folders, 1 other, 618 of 65536 blocks in use
CLEAN: 1 leaks, "fsck_advfs -p" frees the space

$ fsck_advfs -p leak.img
[LEAK] volume 1: blocks 32777-32779 are marked as used, but nothing uses them
3 files, 2 folders, 1 other, 618 of 65536 blocks in use
Freed 1 areas that nothing used.
CLEAN: repaired
```

A damaged header needs `-y`:

```
$ fsck_advfs -p a.img
[ERR]  a.img: the header is damaged, and one of its copies was used
header    at byte 131072: wrong checksum
near copy at byte 196608: generation 1, used
far copy  at byte 67043328: generation 1
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
NOT CLEAN: 1 errors, 0 leaks; nothing was written; "fsck_advfs -y" writes the header again

$ fsck_advfs -y a.img
[ERR]  a.img: the header is damaged, and one of its copies was used
header    at byte 131072: wrong checksum
near copy at byte 196608: generation 1, used
far copy  at byte 67043328: generation 1
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
The header was written again from a copy.
The copies of the header were written again.
CLEAN: repaired
```

`-p` repairs damaged fixed cells and the free space:

```
$ fsck_advfs -n c.img
[ERR]  fixed cells of volume 1: volume 1, block 65: wrong checksum, but block 16367 has them, too
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
NOT CLEAN: 1 errors, 0 leaks; "fsck_advfs -p" repairs that

$ fsck_advfs -p c.img
[ERR]  fixed cells of volume 1: volume 1, block 65: wrong checksum, but block 16367 has them, too
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
The fixed cells were written again from their copy.
CLEAN: repaired
```

The first command exits with 4, the second one with 1.

```
$ fsck_advfs -p free.img
[ERR]  volume 1: blocks 32771-32773 are in use, but marked free
3 files, 2 folders, 1 other, 612 of 65536 blocks in use
The bitmap or its summary was repaired.
CLEAN: repaired
```

A damaged log needs `-y`.  Make a copy of the volume first.  The repair throws
away what the log still has.  A boot that runs `fsck` with `-y` does this without
a question.

```
$ fsck_advfs -p x.img
[ERR]  log: the oldest segment is damaged
       It was marked as clean, so nothing should be lost.
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
NOT CLEAN: 1 errors, 0 leaks; nothing was written; make a copy of the volume first, then "fsck_advfs -y" makes a new log

$ fsck_advfs -y x.img
[ERR]  log: the oldest segment is damaged
       It was marked as clean, so nothing should be lost.
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
A new log was made.  All that could be replayed was replayed before.
CLEAN: repaired
```

### Errors in files and folders

`-y` corrects these.  It corrects them only if no error is left that it cannot
repair.

| Error | Repair |
|-------|--------|
| `file <n> has <n> names, and not <n>`, for a file that has a name and no blocks of a folder (see below) | The number of links is set. |
| `it has <n> blocks, and not <n>` | The number of blocks is set, but see below for blocks that nothing leads to. |
| `it has <n> bytes, and not <n>`: the contents of a tiny file are shorter or longer | The size is set to the length of the contents. |
| `<why>; the blocks below it say what was there` | Damaged blocks of an [extent tree](#extent-trees) are made again. |
| `its tree has <n> pieces, but should have <n>` | The number of pieces in the first cell of the file is set, and in its record. |
| `a folder with <n> blocks and <n> bytes` | The size is set, but see below for blocks that nothing leads to. |
| `folder <n> is in folder <n>, but says that it is in folder <n>`, `the root folder has a parent` | The parent in the record of the folder is set. |
| `".." leads to file <n>` | `..` is set to the parent. |
| `"<name>" has the wrong type`: the file record says folder, or it says regular file and the entry says special file (fifo, socket or device) and the file has no blocks of a folder (see below) | The entry gets the type of the file record. |
| `"<name>" leads to file <n>, which does not exist`, `"<name>" is from another file with the number <n>` | The name is removed. |
| `wrong size of the largest free entry` | The size in the folder block is set. |
| `block <n>: <why>; <n> names in it are good`: a damaged folder block | The block is made again.  It keeps the names that can still be read and that lead to an existing file with the same type. |
| `the name "<name>" is there twice, the second one is that of file <n>` | The second name is removed. |
| `"<name>" is another name of folder <n>, which is also in folder <n>` | One name stays: the one in the folder that the record of the folder says, else the first one.  The other is removed. |
| `folder <n> is not below the root, but below itself` | A name in the circle is removed.  That folder then has no name. |
| `file <n> has no name`, `folder <n> has no name`, `folder <n> has no name, but "<name>" is in it`, `file <n> has no name, and is not in the list of unfinished work` | It gets a name in [`/lost+found`](#files-without-a-name). |
| `it has <n> files with <n> blocks, and not <n> with <n>` | The sums of the fileset are set. |
| `block <n> is full, but its map says something else` (or `not full`), `the map in block <n> calls itself free` | The bit in the map is changed. |
| `it has <n> blocks, and not <n>` or `it ends at block <n>, but has <n> bytes`, for a `fileset <n>` | The blocks and bytes of its file directory are set. |
| An entry of the list of unfinished work: the file does not exist, it is to be deleted but has names or is there twice, or it is to be truncated but has no name or is not a regular file | The entry is removed. |
| `<n> users have files and no place in the quotas, the first is <id>` (or `groups`, `projects`): the quota has no block for them | The quota is turned off. |
| `the quotas for users are on, but file <n> does not exist` (or `groups`, `projects`) | The quota is turned off. |
| `file <n> is in cell <v>.<p>.<c>, but its entry is free` (or `does not lead there`) | The entry of the file directory gets the address of that cell.  The cell is the first one of the file.  In the directory of filesets, `<n>` is the number of a fileset. |
| `the entry of file <n> does not lead to a cell of that file` | There is no first cell of the file, and the entry is freed.  Not in the directory of filesets. |
| `cell <v>.<p>.<c> is a part of a file that does not exist` | A later cell of a file that has no first cell is freed. |

No block is freed by these repairs.  An entry of a file directory is freed only
if there is no first cell of the file, and a cell only if it is a later cell of
such a file.  Names are removed.  A file that loses its only name gets one in
`/lost+found`.

A damaged cell, or a damaged block of cells or of a file directory, is an error
that is not repaired, so nothing is written then.  It could be what is missing.
If two cells say that they are the first one of a file, the entry leads to one of
them.  The other one is `cell <v>.<p>.<c> is in use, but nothing leads to it`,
which is not repaired.

#### Extent trees

The blocks of an extent tree above its leaves say nothing that the leaves do not
say as well.  If such blocks are damaged, all leaves are good and exactly one
tree is possible, `-y` makes them again in their places.  That is also so for the
tree of the file that has all cells.

A damaged leaf, or more than one possible tree, is not repaired.  The line then
says only what is wrong with the tree, and nothing is written.  Old blocks could
say something else than lost ones.  So nothing is written either if there are
blocks that nothing leads to, `the tree of a file is damaged, and blocks that
nothing leads to can be a part of it`, or if a damaged bitmap hides whether
there are any, `the tree of a file is damaged, and with a damaged bitmap nobody
knows all of its blocks`.

A wrong number of pieces is corrected only if nothing else is wrong with the
tree.  If there are fewer pieces than the number says, the rule for too few
blocks applies, see below.

#### Other damage

A damaged folder block keeps no names if its header does not say that it is this
block of this folder.

For each quota that was turned off, `fsck_advfs` prints `The quotas for users of
fileset <n> were turned off, so their limits are not enforced.` (or `groups`,
`projects`).  It names up to 8 quotas.  For more it adds `The same for <n> more
quotas.`  Then it prints `Turn them on again: that counts the files.`  Limits
that are in the quota file stay.

In all other cases of a wrong type the error is `"<name>" is a <kind>, but file
<n> is a <kind>`, where a kind is `regular file`, `folder`, `symbolic link` or
`special file`.  It is not repaired, because the names in a folder or the target
of a link would be lost.

A file can have fewer blocks than its record says, and a folder can be larger
than its blocks.  An entry or a cell that is freed can also have led to blocks.
If there are then also blocks that nothing leads to, these can belong to such a
file.  Then `files have fewer blocks than they should have, and blocks that
nothing leads to can be theirs` is an error that is not repaired.  A damaged
bitmap does not say which blocks nothing leads to.  Then the error is `files
have fewer blocks than they should have, and with a damaged bitmap nobody knows
which are theirs`.  The file directory of a fileset with too few blocks counts,
too.

If a file has no name, a wrong number of names, or another type than its entry
says, its first 16 blocks are looked at first.  This is done for a file whose
record does not say folder.  If one of the blocks is a folder block of that file,
the error is `fileset <n>: file <n> is a <kind>, but has blocks of a folder`.  It
is not repaired.  The same is true if one of the blocks cannot be read.  An image
of `advfsdb metadump` has no contents of files, so it does not show this error.

These are not repaired: a folder block that cannot be read, a damaged block of
a file directory, a damaged block of a quota, a damaged cell, a cell that
nothing leads to and that is not named in the table, a block or a cell with two
owners, a folder with 0 blocks that has a name, a symbolic link without a right
target, a folder or a symbolic link that has no name and no contents and is not
in the list of unfinished work, an entry with a wrong type that is not named in
the table, fewer blocks than the records say together with blocks that nothing
leads to or with a damaged bitmap, a damaged leaf of an extent tree, a damaged
extent tree of which more than one can be made, or which comes with blocks that
nothing leads to or with a damaged bitmap, a file with blocks of a folder whose
record does not say folder, if its type or number of names is wrong or it has no
name, a folder without a name that was deleted while open and whose record has
an impossible parent, and wrong numbers of the metadata files in the fixed
cells.

An error `<n> blocks have another owner too, the first is <n> on volume <n>` is
not repaired, because nobody can say which owner is right.  At the end of the
check, lines such as `file 16 of fileset 1 has blocks <n>-<n> of volume <n>`
name the owners of these blocks: files, file directories, the header, the log,
the copy of the fixed cells, the cell file, the bitmap, the summary, the
directory of filesets and the list of unfinished work, but not attributes.
After 64 ranges of shared blocks the check only says that there are more.

```
$ fsck_advfs -p a.img
[ERR]  folder 2 of fileset 1: block 0: wrong size of the largest free entry
[ERR]  folder 2 of fileset 1: ".." leads to file 99
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
NOT CLEAN: 2 errors, 0 leaks; nothing was written; "fsck_advfs -y" repairs that

$ fsck_advfs -y a.img
[ERR]  folder 2 of fileset 1: block 0: wrong size of the largest free entry
[ERR]  folder 2 of fileset 1: ".." leads to file 99
0 files, 1 folders, 0 other, 604 of 16384 blocks in use
2 errors in files and folders were repaired.
CLEAN: repaired
```

The first command exits with 4, the second one with 1.

### Indexes of large folders

A large folder can have an index, a tree from the hash of each name to the block
of the folder with that name.  The names in the folder always count, so an index
can always be made again.  A large folder without an index is not an error.

| Line | When |
|------|------|
| `[ERR]` `file <n> of fileset <m>: its index: <why>` | The tree of the index is damaged. |
| `[ERR]` `file <n> of fileset <m>: its index has <n> names, and not <n>` | The count of the index does not fit its tree. |
| `[ERR]` `folder <n> of fileset <m>: its index: <why>` | The index does not fit the folder.  `<why>` is `names with the same hash have a gap`, `it does not have as many names as the folder` or `it does not lead to all names`. |
| `[ERR]` `file <n> of fileset <m>: it has an index, but the header says that no folder has one` | |
| `[OLD]` `file <n> of fileset <m>: its index is not kept up any more` | No error.  With only this, `-n` exits with 0. |

`-p` and `-y` repair all of these, as no name can be lost.  They make the index
empty, free its blocks and make it again, in several passes of one run.  Until it
is complete, it is marked as not kept up, so a power cut leaves nothing wrong.
If the header has no mark for indexes, the index is only removed.  They print
`<n> wrong indexes of folders were dropped.` and `The indexes of <n> folders were
made again.`

Without space for an index, they print `There is no space for the indexes of all
large folders.  They work without one, but looking for a name takes longer.`
This is not an error: if nothing was written, the exit status is 0.

When `-y` repairs names in a folder, or puts a file into `lost+found`, the index
of that folder is made again in the same run.

If the index has a kind of hash that `fsck_advfs` does not know, only its tree
and its blocks are checked.

### Files without a name

`-y` puts each file and folder that has no name into the folder `lost+found` of
its fileset.  A file that was deleted while open is not one of them: it is in
the list of unfinished work to be deleted, and its record counts no links.

A file in that list whose record counts links has lost its name.  `-y` takes it
from the list first, and gives it a name in a later pass.

A folder or a symbolic link without contents gets no name.  It is `file <n> has
no name and no contents, and is not in the list of unfinished work`.

The name is `#<number>`.  The number is the file number, which `ls -i` shows as
the inode number.  If the name is taken, `.1`, `.2` and so on is added.  If
`lost+found` is something that is not a folder, `lost+found.1` is used, and so
on.  A new folder has mode 0700, and user and group 0.

User, group, mode and contents of a file stay.  Its change time is set.  A
folder comes with everything in it.

```
fileset <n>: made the folder /lost+found
fileset <n>: file <n> is "#<n>" in the folder for lost files now
```

The second line says `folder <n>` for a folder.  Each file is one change in the
log, so a power cut leaves a file with its name or without it.

If there is no space, `fsck_advfs` says `NOT CLEAN: there is no space for the
names of <n> files; delete something, and run fsck again` and exits with 4.  The
files named before that keep their names.  If writing fails, it says `[ERR]
writing the names failed; run fsck again` and exits with 8.

### The last lines and the exit status

| Output | Exit status |
|--------|-------------|
| `CLEAN` | 0.  Also after a replay of the log: `The volume was not unmounted: the log was replayed.` |
| `CLEAN: repaired` | 1.  Something was written that was not only a replay of the log.  The lines before say what: `A new log was made.  All that could be replayed was replayed before.`, `The header was written again from a copy.`, `The copies of the header were written again.`, `The fixed cells were written again from their copy.`, `<n> errors in files and folders were repaired.` (files that got a name are not counted here), `fileset <n>: made the folder /lost+found`, `fileset <n>: file <n> is "#<n>" in the folder for lost files now`, `The quotas for users of fileset <n> were turned off, so their limits are not enforced.`, `The same for <n> more quotas.`, `Turn them on again: that counts the files.`, `The use of <n> users, groups and projects was corrected in the quotas.`, `The indexes of <n> folders were made again.`, `<n> wrong indexes of folders were dropped.`, `The bitmap or its summary was repaired.` (also if only the summary was wrong), `Freed <n> areas that nothing used.` or `The sums of the free space were corrected.` |
| `CLEAN: <n> leaks, "fsck_advfs -p" frees the space` | 0.  Only with `-n`. |
| `NOT CLEAN: <n> leaks, "fsck_advfs -p" frees the space` | 4.  Only with `-n --strict`. |
| `CLEAN: <n> leaks` | 0.  `-p` and `-y`, after `The free space is left as it is: <why>`.  If only indexes of folders are not kept up, the line says `The index of a folder is left as it is: <why>`. |
| `NOT CLEAN: <n> leaks` | 4.  The same with `--strict`. |
| `NOT CLEAN: <n> errors, <n> leaks` | 4.  `-p` and `-y` add that nothing was written.  If the log is good and damaged headers that `-y` can write again are the only errors, `-n` and `-p` add `"fsck_advfs -y" writes the header again`.  If the only errors can be repaired and some are in files and folders, `-n` and `-p` add `"fsck_advfs -y" repairs that`.  Else, if the only errors are ones in the fixed cells, the free space, the use in the quotas and the indexes of folders, `-n` adds `"fsck_advfs -p" repairs that`, and if a line ends with `from an earlier time`, `-n` and `-p` add `"fsck_advfs -y" goes back to the older cells` instead.  If the log is damaged and `-y` can repair all errors, `-n` and `-p` add `make a copy of the volume first, then "fsck_advfs -y" makes a new log`. |
| `NOT CLEAN: <n> errors, <n> leaks: this cannot be repaired: there are records that this program does not know, ...; nothing was written` | 4.  In every mode.  See [What is done](#what-is-done). |
| `NOT CLEAN: there is no space for the names of <n> files; delete something, and run fsck again` | 4 |
| `NOT CLEAN: run fsck again` | 4.  `-y` after 16 passes. |
| `NOT CLEAN: the copies of the header cannot be written again: <why>` | 4.  Only with `-n`.  The copies are not equal to the header, `fsck_advfs` may only read the volume, and the check finds no error. |
| `NOT CLEAN: the log cannot be replayed: <why>; nothing was written` | 4 |
| `NOT CLEAN: this cannot be repaired: <why>; nothing was written` | 4.  `fsck_advfs` may only read the volume, and the copies of the header are not equal to it or there are errors in the fixed cells, the free space, the quotas or files and folders that could be repaired. |
| `INCOMPLETE: give all volumes of the filesystem` | 8 |
| `These volumes are not of one filesystem.` | 8 |
| `NOT KNOWN: <why>` | 8.  Not all could be checked, for example with `not enough memory`, or there is something that is not known here. |
| `<volume>: the volume has features that this program does not know` | 8.  Nothing is checked. |

It is also 8 if a volume cannot be opened, has no good header of version 5 or
cannot be written.  With `-p` and `-y`, this includes a volume that is in use.
It is also 8 if the check after the writes does not pass.  With `-y`, errors
that are left after the writes lead to another pass instead.  If neither the
header nor a copy of it is good, the volume is [refused](#when-it-is-refused).

### When it is refused

A volume of a newer version than 5 is refused in every mode.  So is a volume of
version 5 without a header that can be used, and a list of volumes in which a
later one has version 5 and the first one does not.  The exit status is 8 and
nothing is changed.  `fsck_advfs` prints the refusal.  For a volume with the
magic number of version 5 or with a damaged superblock, lines about the three
places of the header can follow.

A volume with a damaged superblock can be [in
doubt](README.md#a-volume-in-doubt), for example after a change to version 5 was
cut off.  `-n` and `-S` read it as one of version 4 and say so.  `-p` and `-y`
refuse it with exit status 8, print the same lines and change nothing.  All of
them also print what is known of the headers of version 5.  If a copy has the
mark of an unfinished change, they name the ways back or on, as under [After a
power cut](#after-a-power-cut).

A header at byte 131072 that starts with the magic number of version 5 does not
make a volume in doubt.  If it is damaged and no copy of it is good, `-n`
refuses the volume, too, with exit status 8.

Before `-p` and `-y` write to a volume with a damaged superblock, they can
[search every 64 KiB of the device](README.md#the-search-before-a-write) for a
header of version 5.  This can take long on a large volume, and a message says
so.  `-n` and `-S` do not search.  So `-p` or `-y` can refuse a volume that `-n`
reads without a word about version 5.

## What is checked

The superblock, the metadata files, the mcells and extent maps, blocks with
several owners, attributes, extended attributes and ACLs, directories and
names, link counts, free lists and the storage bitmap.  A journal that needs
replay is replayed first, in memory.  See
[When the volume is written](#when-the-volume-is-written).

The index and size of each volume are stored in its volume attributes and in
the volume table.  They are compared.  If they differ, the storage bitmap and
the size of the device help to decide which is right.  `-p` and `-y` write it
to both.  `-p` and `-y` also build a damaged entry of the volume table again,
if its volume is given and belongs to the domain.

Pages of the journal that are not those of a journal are an error:
`<n> of <m> pages of the journal are damaged`.  `: the last changes can be
missing` is added, unless the journal has records and is marked clean.  If
the journal has to be replayed, `-p` writes nothing, not even the replay, and
exits with 4: the last changes could be lost for good.  `-y` replays what is
left and clears these pages.  If the journal is clean, `-p` clears them too.
Both then say `Cleared the damaged pages of the journal.`

The tag directory stores how many of its pages are used.  If that number is
too small, the pages behind it are still used, and `-p` and `-y` correct it.

If more than one file has a tag behind the end of the tag directory, a part of
the tag directory is missing:
`the tag directory has <n> tags, but there are <m> files with higher ones`.
Nothing is repaired and the exit status is 4.  Save the files with `-S`.

### A damaged tag and a missing domain root

| Message | What the repair does |
|---------|----------------------|
| `tag <n> is damaged, its file starts at mcell <p>.<c> on volume <v>` | `-p` and `-y` point the entry of the tag directory to this mcell again. |
| `the domain root is missing, the volume cannot be mounted` | `-y` writes a new one.  `-p` does not. |
| `the domain root is missing, and volume <v> of the domain was not given` | None, nothing is written.  Give all volumes.  With a domain root made without that volume, the domain would be mounted without its files. |
| `the domain root is missing, and volume <v> does not tell its domain` | None, nothing is written. |
| `the domain root and a part of the tag directory are missing` | None, nothing is written.  Files can be on a volume that was not given.  Save them with `-S`. |
| `the domain root is missing, and no other volume has a good one` | None, nothing is written and the exit status is 4.  Nothing else knows the UUID that the other volumes need.  Save the files with `-S`. |
| `volume <v>: its copy of the domain root is damaged, so it cannot be mounted` | `-p` and `-y` write a copy of the domain root of volume 1. |
| `volume <v>: its copy of the domain root is that of another domain, so it cannot be mounted` | `-y` writes a copy of the domain root of volume 1.  `-p` does not. |
| `domain root: the magic number is missing` | `-p` and `-y` write the number.  All else in the domain root is good. |
| `domain root: the UUID is not that of the other volumes` | `-p` and `-y` take the UUID from the good copy on another volume.  It comes with a wrong checksum or a damaged domain root.  A damaged domain root needs `-y`. |

A tag is damaged if its entry in the tag directory is not in use, or leads to
no valid mcell, but the first mcell of its file is still there.  This holds
for every file, also for the root directory and the fileset.

- If the entry has another sequence number than the mcell, it is only repaired
  if a directory has the file.  An mcell of a deleted file can still be there.
  This condition does not apply to the root directory and the fileset.
- If two mcells have the same tag and sequence number, the entry is not
  repaired.

If the file of the root directory or of the fileset cannot be found this way,
there is no repair.  The message is then
`tag <n> (root directory) is not in use` or
`tag <n> (fileset) is not in use`, or the same with `has no valid mcell`.

The domain root is at the start of block 16.  It is missing if it is all
zeros there.  The new one is made from the attributes of the domain.  Its UUID
is taken from the copy on another volume.  A UUID is only made from the domain
id for a domain of one volume.  If these attributes cannot be read, there is no
repair.

If the domain root has a wrong checksum or is damaged, its UUID can be wrong
too.  The one of a good copy on another volume of the domain is then used.

The other volumes of a domain have a copy of the domain root.  The Linux module
mounts such a volume only if its copy is valid and has the UUID of volume 1.

### A file that nothing leads to

A file can still be there although its tag does not lead to it, and the tag
cannot be repaired as above.  This is an error, not a leak.  `-p` reports it,
writes no repair and exits with 4, except in the case below the table.  It does
not free the mcells or blocks of such a file.  `-y` gives the file its tag back,
or a new one if the tag is that of another file or of several.  A file without a
name then gets one in `lost+found`.

| Message | What `-y` does |
|---------|----------------|
| `tag <n> does not lead to its file, which has no name and starts at mcell <p>.<c> on volume <v>` | Points the tag to this mcell.  `-p` does this too in the case below. |
| `volume <v>: mcell <p>.<c> has a file with tag <n>, but the tag does not lead to it` | Gives the file a new tag. |
| `tag <n>: its mcell <p>.<c> on volume <v> has the tag <m>` | Writes `<n>` into the mcell, if everything else shows that it is that of file `<n>`.  For an empty file see below. |
| `tag <n>: its mcell <p>.<c> on volume <v> has the tag <m>, and it is not known which file it belongs to` | Nothing.  See below. |

The exception is a directory that is not damaged and is empty, or has only
names of the form `#<tag>`, when its tag is free.  A run that ends half way can
leave a new `lost+found` like that.  `-p` gives it its tag back, and it gets a
name `#<tag>` in a new `lost+found`.

The mcell can also be a copy of that of file `<m>`, which has overwritten it.
Then file `<n>` is lost.  `-y` frees its tag, with `tag <n> has no valid mcell`,
and removes its name.  File `<m>` does not change, and no copy of it is made.

It is not known which file the mcell belongs to if

- the attributes name a third file,
- the next mcell of the map has another tag,
- something else has the same blocks,
- one of its blocks is free in the storage bitmap,
- the owners of all blocks cannot be found out,
- or file `<m>` cannot be checked: its mcell cannot be read or has another tag,
  or its tag is free, but a name still leads to it or this run has freed it.

The mcell can also be the old one of a file that was deleted, when a write was
lost.  So unless the attributes name file `<n>`, it is also not known if

- any block of the domain is in use without an owner,
- the sequence number in the mcell is not that of the tag,
- the map ends in this mcell, but there are more mcells with extents of file
  `<n>`,
- or the mcell has no blocks, and the file is not an empty regular file without
  set-ID bits.

No option repairs this.  The exit status is 4, and nothing of the file is freed
or changed.  A wrong guess could make a file that only its owner may read
readable under another name.

An empty regular file has no blocks that could show whose mcell it is.  So the
owner and the mode in it can be those of an empty file that was deleted.  If
the mcell has no blocks and the attributes do not name file `<n>`, the message
ends with `, and can be the one of a deleted empty file: only the owner in it
can use the file then`.  `-y` still writes `<n>` into the mcell, but takes away
all rights of the group and of others.  Check the owner and the mode of the
file afterwards, and set them with `chown` and `chmod` if they are wrong.

Nothing is left to keep of a file that was deleted, of one without blocks and
attributes, or of one whose blocks are all in use by others.  Its mcells are
leaks.
If its tag is still in use, that is an error which needs `-y`:
`tag <n> leads to no file, and nothing is left of the one that it had`.  A file
with a damaged extent map is kept, unless it was deleted.

### A broken chain of extent mcells

The extent map of a large file continues in further mcells.  If a reference to
the next one is wrong, the rest of the map is cut off, but the mcells behind it
still have the tag of the file.  The message is
`tag <n>: its extent map ends at page <p>, but there are mcells with the rest,
up to page <q>`, or `with more,` if the longer map is still damaged.  `-y`
links them to the file again.  `-p` does not.

In a sparse file the reference can be lost where a hole starts, and the map
then ends without an error.  If the size of the file reaches the pages of the
mcells behind, they are reported in the same way: `-p` frees nothing, and `-y`
links them.  Mcells behind the size of the file are what a crash leaves when a
file grows, and are leaks.

If the map ends with an end entry exactly at the page where the mcell starts,
and the blocks of the mcell are not allocated, it is a leak, which `-p` frees.

Limit: a crash while something was written into a hole of a file that already
had a larger size can leave mcells further on in the hole.  They look like
those of a lost reference, and `-p` reports them instead of freeing them.

`-y` links the next mcell only if it is sure that none is lost in between, and
that the blocks can be those of the file.  An extent ends where the next one
starts, so a wrong link would give the file blocks of other files.  Otherwise
the message is `tag <n>: its extent map ends at page <p>, and what is between
that and mcell <p>.<c> on volume <v>, with page <q>, is not known`.  No option
repairs that, the exit status is 4 and nothing of the file is freed; `-S` can
copy the part in front of the damage.  With such an error `-p` writes no
repair, and `-y` makes other repairs but does not report or free leaked mcells
and blocks.

A reference can also lead to a later mcell of the same file.  The map then ends
without an error, with a hole, and the mcells in between are left out.  The
message is `tag <n>: its extent map leaves out mcell <p>.<c> on volume <v>,
which has page <q>`.  `-p` frees nothing and exits with 4.  `-y` puts the mcell
back into the chain.  If it fits nowhere and the map has nothing for one of its
pages, no option repairs that, and nothing of the file is freed.  This is
reported only for an mcell with a page inside the size of the file, whose block
is allocated and belongs to no file, or if the extent in front of the gap seems
to go on over its blocks, or if the map has a wrong block where the mcell has
a hole.  The last case is for files with punched holes.  Otherwise the mcell is
what a crash leaves, and a leak.

A directory has lost nothing if its map still has all the blocks of the mcell,
for any pages.  The mcell is then not reported as left out, but is a leak.  An
interrupted repair that closed a hole can leave such mcells.

Limit: a crash can cause this message too.  A large change of an extent map
takes the module several transactions.  If the system stops between them, the
blocks can be allocated although the mcell was never linked.  `-y` then links
blocks into what was a hole, and they can hold old data of deleted files.
After a small change the blocks are not allocated, and the mcell is a leak.

The map can also have other blocks for the pages of the mcell.  An extent has
no length of its own, so the one in front of the gap can seem to go on over
them.  If something is wrong with those blocks, and their data is not that of
the mcell's blocks, `-y` puts the mcell back, as it does with a hole.  If
nothing is wrong with them, or the data is the same, the mcell is taken for a
copy that the file does not need.  The message is then
`tag <n>: mcell <p>.<c> on volume <v> has other blocks for page <q> than its
extent map`.  `-p` keeps the mcell and exits with 4.  `-y` frees it, and the
file keeps what its map says.

Two things leave such a copy:

- a crash while the module moved many blocks, for example in a defragment,
- an interrupted `-y` that [separated shared blocks](#the-three-modes).  A
  later `-y` frees the copy and separates the blocks again.

Limit: if the data differs by then, the mcell is kept and reported as
`leaves out`.  This can happen for a directory that the interrupted run also
repaired.

The repair of a damaged extent map leaves out what is behind the damage.  If it
is interrupted, an old mcell with the damage can be left.  The message is
`tag <n>: mcell <p>.<c> on volume <v> is damaged, and its extent map has all
that can be read of it`.  `-p` keeps the mcell and exits with 4.  `-y` frees it.
`-S` names the file as one whose map leaves out a part.

Limit: the damage can be a wrong page number at the start of an mcell.  If its
repair is interrupted and the mcells in front of it are already gone, the mcell
alone looks valid.  Then an error stays, and the exit status is 4.

An mcell of a file can also hold something else, like extended attributes.  If
nothing leads to it, the message is `tag <n>: mcell <p>.<c> on volume <v> has
something of it, like extended attributes, but nothing leads to it`.  `-p`
keeps it and exits with 4.  **`-y` frees it, and does not link it to the file
again.**  Only one such mcell of a file is named, but `-y` frees the others too.
If the attributes matter, make a copy of the volume before you run `-y`.  `-S`
does not save them, as it copies only what the file still leads to.  An
attribute that was deleted, or whose name the file has in its list with a newer
value, is a leak: a crash can leave that.

As long as something else keeps mcells from being freed, such as a `leaves out`
that has no repair, the last two messages have no repair either, even with
`-y`.

So `-p` frees an mcell with the tag of a file in use only if it can tell that
it is left over.

A free list of a BMT page that leads to an mcell with a part of a file is
damaged.  It is ignored as a whole when `fsck_advfs` looks for files, and is
made again.

### A map that can have lost an extent

A damaged entry can leave blocks out of an extent map that still can be read.
They then look like a leak.  Many such maps are never written by the module.
The message is `tag <n> <reason>, and blocks that nothing uses can be from it`,
with one of these reasons:

- `has an extent map without an entry`,
- `has an extent without pages`,
- `has a hole at the end, or two in a row`,
- `has an extent map that starts behind page 0`,
- `has an mcell without extents` or `has a chain of mcells without a page`.

Older volumes can have such maps and be fine.  So this is only reported if there
are blocks that are allocated and that nothing uses.  Then `-p` frees nothing
and exits with 4.  `-y` writes the map as the module would, and frees the
blocks.

When blocks were freed as leaks, the line `Freed <n> blocks that were
allocated, but that nothing used.` follows `<n> repairs written.`

Limit: an entry in the middle of a file can be damaged so that it reads as a
hole.  The file then looks like a sparse one, and `-p` frees the blocks of that
hole.  The line with the number of freed blocks is the only sign.

## Errors and leaks

A line that starts with `[ERR]` is an error.  It can make the file system lose
or mix up data, or stop.

A line that starts with `[LEAK]` is a leak: space, or a file, that nothing
refers to.  A crash can leave these behind, and they do no harm.  Leaks do not
make a volume unclean, unless `--strict` is given.

A file with link count 0, no name and no directory in its attributes
(`parent` 0 in `advfsdb`) was deleted while it was in use, and the system
stopped before it was closed.  This is normal on a volume that was not
unmounted.  A file that was never finished looks the same, as a file gets its
links together with its name.  It is reported as
`[LEAK] file <tag> was deleted while it was in use`.  `-p` and `-y` free it.

A file with link count 0 and no name that still has a directory there was not
deleted: its link count is wrong.  It is reported as `[LEAK] file <tag> has no name`.
`-p` and `-y` give it a name in `lost+found`, also if it is empty.

## The three modes

| | `-n` | `-p` | `-y` |
|-|------|------|------|
| Writes the replayed journal | no | yes | yes |
| Gives leaked space back | no | yes | yes |
| Puts files without a name into `lost+found` | no | yes | yes |
| Repairs errors that lose nothing | no | yes | yes |
| Repairs that can lose something | no | no | yes |

Repairs that lose nothing are, for example, the storage bitmap, free lists,
the checksum of the domain root, its UUID if another volume has the right one,
a damaged copy of it on another volume, a damaged entry of the tag directory
whose file is found, a missing or wrong `.` or `..` in a directory, wrong link
counts, and some damaged headers of the attributes and of extent maps (see
below).  The messages for `.` are `directory <n>: "." is tag <m>` and
`directory <n> has no "."`.

Repairs that can lose something are, for example, removing a name that points
to no file, freeing a tag without a valid mcell, cutting a damaged extent map,
rewriting a damaged header, writing a missing domain root, freeing [a damaged
mcell](#a-broken-chain-of-extent-mcells) that an extent map does not need, and
replacing a copy
of the domain root that is that of another domain.

`-y` is also needed to get back [a file that nothing leads
to](#a-file-that-nothing-leads-to) (with one exception, told there), and to link
[a broken chain of extent mcells](#a-broken-chain-of-extent-mcells).

The entry of a name has the sequence number of the file's tag.  If it does not
fit, either the entry is the name of an older file, or its number is
damaged.  The number is taken as damaged if the file has one link or is a
directory, its attributes name this directory, and it has no other name
anywhere.  `-y` then corrects the number and keeps the name.  The message is
`directory <n>: "<name>" has a wrong sequence number for tag <m> (<a>, the file
has <b>)`.  Else, or if not all directories can be read, `-y` removes the name:
`directory <n>: "<name>" is an older file with tag <m> (sequence <a>, now
<b>)`.  `<a>` and `<b>` are in hexadecimal.

If blocks have several owners, `-y` leaves them to one and gives each of the
others a copy.  It copies the whole run of blocks if there is free space for it
in one piece.  Otherwise it copies only the shared blocks, to wherever there is
space, and a block that is shared with the metadata becomes a hole.

A directory that shares a page with another one is repaired only after the
pages are separated.  As long as `-y` cannot separate some shared blocks, for
example because the map of the file is damaged, it repairs no directory, name
or link count.

If there are not enough free blocks for that, the message is `tag <n>: some of
the blocks <a>-<b> at page <p> have another owner, and there is no space for a
copy`.  That round then repairs no directory, name or link count, because a
page of a directory can also be a block of another file.  A later round tries
again, when leaks may have been freed.  If there is still not enough space in
the last round, `-y` writes nothing, not even the replayed journal, and exits
with 4: `Save the files with -S.`

With `-p`, files without a name get the name `#<tag>` in `lost+found`, and
`lost+found` becomes the directory in their attributes.  If the name is taken,
it is `#<tag>.<n>`.

This is also done for empty files and directories.  They keep their owner,
mode, times, extended attributes and ACLs.  Only these are freed:

- what was deleted while it was in use, or never finished: it has no links and
  no directory in its attributes,
- a symbolic link without its target,
- a directory without any page,
- with `-y`, an empty file whose type was wrong.

A file whose mode has no valid type is an error that needs `-y`.  `-p` then
writes no repair, and does not remove the file even if it has no name.  `-y`
takes it for a file or a directory, going by its content.  If it has no name,
is taken for a file and is empty, `-y` frees it.  This is only for a wrong type:
an empty file with a good type is kept.

With `tag <n>: the record with its attributes has a damaged header`, the type
or the size of this record is damaged, or the size of the extent map in front
of it.  The Linux module can then take a directory for a regular file, and the
names in it are out of reach.  `-p` writes the header again only if the type or
the size of the record is still right and the attributes agree with the rest of
the file:

- the mode has a valid type and no other bits,
- it is a regular file or a directory, and it is a directory exactly if its
  first page says so,
- the size fits its pages exactly,
- it has links, and its times, file number and directory make sense,
- it has no set-id bit, if the header of the record itself is damaged.

Else only `-y` does.  With `-y`, a directory whose `.` is damaged but whose
`..` is right still counts as a directory.  If the header of the record itself
is damaged, the message can have one of these endings:

| Ending | What `-y` does |
|--------|----------------|
| `, and wrong contents: it becomes a file that only root can use` | The owner and group become 0, the mode 0600, for a directory 0700, for the root directory 0755.  The times become 0.  The data is kept.  The size of a file is kept if it fits the pages, else it is that of all pages. |
| `, and says that it is a device: it becomes an empty file` | The file gets mode 0600 and owner and group 0. |
| `, and set-id bits, which are taken away` | Only the set-id bits are removed. |

Check the owner and the mode of these files afterwards.

A file with nothing at the place of the record is from an old volume without
attributes, and nothing is reported.  The same is so for a valid record of
another kind, unless everything else says that it holds the attributes.

With `tag <n>: the record with its extent map has a damaged header`, the type
or the size of that record is damaged.  Before it repairs this, `fsck_advfs`
looks at the extents of all mcells, also of files that no tag leads to.  If
another mcell or the volume itself has one of the blocks of the first mcell of
the map, the map never comes back.  The message is then
`tag <n> has no valid extent record`, and `-y` frees the file.  The other owner
keeps its blocks.  The same message is used if the record behind the header
makes no sense.  If a page of the metadata cannot be read, or mcells name the
same blocks too often to count them all, the message ends with
`, and it is not known whether other files have its blocks`, and there is no
repair.

The message can also end with `, and so has another one with the same blocks`.
Either of the two files can have the right map, so neither is written, and
`fsck_advfs` exits with 4, also with `-y`.  Save the files with `-S`.  It
[copies both](#a-damaged-header-of-an-extent-map), but the contents of a copy
can be wrong.

The message can also end with `, and something else has some of its blocks`.
Then the shared blocks are in the mcells behind the first one.  Nothing is
written to the file, also with `-y`, and `fsck_advfs` exits with 4.  The rest of
the file can be good, but a copy of a shared block could show the contents of
another file to the owner of this one.  Save the file with `-S`.  It
[copies the file](#a-damaged-header-of-an-extent-map), but the contents of the
copy can be wrong.

`-p` repairs an extent map only if also all of this is true:

- the map is at most one run of blocks, in the first mcell, from page 0,
- the number of pages fits the file size,
- the blocks are marked in use in the storage bitmap,
- the type of the file agrees with its contents,
- no block on any volume of the domain is allocated without an owner.

If the map were wrong, the right blocks would be without an owner.  So after a
crash that left such blocks, `-y` is needed.  It is also needed if both headers
are damaged.  It repairs both.  `-n` then shows only the message for the
extent map.

If any volume of the domain has blocks without an owner, the map is never
sure.  The message then ends with `, and it is not sure that the blocks are its
own: only the owner can use it then`.  With `-y` a regular file keeps only the
permission bits of its owner.  The group and all others lose their rights, and
set-id bits are removed.

If the first pass of `-p` finds anything that needs `-y`, or that has no
repair, `-p` repairs nothing.  The same is so if the journal cannot be read or
replayed completely.

`-y` drops a journal that cannot be replayed, and goes on without journal
records that cannot be applied.

A journal cannot be replayed if, for example, it has lost a page that it needs:
see [Where the journal ends](advfs-replay.md#where-the-journal-ends).

## When the volume is written

The journal is replayed and the repairs are made in memory.  The repairs are
made in rounds, and checked again.  After the check, `-p` and `-y` write in two
steps:

1. The replayed journal is written.  Then the journal is marked clean and
   [emptied](advfs-replay.md#the-journal-is-emptied).
2. The check and the repairs are made again, and the repairs are written.

So no repair is on the disk while the journal still has to be replayed.  The
same is so for a journal that `-y` gives up.  If the repairs of the first check
cannot be made again, the message is `the journal was replayed, but the repairs
cannot be made again; run fsck again`, and the exit status is 8.  This also
happens if a read fails after the first step.

Limit: if blocks had several owners, everything is written in one step, because
the replay alone could write to a block of a file.  If that step is
interrupted, the journal can still need replay, and the replay then goes over a
part of the repairs.

Within a step the blocks are written in this order, with a flush after each
part:

1. the copies of shared blocks,
2. what is newly allocated in the storage bitmaps, blocks that were not in
   use, and tags that are freed,
3. new mcells, in places that were free on the disk,
4. the other changes of mcells, which lead to the new ones.  Mcells that are to
   be freed stay, if another BMT page can lead to them or they hold other things
   than further extents.  The rest are freed in this write,
5. the tag directory,
6. the mcells that stayed and are freed,
7. the directories and the other blocks, and the bitmaps as they are to be, so
   also what was freed,
8. the journal.

A new extent map is written to mcells that were free on the disk.  Of the old
mcells behind the first one, only those on its page are used again, as they
change in the same write.  But if all of them are on one BMT page, and the first
mcell already leads to them and keeps its extents, they are all used again.
Then one write changes the chain.  So a file has its old map or its new one if
the run ends half way.

Limit: a run does not use mcells again that it has freed, leaked ones too.  If
the BMT has no other free mcell, the repair that needs one fails and is taken
back, and the exit status is 4.  A later run can use what this one has freed.

So if a run with `-p` ends half way, another run with `-p` can go on.  This has
been tested by ending the program at each write while it made `lost+found`, gave
back leaked blocks and freed a deleted file, with a clean and with a dirty
journal.  It has also been tested while `-p` closed the hole of a directory
whose map goes through several BMT pages.  For `-y` it has been tested for the
separation of the shared blocks of files, also of files with such maps, and for
the repair of a damaged extent map of a file.  It has not been tested for the
blocks of directories or for other repairs.  One state is not like that of a
crash: a new `lost+found` that has no tag yet.  `-p` [gives it its tag
back](#a-file-that-nothing-leads-to).

`SIGHUP`, `SIGINT` and `SIGTERM` wait until a step is written.  Other signals,
a crash or a loss of power do not wait.

If `-p` writes only the replayed journal, it empties it too.  If there are
[deleted files](advfs-replay.md#deleted-files), the journal is then not marked
clean, so that the next mount looks for them.

The journal is not emptied if errors are left and blocks had several owners, or
if its map is damaged.  A run with nothing to replay or repair writes nothing.
If emptying it fails, the message is `the changes are written, but the old
records of the journal cannot be cleared`, and the exit status is 8.

Nothing is written, not even the replayed journal, if:

- the domain cannot be checked,
- a read failed at any time since the volume was opened, even once,
- a loop device has taken the image since it was opened,
- the repairs do not come to an end,
- `-y` has no space for a copy of shared blocks,
- a volume is missing,
- there is not enough memory for the check.  `fsck_advfs` then says
  `Not enough memory.` and exits with 8.

If `-p` finds that more is needed than it may do, it writes the replayed
journal and no repair, unless blocks have several owners.  If the journal could
not be replayed completely, or has to be replayed and has damaged pages, `-p`
writes nothing.

A single repair that fails is taken back.  Errors that have no repair stay.
Unless one of the cases above applies, the other repairs are written, and the
exit status is 4.

With read errors the exit status is 8, in every mode.  A check that finds
nothing wrong, but could not read everything, ends with `NOT KNOWN: not
everything could be read`.  For a loop device the message is `<volume>: the
image is in use by a loop device`, then `writing the changes failed; run fsck
again`, and the exit status is 8.

A journal that could not be replayed counts as an error that is left, unless
the journal is clean after the repair.

The line `The volume was not unmounted: replayed <n> transactions.` is printed
before the check.  It ends with `in memory only` with `-n`, and with `-p` if
pages of the journal are damaged.  Without these words it still does not say
that anything was written.  The same holds for lines that end in `repairing`.

A step is not atomic.  If it is interrupted, part of its changes can be on the
volume.  Run `fsck_advfs` again.

## Several volumes

Name all volumes of the domain on the command line:

```
$ fsck_advfs two1.img two2.img
425 files, 12 directories, 6 other, 15078 of 20480 blocks allocated
CLEAN
```

If a volume is not given to a check or a repair, only the superblock is
checked, nothing is written and the exit status is 8.  The message is
`Volume <n> of the domain was not given.`, or `the first volume of the domain
is missing`.  `-S` without a volume other than the first copies
what it can, reports the files that are not complete, and exits with 4.  It
cannot check the mcells then, and says so.

If the domain root counts more volumes than the volume table has, nothing is
repaired and the exit status is 8:
`the domain has <n> volumes, but only <m> are in the volume table`.

If the checksum of the domain root is wrong, its number of volumes is not
trusted.  It is still not lowered while a tag or an mcell refers to a volume
that was not given: `the domain root has a wrong checksum, and a volume of the
domain was not given`, with exit status 8.  Otherwise `-y` lowers it to the
number in the volume table.  `-p` does not.

Repairs can write the extent maps of files that have extents on several
volumes.  A new `lost+found` is made on volume 1.

## Using the checker from a program

`advfs_check()` in
[`advfs_check.h`](../../lib/userspace/include/advfs_check.h) does the check
and the repairs.  Replay the journal first.  If it was not replayed, the
function repairs nothing, unless `no_journal` is set, and then what is only in
the journal is lost.  Do not commit the repairs if the result has `fatal`,
`nomem`, `missing_vol`, `unstable` or read errors (`nio`): they are
incomplete.  `advfs_dom_discard()` drops them.

## Extended attributes and ACLs

The mcells that hold them belong to the file.  Two kinds of damage are
reported.  Both need `-y`.

| Message | What `-y` does |
|---------|----------------|
| `tag <n>: the list of extended attributes <why>` | Ends the list in front of the bad place.  Attributes behind it are lost. |
| `tag <n>: an extended attribute <why>` | Removes this attribute. |

For the list, `<why>` is one of:

- `has no end`
- `runs in a circle`
- `continues in a cell that cannot exist`
- `continues outside of the BMT`
- `continues on a damaged BMT page`
- `continues in the mcell of another file`
- `continues in an mcell that is in use`

For one attribute, it is one of:

- `is too short`
- `has a wrong length`
- `is cut off`
- `has lost a part of its value`

A read error in the list is reported as a read error, and then nothing is
repaired.  Names and values themselves are not checked.

## Whether a volume can be upgraded

`fsck_advfs -n --upgrade volume` tells whether a volume of version 4, as
`mkfs_advfs` makes it, has something that forbids an upgrade to [version
5](#format-version-5), and whether the [free space](#free-space) is enough.  It
writes nothing.  [`-U`](#upgrading-a-volume-to-version-5) does the upgrade.

```
$ fsck_advfs -n --upgrade a.img
1 file or directory
The upgrade needs 2160 KiB of free space, and 61952 KiB are free
Nothing on this volume forbids the upgrade to version 5.
```

### What is needed first

- The filesystem has one volume.
- The volume was unmounted.  If it is in use, `fsck_advfs` only warns that what
  is reported can be wrong.
- The check finds no errors and no leaks.

If one of these is not so, `fsck_advfs` says so and does not look further:

| Message | What to do |
|---------|------------|
| `A filesystem with several volumes cannot be upgraded.` | It stays version 4, or copy the files to a new volume with [`advfs-migrate`](advfs-migrate.md). |
| `The volume was not unmounted, or its journal is damaged.  Run fsck_advfs -p first.` | Run `fsck_advfs -p`.  If that leaves errors, see [The three modes](#the-three-modes). |
| `The volume has errors or leaks.  Repair it with fsck_advfs first.` | [Repair it](README.md#a-damaged-volume).  The errors and leaks are printed before this line. |

A drive with sectors of more than 4 KiB is refused, too: `The drive has sectors
of more than 4 KiB, where a power cut could destroy both versions.  A new
volume has to be on another drive.`  Only block
devices are looked at for this.  After this message, only the two checks above
for the journal and for errors are still made.  The way out is a new volume, see
below.

### What is refused

Each reason is printed.  The last line is `This volume cannot be upgraded as it
is.`  Before it, a line that starts with `Way out:` says what to do, if the
reasons are not only about quota files:

| Reasons | `Way out:` line |
|---------|-----------------|
| Only about files other than the root directory | `mount the volume, find the files with "find -inum", and replace each with a copy.  "cp" without options leaves out the attributes, which can be what is wrong.  Or make a new volume, and copy all files to it with advfs-migrate.` |
| One or more about the root directory, the volume, the fileset or the drive | `make a new volume, and copy the files to it with advfs-migrate.` |

A file is named by its number, which is its inode number.  On the mounted
volume, `find <mount point> -xdev -inum <n>` finds its names.

The reasons about a file are:

| Message, after `file <n>:` | Meaning |
|----------------------------|---------|
| `the attribute "<name>" has a name that version 5 has no place for` | Version 5 takes `user.`, `trusted.`, `security.` and the two POSIX access lists. |
| `the attribute "<name>" is not a right access list` | |
| `the attribute "<name>" is only for directories` | A default access list on something else. |
| `the attribute "<name>" is too large`, `is there twice`, `is too short`, `has a wrong length`, `is cut off`, `has lost a part of its value` | |
| `its attributes are of an old kind`, `its attributes cannot be read` | |
| `it has flags that are not known here` | |
| `it has a fragment, or something else that is not known here` | |
| `the target of this symbolic link is empty or too long`, `the target of this symbolic link has a zero in it` | |
| `it cannot be read` | |
| `a record that is not known in this place: type <n>, version <n>, <n> bytes`, `a record with a wrong length`, `an extent map of a kind that is not known here`, `pages of another size` | |

The reasons about the volume or the fileset are:

- `This is not version 4 of the format.`
- `The superblock has something that is not known here.`
- `A fileset is being deleted, or a recovery has failed.`
- `The fileset has clones, or is one.`
- `The fileset has no attributes.`, `The fileset is not in a valid state.`,
  `The name of the fileset has no end.`, `The fileset has something that is not
  known here.`, `The fileset has more than one cell.`
- A record as in the last line of the table above, after `metadata of the
  volume, cell <p>.<c>:` or `fileset:`.

The quota files say themselves what to do:

| Message | Meaning |
|---------|---------|
| `/aquota.user: the limits cannot be read: <why>.  Remove or rename the file to go on without them.` (or `/aquota.group`) | The limits in the file are not used then.  The formats `vfsv0` and `vfsv1` are read. |
| `/quota.user: this can have limits in the oldest format, which is not known here.  Convert it with convertquota(8), or rename it to go on without them.` (or `/quota.group`) | A file of this name in the root directory is refused, whatever is in it. |

A volume made by Tru64 UNIX is refused when it is opened: `<volume>: a volume
made by Tru64 UNIX; only "advfs-migrate", ...`.

[`advfs-migrate`](advfs-migrate.md) copies to a volume that is mounted for
writing, so the new volume is not one of version 5.  It does not copy the
extended attributes of a version 3 volume.

### Free space

If nothing else forbids the upgrade, `fsck_advfs` makes the whole plan of the
new metadata, with the code that will write it.  So the space that is needed is
not an estimate.  It is used for:

- the log,
- the records of the files, the folders, the table of files and the extent
  trees,
- the quota files,
- the bitmap of the free space and its summary,
- copies of the header and of the fixed cells.

The contents of files stay where they are.  All new metadata goes into blocks
that are free now.  The blocks of the old metadata do not count as free.

The log has the size that [`mkfs_advfs -x v5`](mkfs_advfs.md#volumes-of-version-5)
gives a volume of this size by default, or the [size given with
`-l`](#size-of-the-log).  It needs a free area in one piece.

`The upgrade needs <n> KiB of free space, and <n> KiB are free` is printed for
every plan.

If the space is not enough, one of these lines follows.  Then comes `This volume
cannot be upgraded as it is.`, and the exit status is 8.  Before that line, `-U`
and `--upgrade` print: `Way out: remove files, or move them to another volume,
until there is enough.  Or make a new volume, and copy the files to it with
advfs-migrate.`

| Message | What to do |
|---------|------------|
| `There is not enough free space: <n> KiB more are needed` | Delete files, or move them to another place.  Then check again. |
| `The log needs <n> KiB in one piece, and the largest free area has <n> KiB` | Use [`-l`](#size-of-the-log).  A second line names the largest log that would fit, if there is one.  Or free space, which does not always leave an area that is large enough. |
| `There is not enough free space` | The same. |

A device that is smaller than its volume is refused, too.  The check reports it
first, as `volume 1 has <n> blocks, but <volume> only <n>`.  The plan has the
message `The device is smaller than its volume` for it.

### Notes

These do not forbid the upgrade.  The quota lines are printed for each of
`/aquota.user` and `/aquota.group` that is in the root directory and can be
read.

| Message | Meaning |
|---------|---------|
| `<n> files and directories` | How many there are. |
| `user <id> will have <n> KiB in <n> files, which is more than a limit` (or `group`) | With the blocks of version 5, this user or group is above a soft or hard limit.  To avoid it, delete or move files, or raise the limit, before the upgrade. |
| `<n> of them will get another number, as version 5 uses those below 16 itself` | The root directory keeps its number. |
| `file <n>: its owner made it immutable or append-only.  In version 5 only root can end that.` | The file has one of the two flags of its owner. |
| `<n> of them have a time with a wrong part of a second, which is 0 for the kernel and will be 0` | |
| `/aquota.user: <n> users have limits, quotas will be on for users` (or `group`, `groups`) | |
| `/aquota.user: no limits, quotas will be off for users` (or `group`, `groups`) | |
| `/aquota.user: the limits of id 0 are left out, it has none in version 5` (or `group`) | |

With `-v`, the check prints every message, and each id with limits is listed:

```
/aquota.user: id <n>: KiB <n> soft, <n> hard, until <n>; files <n> soft, <n> hard, until <n>
/aquota.user: grace for KiB <n> seconds, for files <n>
```

A limit of 0 is no limit.  `until` is the time, in seconds since 1970, at which
a soft limit that is exceeded counts as a hard one.  0 is no time.

### Exit status

| Code | Meaning |
|------|---------|
| 0 | Nothing on the volume forbids the upgrade. |
| 8 | It cannot be upgraded as it is, also for lack of free space, or has version 5 already (`<volume> has version 5 already.`), or cannot be opened.  Also `Not known: not everything could be read.  The device may be failing, copy it first.` and `Not known: there is not enough memory.  Try it on a larger machine.` |
| 16 | `--upgrade` without `-n`, or together with `-p`, `-y`, `-S` or `--strict`, or a wrong `-l`. |

## Upgrading a volume to version 5

`fsck_advfs -U undo-file volume` changes a volume of version 4 to version 5 in
place.  Version 5 is experimental.  Have a backup of the volume.

```
$ fsck_advfs -U /other/a.undo a.img
145 files, 3 directories, 4 other, 1415 of 4096 blocks allocated
CLEAN
152 files and directories
13 of them will get another number, as version 5 uses those below 16 itself
The upgrade needs 2260 KiB of free space, and 21448 KiB are free
The header has copies at byte 196608 and at byte 33488896
The volume has version 5 now.
Mount it read-only first, and look at the files.  Until something writes to it,
"fsck_advfs -R /other/a.undo" makes it version 4 again.  After that only a backup does.
```

Then mount the volume read-only and look at the files.  Mount it for writing
only after that.

### What it needs

The filesystem must have one volume.  If it has several, `-U` refuses, whether
one of them or all are given, with exit status 8:

```
A filesystem with several volumes cannot be upgraded.
Way out: make a new volume, and copy the files to it with advfs-migrate.
The volume was not changed.
```

The volume must be clean and not mounted.  A mounted block device, and an image
that a loop device uses, are refused.  `-U` first checks the volume as
`-n --strict` does, so leaks refuse it, too.  It repairs nothing:

```
The volume was not changed: only one that is clean and unmounted can be upgraded.  Run "fsck_advfs -p" first.
```

`Run "fsck_advfs -p" first.` is printed only if the check found something to
repair, not after read errors or a lack of memory.

Then everything that [`--upgrade`](#whether-a-volume-can-be-upgraded) tells
applies.  Nothing is written to a volume that is refused.

### The undo file

The file must not exist yet.  `-U` never writes over a file.  Keep it on another
volume.  Without it, or the bytes that `-U none` prints, there is no way back.

If the upgrade stops and the volume still has version 4, `-U` clears the copies
of the new header and removes the file again.  The file stays if the copies
could not be cleared.

With `-U none` there is no undo file, and `-R` cannot be used.  Before the
change, `fsck_advfs` prints 96 bytes:

```
There is no undo file.  Keep these 96 bytes.  If the power fails in the moment
of the change and the header is damaged, then they and 416 zeros, written to
byte 131072, make it a volume of version 4 again:
```

Keep them on another volume until the upgrade has finished.  They help only if
the header at byte 131072 is damaged by a power cut during the change.
`-U none` is refused if the superblock holds more than these bytes: `This volume
cannot be upgraded without an undo file: its superblock has more than usual`.

### How it writes

The new metadata goes into blocks that version 4 does not use.  It is read back,
checked, and compared with the old files.  Only then one write of one sector, the
header at byte 131072, makes the volume version 5.  What is left of version 4 is
cleared after that.  The contents of files are not moved.

From the first copy of the new header until the end, the signals of Ctrl-C,
`Ctrl-\`, a closed terminal, a broken pipe and `kill` wait.  `kill -9` does not.

If the upgrade stops, a line `The upgrade stopped at <step>: <why>` is printed,
and then what the volume is now:

| Message | What to do |
|---------|------------|
| `The volume still has version 4, with all its files.` | Remove the cause, then start again. |
| `The volume has version 5, but the upgrade has not finished.  Run "fsck_advfs -p".` | Run `fsck_advfs -p`. |
| `It is not known whether the volume has version 4 or 5 now: "fsck_advfs -n" tells it.` | Run `fsck_advfs -n`. |
| `The volume has version 5, but its check did not end well.  Do not mount or repair it yet: "fsck_advfs -n" checks it again.` | Run `fsck_advfs -n`.  See below. |

After the last of these, with an undo file, `fsck_advfs` goes on: `Until
something writes to it, and a repair does, too, "fsck_advfs -R <file>" makes it
version 4 again.`  Run `-n` first.  If it finds errors, go back with `-R` before
any `-p` or `-y`.

### After a power cut

The volume is in one of these states.  Keep the undo file.

**Still version 4.**  `fsck_advfs -n --upgrade` checks it again.  A copy of the
new header can be left.  `fsck_advfs -p` or `-y` on a volume without errors
clears it, prints `<volume>: what was left of an upgrade to version 5 was
cleared` and exits with 1.  `-n` never clears it.  On a volume of
version 5 it says `<volume> has version 5 already.` instead.  Start the
upgrade again with a new name for the undo file.  Or delete the old file first,
after it is certain that it is not needed.

**Version 5, the upgrade not finished.**  It can only be mounted read-only.
`fsck_advfs -n` says so and exits with 4:

```
NOT CLEAN: the upgrade to version 5 has not finished.  Nothing is damaged, but the volume can only be mounted read-only; "fsck_advfs -p" finishes it
```

`fsck_advfs -p` or `-y` finishes it and prints `<volume>: the upgrade to version
5 was finished.`  The exit status is then 1.  `-R` goes back instead.

**The header at byte 131072 is damaged.**  This takes a drive that does not
write a sector as a whole.  `fsck_advfs -n`, `-p` and `-y` can then refuse the
volume, with exit status 8 and nothing written:
`<volume>: this volume has version 5 of the format, or a newer one, which these
tools do not know; nothing was changed`.  They then name the ways back.  Use
`-R`.  Without the undo file, do what the program says.  Write the 96 bytes and
416 zeros to byte 131072 only if it says so.  If the upgrade had begun to clear
version 4, it names [`fsck_advfs -n
--finish-upgrade`](#writing-the-header-again) instead.

### Size of the log

`-l size` sets the size of the log of version 5.  `size` is in bytes, or in KiB
with `k` or MiB with `m`, as in `-l 16m`.  It is at least 2 MiB, at most
256 MiB, and a multiple of 64 KiB.

It is needed if the free space is enough but no free area is large enough for
the log of the usual size.  A smaller log makes many small changes slower.
`fsck_advfs` never takes a smaller one by itself.  Try `-l` with `--upgrade`
first.

### Going back to version 4

`fsck_advfs -R undo-file volume` makes the volume version 4 again.

```
$ fsck_advfs -R /other/a.undo a.img
The volume has version 4.
```

It works until something writes to the volume of version 5: a writable mount, or
a repair.  A read-only mount does not count.  `fsck_advfs -p` that only finishes
the upgrade does not count either.  `-R` also works after an upgrade that has not
finished, and after a damaged header at byte 131072.  It works, too, if the
sector of this header cannot be read, and can then be repeated after a power
cut.

Everything is compared with the undo file before the first write.  If something
does not fit, `-R` prints `There is no way back: <why>` and `The volume was not
changed.`

| `<why>` | Meaning |
|---------|---------|
| `the volume was mounted to write, or repaired, after the upgrade.  Only a backup leads back` | |
| `something has written to the volume after the upgrade` | A page of the metadata of version 4 has changed. |
| `the superblock is not as the upgrade has left it`, `the first page of the metadata of version 4 is not as the upgrade has left it`, `the old metadata has errors` | |
| `the undo file is not of this volume, or its header has changed since the upgrade`, `the undo file is for a volume of another size` | |
| `this is no good undo file` | |
| `the drive has sectors of more than 4 KiB` | |

On a volume that has version 4 already, `-R` leaves the files as they are and
only clears what was left of the upgrade:

```
The volume has version 4 already, and its files were left as they are
The volume has version 4.
```

The exit status is then 1 if something was cleared, and 0 if nothing was.

After a power cut during `-R`, or after `Not everything could be written.  Do
the same again; the undo file is still needed.`, run the same command again.
`-R` does not remove the undo file.

After `The volume has version 4, but its check did not end well: "fsck_advfs -n"
checks it again.`, run `fsck_advfs -n`.  The exit status is 8.

### Writing the header again

`fsck_advfs --finish-upgrade volume` is for a volume whose header at byte 131072
is damaged, after the upgrade had begun to clear version 4, when the undo file
is lost.  With the undo file, `-R` is better.  `-p` and `-y` never do this.

It takes the header from the copy at byte 196608, writes it as the upgrade did,
and finishes the upgrade.  The header is the same, byte for byte, so `-R` still
works if the undo file is found later.

Run it with `-n` first.  That writes nothing:

```
$ fsck_advfs -n --finish-upgrade a.img
The volume had version 5, without errors, and its header can be written again.
With the undo file, "fsck_advfs -R" is the better way: it goes back to version 4.
If the volume was in use with version 4 after an upgrade that was given up, this
brings back the day of that upgrade, and all changes since then are lost.  Then copy
the volume first, and try "fsck_advfs -S".
$ fsck_advfs --finish-upgrade a.img
The volume has version 5, and its upgrade is finished.
```

Everything is proved before the first write.  If something does not fit, it
prints `The header cannot be written again: <why>` and `The volume was not
changed.`

| `<why>` | Meaning |
|---------|---------|
| `it is not damaged, so "fsck_advfs -p" can finish the upgrade` | |
| `the volume has version 4` | |
| `the copy near it is not one of an upgrade that was not finished`, `the copy near it has something that an upgrade does not write`, `the copy near it is not as an upgrade writes it`, `its two copies are not equal` | The copies of the header cannot be used. |
| `the volume is larger than its device` | |
| `the first page of the metadata of version 4 is still there, so the volume may never have had version 5` | |
| `the identifier of version 4 behind it is not there` | |
| `the log is not the empty one that an upgrade writes` | |
| `the volume has errors with it` | The check of the volume with this header finds something. |

One case cannot be told apart.  An upgrade stopped early, the volume stayed in
use with version 4, and later lost both its superblock and its first page of
metadata.  If all that version 5 looks at is as it was, `--finish-upgrade`
brings back the day of that upgrade.

After a power cut during `--finish-upgrade`, run it again.  If it then says that
the header is not damaged, run `fsck_advfs -p`.  Do the same after `The volume
has version 5, but the upgrade has not finished.  Run "fsck_advfs -p".`  After
`The header could not be written.  Do the same again.`, run the same command.

| Code | Meaning |
|------|---------|
| 0 | With `-n`: the header can be written again. |
| 1 | The volume has version 5, and the upgrade is finished. |
| 8 | It cannot be done, or a read or write failed, or the upgrade has not finished. |
| 16 | Wrong usage. |

### Exit status of -U and -R

| Code | Meaning |
|------|---------|
| 0 | `-R`: the volume had version 4 already, and nothing was cleared. |
| 1 | `-U`: the volume has version 5 now.  `-R`: the volume has version 4. |
| 8 | `-U`: the upgrade was refused, stopped or has not finished, or the check of the new volume did not end well.  Also if the volume has version 5 already.  `-R`: there is no way back, a read or write failed, or the check of the volume did not end well. |
| 16 | Wrong usage. |

## Copying files out

`-S` copies what can be read to a new directory, or to an empty one that
belongs to the user who runs it.  A symbolic link is refused as the target.

Directories are created with mode 0700.  They get their owner, mode, times,
extended attributes and ACLs after everything is copied.  If the copy is
killed, they stay at 0700.

The target directory itself is set to mode 0700 while files are copied.  If
`-S` made it, it gets the owner, mode, times and attributes of the root
directory of the volume at the end.  A target that was there before gets its
old mode back, and nothing from the root directory.  The old mode also comes
back if the root directory or its attributes are lost.

### What is found

Before it copies, `-S` checks the domain as `-n` does, without the messages of
the check.  This finds the files whose extent map
[leaves out an mcell](#a-broken-chain-of-extent-mcells), although the map can
be read.  They are named, and count as problems.  If damage keeps the check
from finding the owners of all blocks, it can name files that lack nothing.
If the check finds errors, `-S` prints their number and exits with 4:
`fsck_advfs finds <n> errors in the volume.  Files that have no message here
can have wrong contents too.`  This is for volumes that are not of Tru64 UNIX.
For those see [Volumes of Tru64 UNIX](#volumes-of-tru64-unix).

- A journal that needs replay is replayed in memory.
- If the tag of the root directory is damaged, the root directory is looked
  for by its mcell.
- Of directories without a name, the outermost one is copied first, so that
  what is in it keeps its place.
- These go to `lost+found` in the target:
  - files without a name, or below a lost directory,
  - files whose tag was cleared, if they were not deleted,
  - files that have lost their attributes but still have blocks,
  - a file or directory whose name exists already in its directory,
  - directories more than 512 levels deep.
- Each file or folder that no directory names is reported:
  `"#<tag>" (tag <n>): its name is lost, the copy is in lost+found`.  This
  counts as a problem, so the exit status is 4.  What is in such a folder keeps
  its name and has no message of its own.
- If the target already has a `lost+found` from the volume, the name is
  `lost+found.1`, `lost+found.2` and so on.
- A file in `lost+found` is named `#<tag>`.  If that name is taken, numbers
  that tell the files apart are added.
- Files that were deleted while in use are not copied.  Other files without a
  name are, also with link count 0.
- A file with a size that is not possible is reported.  The other files are
  still copied.

### A damaged header of an extent map

This is for volumes up to version 4 that are not of Tru64 UNIX.  If the header
of the extent map record of a file or directory is damaged, but the map behind
it makes sense, `-S` copies what the map leads to.  Nothing is changed on the
volume.

Nothing proves that the blocks of a regular file are not those of another file.
So the file is reported, which gives exit status 4:

```
"<name>" (tag <n>): the header of its extent map is damaged, so it can have the contents of another file: only you can read the copy, and it has no extended attributes and flags (it had mode <mode>, owner <uid> and group <gid>)
```

The copy belongs to the user who runs `-S` and has mode 0600.  It does not get
the extended attributes, ACLs and flags of the original.  Look at the contents,
then set mode, owner and group by hand.

A directory is copied only if its `.` names itself.  It gets its attributes as
usual, and is reported with `the header of its extent map is damaged: names can
be missing`.

### Areas that no file has

For a volume that is not of Tru64 UNIX, the check can find areas that are
allocated although no file has them.  `-S` then says:

```
<n> areas of the volume are allocated, but no file has them: files can lack a part.
```

This counts as a problem, and the exit status is 4.  Each file whose extent map
ends before its size is then named:
`its extent map ends at page <p> of <n>, so it can lack a part`.  A file with a
hole at its end can be named too.

A crash while a file was being deleted can leave such areas too.  Then nothing
is missing, and `fsck_advfs -p` frees them.  Look at the named files before you
run `-p`: it ends the evidence.

### What is restored

- Owners are restored only for root.
- Set-user-ID and set-group-ID bits are never restored, and neither is the
  attribute `security.capability`.  The volume can come from a system that is
  not trusted.  The sticky bit is restored,
  and the set-gid bit of directories, which only passes on the group.  If the
  system refuses that bit, the rest of the mode is set and this is reported.
- Of the other extended attributes, only `user.*` and the ACLs
  `system.posix_acl_*` are copied, but not `user.overlay.*`.  All others, such
  as `trusted.*` and the rest of `security.*`, are never restored, also for
  root.  They are counted as attributes that were not copied.
- With a POSIX ACL the group bits of the mode are its mask, the most that
  anybody in the ACL can get, and not the rights of the group.  If the ACL is
  lost, or the target does not take it, the group gets no rights, and this is
  reported.
- Hard links are kept, going by the link count of the file.  If a link cannot
  be made, a copy is made and reported.  The same is so for a second name of a
  regular file whose link count is wrong.
- These attributes and ACLs are copied for files and directories, if the
  target file system takes them.  Those that were not copied are counted and
  reported for each file, with a reason.  The reason for an attribute that is
  never restored is `Operation not permitted`.
- For symbolic links and pipes, extended attributes are not copied but
  reported.  Copying them works on Linux only.
- Device nodes and sockets are left out and reported.
- If the type in the mode is not valid, or is that of a special file that has
  blocks, the content decides: the entry is copied as a file or a directory,
  and this is reported.

### What is reported

Besides the messages about single files, these say that something can be
missing:

| Message | Meaning |
|---------|---------|
| `The journal cannot be used: the last changes can be missing.` | The journal was not replayed. |
| `<n> of <m> pages of the journal are damaged: the last changes can be missing.` | These pages were overwritten. |
| `The journal cannot be used completely: the last changes can be missing.` | Some journal records could not be applied. |
| `BMT page <n> of volume <v> cannot be used: files can be missing.` | The page cannot be read or is damaged. |
| `The BMT of volume <v> <why>: files can be missing.` | The map of the BMT is damaged. |
| `Tag directory page <n> cannot be read: files can be missing.` | Read error. |
| `Tag directory page <n> is damaged: files can be missing.` | The header of the page is wrong. |
| `Nothing in the journal can be read: the last changes can be missing.` | No page of it holds a record that can be read. |
| `The mcells cannot be checked: parts of files can be missing without a message.` | The check of the domain did not come to its end, for example because a volume is missing. |

Some messages about single files:

| Message | Meaning |
|---------|---------|
| `the target of the link is cut off` | The symbolic link was made with a shorter target. |
| `not complete: a file with size <n> and <m> pages of 8 KB is not possible here` | The target refused the size or a position in the file. |
| `the size is lost, the copy has all pages` | The stored size is negative. |
| `its name is lost, the copy is in lost+found` | No directory names the file or folder. |
| `the file is lost` | A name leads to a file that cannot be read. |
| `the file is lost, and so is its name` | A tag in use leads to no file, and no name of it was found. |
| `another name of a directory that is copied already` | The directory is copied once. |
| `not complete: the file <why>` | The map of the file is damaged. |
| `the header of its extent map is damaged, so it can have the contents of another file: ...` | See [above](#a-damaged-header-of-an-extent-map). |
| `the header of its extent map is damaged: names can be missing` | The same for a directory. |
| `not complete: its extent map leaves out a part, and pages of the copy can be wrong` | A file lacks an mcell, or, on Tru64 UNIX, has blocks that another file has too. |
| `its extent map leaves out a part: names can be missing` | The same for a directory. |
| `<n> pages could not be read` | They are holes in the copy. |
| `extended attributes are lost` | The attributes are damaged. |
| `<n> pages behind the end of the file are left out, and they have data: the size can be wrong` | This counts as a problem.  Without data in these pages it is only a note. |

If set-id bits or capabilities were left out, a line says for how many files.
This does not count as a problem.  The last line is
`<n> files copied, <m> problems`.  `, stopped early` is added if the copy
could not be finished, for example because the target is full.

### Volumes of version 5

`-S` also copies the files out of a volume of [format version
5](#format-version-5), which is EXPERIMENTAL.  What is said above holds, with
these differences.  Give all volumes.  Nothing is written to them.

```
$ fsck_advfs -S saved a.img
0 files copied, 0 problems
```

- The log is replayed in memory.
- Files are found by the file directory of their fileset.  Where it is damaged,
  or does not have a file that a folder names, the file is looked for by its
  first cell, which says to whom it belongs.
- If the map of the cell file of a volume is lost, the whole volume is read to
  find its blocks of cells.  This can take long.  A block counts if its magic
  number, its checksum and what it says about its owner and place are right.
  Someone who could write to a file may have made such a block in it, so do
  not trust the copy more than the users of the volume.
- A filesystem with one fileset is copied to the target itself.  With more, each
  fileset gets its own directory in the target, with the name of the fileset,
  or `fileset.<n>` if that name cannot be used or is not known.  `-S` prints
  `Fileset <n>, to <name>:` in front of each.
- Quota files are not copied, so the limits are lost.
- Files with link count 0 were deleted while they were in use.  They are not
  copied.
- Messages have `(file <n>)` in place of `(tag <n>)`, and a file in
  `lost+found` is named after its file number.
- Files are not checked for mcells that their map leaves out, and there is no
  message about [areas that no file has](#areas-that-no-file-has).
- If the check of the volumes finds errors, the line with their number is
  printed once, in front of all filesets.
- A disk that [does not belong to the filesystem any
  more](#format-version-5) is left out, with the same message as for a check.

Volume 1 is always needed.  Without it `-S` says `volume 1 is missing, and
nothing can be found without it` and exits with 8.  Another missing volume is
named, and what can be found without it is copied.  Files that are on the given
volumes only are complete.

These messages say that something can be missing.  Each counts as a problem.

| Message | Meaning |
|---------|---------|
| `The log is damaged (<why>): the last changes can be missing.` | |
| `The log has changes for a volume that was not given.` | |
| `Volume <v> is missing: files can lack a part, or be missing.` | |
| `The table of volumes cannot be used (<why>): volumes can be missing.` | |
| `The map of the cell file of volume <v> is lost: <n> of its blocks were found on the volume, others can be missing.` | Also if the map has a hole, or is larger than the volume. |
| `<n> blocks of volume <v> could not be read, and can be such ones.` | After the line above. |
| `Volume <v> has <n> blocks, but its device only <m>.` | The header is damaged, or the end of the device is missing. |
| `The cells cannot be checked: parts of files can be missing without a message.` | For example because a volume is missing. |
| `Block of cells <n> of volume <v> cannot be used: files can be missing.` | |
| `The directory of filesets cannot be used (<why>): files are looked for by their cells.` | |
| `A block of the directory of filesets cannot be used (<why>): files are looked for by their cells.` | |
| `The file directory of fileset <n> cannot be used (<why>): files are looked for by their cells.` | |
| `The file directory is damaged for the numbers <a> to <b> (<why>): files can be missing.` | Those that have a first cell are still found. |
| `There is no fileset.` | Nothing is copied. |
| `"<name>" (file <n>): left out, its number is too large for this program` | `-S` copies files with numbers of up to 32 bits. |
| `Fileset <n> has numbers up to <m>: files above <k> are left out.` | The same. |
| `"<name>" (file <n>): not complete: the file has lost a part of its extent map (<why>)` | Or `of its cells`. |
| `"<name>" (file <n>): <m> blocks could not be read` | They are holes in the copy.  Those on a missing volume count, too. |

This one is only a note: `"<name>" (file <n>): note: <m> blocks behind the end of
the file are left out`.  A power cut leaves such blocks when data was written,
but not yet the new size.

The exit status is 0 without a problem and 4 with one, also if there is no
fileset.  It is 8 if the copy could not start or was stopped, for example
because volume 1 is missing, a volume has no good header of version 5 or has
features that this program does not know, or the volumes do not belong
together.

## Volumes of Tru64 UNIX

`-S` also copies the files of a domain that Tru64 UNIX made, of the on-disk
versions 2, 3 and 4:

```
$ fsck_advfs -S saved vol1.img vol2.img
```

Volumes of version 1 are read, too.  This is EXPERIMENTAL.  Their layout is not
known, so they are read like version 2, which is a guess.  Look at the contents
of all files.  The exit status is 4.

Support is limited to what was tested.  See
[What was tested](../50_validation/tru64_images.md#what-was-tested).  No
Tru64 system was available.  Do not rely on the copy as the only one: keep the
volumes.

Of `fsck_advfs`, only `-S` reads such volumes.  `-n`, `-p` and `-y` refuse
them and exit with 8.
[`advfs-migrate`](advfs-migrate.md) reads them too.  The other tools that open
volumes refuse them, each with its own exit status:

```
x.img: a volume made by Tru64 UNIX; only "advfs-migrate", which moves its files to a new volume, and "fsck_advfs -S", which saves them, can read it.  Nothing was changed
```

Nothing is written to the volumes.  Give all volumes of the domain.  Volumes
of Tru64 UNIX and others cannot be given together.  A volume whose superblock
is lost is still taken for one of Tru64 UNIX if the first page of its metadata
is there.

What is said under [Copying files out](#copying-files-out) holds, with these
differences:

- Each fileset, clones too, is copied to a directory of its own in the target.
  The directory has the name of the fileset.  If the name cannot be used, is
  taken already, or the target cannot have a file with it, the directory is
  called `fileset.<tag>`.  If that is taken too, a number is added.
- The directory of a fileset gets the owner, mode, times and attributes of the
  root directory of the fileset.  The target keeps its own mode.
- A clone is copied in full.  What it shares with its original needs the space
  a second time.
- Files without a name go to `lost+found` in the directory of their fileset,
  and are reported in the same way.
- If the tag directory of a fileset is lost, its files are found by their
  mcells.  Each file is still copied once, and hard links stay hard links.
- A file whose extent map lost its end is reported as
  `not complete: the file has lost a part of its map`.  The exit status is then
  4.
- On version 3 a file or directory that has a size but no blocks is reported
  too, with `has a size but no blocks: its map is lost, or it is one large
  hole`.  The disk does not show which of the two it is.
- All filesets of a domain together copy at most four times the size of the
  volumes, and each one at most twice the size.  A file beyond that is reported
  as `left out: the files have far more data than the volumes`.
- Before the copy, the maps of the files are compared with the storage bitmap.
  Reported are blocks that belong to more than one file, blocks of files that
  are free in the bitmap, and blocks in use that no file has.  Files that share
  blocks are named, and so is a fileset whose frag file shares blocks.  A
  device can be larger than its volume.
- A fileset whose state is neither that of one in use nor of one being deleted
  is copied, and this is reported.  Only filesets being deleted are left out.
- If the attributes of the root directory of a fileset are lost, its directory
  keeps mode 0700.
- The log is not replayed, so the last changes can be missing or incomplete.
  On version 4 this can be so also after a clean unmount.  It is reported for
  every volume of version 4 that was ever mounted, and for a volume of version
  2 or 3 that was not unmounted.  It is also reported if the attributes of a
  volume are lost.
- Properties become `user.tru64.<name>` attributes.  Those whose name is too
  long for Linux (more than 244 bytes) are lost and reported as
  `extended attributes are lost`.
- ACLs of Tru64 are not in force in the copy.  Other users can have more rights
  than before.  A list is kept as an attribute whose name starts with
  `user.tru64.DEC_ACL`, and `-S` says how many files and directories had one.
  This does not change the exit status.  The lists are not converted: the
  public manuals of Tru64 describe the entries, but differ between the
  versions.  They do not say how a list is stored in the property, and no
  volume with a list was available.
- As for other volumes, device nodes and sockets are left out, and so are
  set-user-ID and set-group-ID bits.

Messages for these volumes include:

| Message | Meaning |
|---------|---------|
| `<volume>: EXPERIMENTAL: a volume of version 1, whose layout is not known.  It is read like version 2, which is a guess: look at the contents of all files.` | Printed for each volume of version 1.  See above. |
| `Volume <n> was not unmounted, and only Tru64 UNIX can replay its log: ...` | The last changes can be missing or incomplete. |
| `The last changes can be in the log of Tru64 UNIX only, also after a clean unmount.  This tool cannot replay it.` | As above.  On version 4 also a clean unmount does not rule it out. |
| `The domain has <n> volumes, but only <m> were given.` | Give all volumes. |
| `Volumes <a> and <b> have the ids of different domains. ...` | The copy goes on.  If the volumes are not of the same domain, the files are wrong: save those of each domain alone. |
| `The directory of the filesets is damaged.` | The filesets are searched for in the metadata. |
| `Fileset <n>: its name and its tag directory are lost.` | Its files are searched for in the metadata. |
| `Fileset "<name>" is a clone, and its original is lost: ...` | Only what the clone has itself is copied. |
| `Fileset <n> has the state <s> and not that of one in use: ...` | Its files can be incomplete. |
| `Volume <n>: <k> KB belong to more than one file.` | See above. |
| `Volume <n>: files have <k> KB that are free in the storage bitmap: ...` | These files can have other data. |
| `Volume <n>: <k> KB are in use, but no file has them: ...` | Files can lack a part, or be missing. |
| `Volume <n>: the storage bitmap cannot be read, ...` | The maps cannot be compared with it. |
| `Fileset "<name>": the frag file has blocks of other files: ...` | Small files and the ends of others can have wrong contents. |

Each of these counts as a problem.  If no
fileset is found, `-S` says `there is no fileset in the domain` and exits with
8.

## Examples

A clean volume:

```
$ fsck_advfs x.img
115 files, 4 directories, 1 other, 448 of 8192 blocks allocated
CLEAN
```

A volume that was not unmounted:

```
$ fsck_advfs c.img
The volume was not unmounted: replayed 2 transactions in memory only.
329 files, 96 directories, 3 other, 1673 of 32768 blocks allocated
CLEAN
```

With `-p`, when the journal was all there was to do:

```
$ fsck_advfs -p c.img
The volume was not unmounted: replayed 2 transactions.
329 files, 96 directories, 3 other, 1673 of 32768 blocks allocated
CLEAN: the journal was replayed, nothing else to fix
```

With `-p`, when more is needed than `-p` may do:

```
$ fsck_advfs -p d.img
The volume was not unmounted: replayed 2 transactions.
[ERR]  volume 1: the header of BMT page 19 is damaged
329 files, 96 directories, 3 other, 1673 of 32768 blocks allocated
NOT CLEAN: some repairs can lose data, so nothing but the journal was repaired.  Use -y to make all of them, or -S first to save the files.
```

A leak:

```
$ fsck_advfs l.img
[LEAK] volume 1: blocks 5000-5000 are allocated, but nothing uses them
115 files, 4 directories, 1 other, 449 of 8192 blocks allocated
CLEAN: 1 leaks, "fsck_advfs -p" frees the space or puts the files in lost+found

$ fsck_advfs -p l.img
[LEAK] volume 1: blocks 5000-5000 are allocated, but nothing uses them: repairing
Checking again after the repairs.
115 files, 4 directories, 1 other, 448 of 8192 blocks allocated
1 repairs written.
Freed 1 blocks that were allocated, but that nothing used.
CLEAN: repaired
```

A file that was deleted while it was in use, on a volume that was not
unmounted:

```
$ fsck_advfs crash.img
The volume was not unmounted: replayed 2 transactions in memory only.
[LEAK] file 3 was deleted while it was in use
330 files, 96 directories, 3 other, 1674 of 32768 blocks allocated
CLEAN: 1 leaks, "fsck_advfs -p" frees the space or puts the files in lost+found

$ fsck_advfs -p crash.img
The volume was not unmounted: replayed 2 transactions.
[LEAK] file 3 was deleted while it was in use: repairing
Checking again after the repairs.
[LEAK] volume 1: BMT page 0 has 1 mcells without owner: repairing
[LEAK] volume 1: blocks 944-944 are allocated, but nothing uses them: repairing
329 files, 96 directories, 3 other, 1673 of 32768 blocks allocated
3 repairs written.
Freed 1 blocks that were allocated, but that nothing used.
CLEAN: repaired
```

A damaged extended attribute:

```
$ fsck_advfs -y a.img
[ERR]  tag 4: an extended attribute has a wrong length: repairing
Checking again after the repairs.
209 files, 6 directories, 3 other, 1463 of 32768 blocks allocated
1 repairs written.
CLEAN: repaired
```

Copying out as a user who is not root.  Tag 7 has a `trusted.` attribute, which
`-S` never copies:

```
$ fsck_advfs -S saved k.img
"d" (tag 7): 1 of 1 extended attributes not copied: Operation not permitted
"node" (tag 312): special file left out (mode 20644, device 10052c)
Set-id bits or capabilities of 1 files were left out.
211 files copied, 2 problems
```

A file without a name:

```
$ fsck_advfs -p n.img
[LEAK] file 3 has no name: repairing
Checking again after the repairs.
115 files, 5 directories, 1 other, 449 of 8192 blocks allocated
1 repairs written.
CLEAN: repaired
```

Damage that needs `-y`:

```
$ fsck_advfs -p b.img
[ERR]  tag 4: wrong file type in mode 30644
[ERR]  volume 1: blocks 128-135 are in use, but marked free: repairing
Checking again after the repairs.
[ERR]  tag 4: wrong file type in mode 30644
115 files, 4 directories, 1 other, 448 of 8192 blocks allocated
NOT CLEAN: some repairs can lose data, so nothing was repaired.  Use -y to make all of them, or -S first to save the files.

$ fsck_advfs -S saved b.img
"readme.txt" (tag 4): the file type is lost, this looks like a file
116 files copied, 1 problems

$ fsck_advfs -y b.img
[ERR]  tag 4: wrong file type in mode 30644: repairing
[ERR]  volume 1: blocks 128-135 are in use, but marked free: repairing
Checking again after the repairs.
115 files, 4 directories, 1 other, 448 of 8192 blocks allocated
2 repairs written.
CLEAN: repaired
```

In the `-p` run, the line that ends in `repairing` was tried in memory only.

Not an AdvFS volume:

```
$ fsck_advfs zero.img
fsck_advfs: zero.img: this is not an AdvFS volume
```

## Exit codes

| Code | Meaning |
|------|---------|
| 0 | Clean.  Also: only leaks, without `--strict`. |
| 1 | Errors or leaks were repaired. |
| 4 | Errors are left.  With `--strict`, also: leaks are left. |
| 8 | Operational error: cannot open, read or write, not an AdvFS volume, a volume of a newer format version, [version 5 cases](#the-last-lines-and-the-exit-status), with `-p` and `-y` a volume that [can have version 5](README.md#a-volume-in-doubt), a volume of the domain is missing, or not enough memory. |
| 16 | Wrong usage. |

`-p` or `-y` exit with 0 if the journal replay was all there was to do, even
though the volume was written.

`--upgrade` has [codes of its own](#whether-a-volume-can-be-upgraded), and so
have [`-U` and `-R`](#exit-status-of--u-and--r) and
[`--finish-upgrade`](#writing-the-header-again).

With `-S`, the codes are:

| Code | Meaning |
|------|---------|
| 0 | No problems.  Set-id bits and capabilities that were left out do not count. |
| 4 | Something is missing or incomplete, was not restored, or could not be checked. |
| 8 | The copy could not start or was stopped: the volume cannot be opened, the target cannot be used or is not empty, the target is full or cannot be written, no fileset is found in a domain of Tru64 UNIX, [a case of version 5](#volumes-of-version-5), or not enough memory. |
| 16 | Wrong usage. |

## Limits

- `-p` and `-y` are refused while another program is changing the volume:
  `<volume>: another program is changing it`.  The exit status is 8.
- A volume that is in use can be checked with `-n`.  The report can then be
  wrong, and `fsck_advfs` says so.  `-p` and `-y` refuse it.  See
  [the limits](README.md#limits) for how this is noticed.
- A volume whose metadata areas overlap is not repaired.  Copy the files out
  with `-S`.
- Domains with more than two volumes have not been tested.
