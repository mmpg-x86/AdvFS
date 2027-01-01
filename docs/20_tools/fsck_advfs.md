# fsck_advfs: check and repair an AdvFS domain

**Audience:** users of AdvFS volumes and developers of the port.
**Source:** [`tools/fsck/main.c`](../../tools/fsck/main.c),
[`lib/userspace/advfs_check.c`](../../lib/userspace/advfs_check.c),
[`lib/userspace/advfs_salvage.c`](../../lib/userspace/advfs_salvage.c),
[`lib/userspace/advfs_t64.c`](../../lib/userspace/advfs_t64.c),
[`lib/userspace/advfs_check_t64.c`](../../lib/userspace/advfs_check_t64.c),
[`lib/userspace/advfs_check_t64_rec.c`](../../lib/userspace/advfs_check_t64_rec.c),
[`lib/userspace/advfs_check_t64_fs.c`](../../lib/userspace/advfs_check_t64_fs.c),
[`lib/userspace/advfs_repair_t64.c`](../../lib/userspace/advfs_repair_t64.c).

---

Read [A damaged volume](README.md#a-damaged-volume) before a repair.

## Synopsis

```
fsck_advfs [-n | -p | -y [--drop-parts]] [-v] [--strict] volume ...
fsck_advfs -S directory volume ...
```

Give all volumes of the domain.  See [Several volumes](#several-volumes).

A volume made by Tru64 UNIX can be checked with `-n`, and its files can be
copied out with `-S`.  `-p` and `-y` write its log to the volume, for example
after a crash, and make [safe repairs](#safe-repairs).  `-y` also
[repairs names](#repairs-of-names).  Other damage is not repaired yet.  Make a
copy of the volume first.  See
[Volumes of Tru64 UNIX](#volumes-of-tru64-unix).

## Options

| Option | Meaning |
|--------|---------|
| `-n` | Check only.  Nothing is written.  This is the default. |
| `-p`, `-a` | Make the repairs that cannot lose anything. |
| `-y`, `--repair` | Make all repairs. |
| `--drop-parts` | With `-y`: free what is left of [files without a start](#a-file-without-its-start), and remove their names.  Their data is gone then.  Only if a plain `-y` has nothing left to repair: else nothing is written and the exit status is 4.  Without `-y` it is wrong usage, and the exit status is 16. |
| `-S dir` | [Copy all files](#copying-files-out) that can be read to `dir`.  The volume is not changed.  Not together with `-p` or `-y`.  `-v` and `--strict` have no effect. |
| `-v` | Print every message.  Without it, at most 20 messages of one kind are printed in a round. |
| `--strict` | Leaks make the volume not clean.  With `-p` and `-y`, these are the leaks that are left after the repairs. |
| `-f` | Accepted and ignored. |

One-letter options can be combined, as in `-fy` or `-nv`.  `-S`, `--repair`
and `--strict` are given on their own.  Two different ones of `-n`, `-p` and
`-y` are refused, together or apart.  `-p` and `-a` are the same.

A volume of [format version 5](README.md#format-version-5) or newer is refused
in every mode, also with `-n` and `-S`, and nothing is changed.  So is a damaged
one that can be of version 5.  The exit status is 8.

This also hits a volume of version 4 that still has a copy of a version 5
superblock in block 24, if the first sector of its superblock is damaged.
`fsck_advfs` cannot tell which of the two is right.  It refuses the volume until
that copy is cleared.  Clear it only if you know that the volume is of version
4.

## What is checked

This and the next sections, up to [Copying files out](#copying-files-out),
are about volumes that are not of Tru64 UNIX.  For those of Tru64 see
[Volumes of Tru64 UNIX](#volumes-of-tru64-unix).

The superblock, the metadata files, the mcells and extent maps, blocks with
several owners, attributes, extended attributes and ACLs, directories and
names, link counts, free lists and the storage bitmap.  A journal that needs
replay is replayed first, in memory.  See
[When the volume is written](#when-the-volume-is-written).

The index and size of each volume are stored in its volume attributes and in
the volume table.  The size is in up to three places: the attributes of the
volume, the first entry of the volume table in its own superblock, and the
table on volume 1.  The size that most places have counts, if at least one of
them is not damaged.  It also has to fit to the device and to the storage
bitmap, and it must not end before blocks that files use.  A size smaller than
what an undamaged place on the volume itself says is never chosen.  If two
such places differ, the one that fits better counts.  A size that is too large
cuts nothing off.

The size is in doubt if only one place has it, it is not that of the device,
and another place has a different possible size.  The message is then
`volume <n>: it is not sure that its size is <m> blocks`.  If no size can be
chosen, it is `volume <n>: nothing tells its size, only that of its device,
<m> blocks`.  In both cases `-p` does not guess.  It repairs nothing and exits
with 4, also at boot.  It only writes a journal that it has to replay.  A
person has to decide.  Look with `-n`, copy the files out with `-S <dir>`, and
then run `-y`, which uses the size in the message.

`-p` and `-y` write the index and size into the attributes and the table.  If
they restore a damaged superblock of a volume other than 1, they also write
them into its own entry.  They also build a damaged entry of the volume table
again, if its volume is given and belongs to the domain.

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

### A wrong place or length of the storage bitmap

The place and the length of the storage bitmap follow from the size of the
volume.  On volume 1 `mkfs_advfs` puts it at 40 percent of the volume, rounded
up to 16 blocks, but not before block 432.  On all other volumes the kernel
module puts it at block 33.  It has one page for each 65472 blocks.

If the record of the bitmap says something else, the message is:

```
volume <v>: the storage bitmap has <n> pages and starts at block <b>, but on a volume of this size it has <m> and starts at block <c>
```

Nothing is written, not even the journal is replayed, and there is no repair.
The exit status is 4, with `-n`, `-p` and `-y`.  A file can have a copy of a
bitmap in its data, so what is at the place proves nothing.  A repair could
overwrite the blocks of a file.

If the sizes that a volume stores differ, a bitmap that fits any of them is
accepted.  On volume 1, `fsck_advfs` then takes the size that the record of the
bitmap fits, if all of this is true:

- a place that is not damaged has this size,
- no file has a block behind it,
- there is no bitmap at the place for the size that it would take otherwise.

On volume 1 a bitmap can also be at the place of a smaller size.  An older
`fsck_advfs` could write a larger size to all places.  This is accepted if the
length fits the size, the blocks there hold a bitmap, there is none at the
place for the size, and no file has these blocks.

Save the files [with `-S`](#copying-files-out), which does not need the bitmap.
It replays the journal in memory, but not its changes to the bitmaps, as the
blocks there can be those of a file.
Do not mount such a volume read-write: the kernel would use the wrong blocks as
the bitmap.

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
| `volume <v>: its entry of the volume table is damaged` | `-p` and `-y` write the entry again.  Only if the copy of the domain root on the volume is good and has the id and the UUID of volume 1. |
| `volume <v>: the superblock of <path> is destroyed, and it can be the wrong disk or an older copy.  "A destroyed superblock" in fsck_advfs.md tells how to go on` | None, nothing is written to any volume and the exit status is 8.  See [A destroyed superblock](#a-destroyed-superblock). |
| `domain root: the magic number is missing` | `-p` and `-y` write the number.  All else in the domain root is good. |
| `domain root: the UUID is not that of the other volumes` | `-p` and `-y` take the UUID from the good copy on another volume.  It comes with a wrong checksum or a damaged domain root.  A damaged domain root needs `-y`. |

A tag is damaged if its entry in the tag directory is not in use, or leads to
no valid mcell, but the first mcell of its file is still there.  This holds
for every file, also for the root directory and the fileset.

- If the entry has another sequence number than the mcell, it is only repaired
  if a directory has the file.  An mcell of a deleted file can still be there.
  This condition does not apply to the root directory and the fileset.
- If two mcells where a file starts have the same tag and sequence number, the
  entry is only repaired if it is
  [clear which is the file](#a-file-that-nothing-leads-to).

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

### A destroyed superblock

The superblock of a volume other than the first is destroyed when neither its
own entry of the volume table nor its copy of the domain root is good.  A good
copy has the id and the UUID of volume 1.  A destroyed superblock is always an
error.  `-p` and `-y` write nothing to any volume, and the exit status is 8.
A superblock that is only damaged in part is repaired as above.

This holds also if the domain root on volume 1 is damaged.  A copy is then good
if it is valid, whatever its id and UUID.  `-n` ends with
`INCOMPLETE: the superblock of a volume is destroyed, see above`, and `-p` and
`-y` with `Nothing repaired: the superblock of a volume is destroyed, see
above.`  The journal is not replayed to the disks.

Nothing on the disk tells for sure which disk it is.  A disk that was taken out
of the domain still has the id of the domain and its index in its RBMT, and
another volume can have got the index since.  An older copy of the right disk
cannot always be told from it.  So you have to decide.

Look at the disk with [`advfsdb`](advfsdb.md) first.  Without `--rw` it writes
nothing.  Give volume 1 first and the disk with `-V`.  `<v>` is the index in the
message.

- `advfsdb -V <disk> <volume 1> domain` shows the id of the domain, as volume 1
  has it.
- `advfsdb -V <disk> -v <v> <volume 1> block 32` is a hex dump of the RBMT of
  the disk.  The id of the domain that the disk has is in the 8 bytes behind
  `28 00 03 00`: two numbers of 4 bytes, the low byte first.  It must be the
  same.
- `advfsdb -V <disk> -v <v> <volume 1> block 32 as bmt` shows the index and the
  size that the disk has, in the record `VD_ATTR`.
- `advfsdb -V <disk> <volume 1> volumes` shows the volume table of volume 1.
  Its entry `<v>` must have the same size.
- `advfsdb -V <disk> <volume 1> names` lists the files.  For files with data on
  volume `<v>`, `stat <file>` must not say `DAMAGED`, and `cat <file>` must show
  what you expect.
- Compare the serial number of the disk with your own notes.

A disk that passes all of this can still be an older copy.  It cannot always be
recognised.

If you know that it is the right disk, do the following.  **With the wrong disk
or an older copy, these steps overwrite 8 KiB of it, and files can be
damaged.**

1. Make copies of all volumes.  Do steps 2 to 4 on the copies.
2. Copy the superblock of volume 1 to volume `<v>`:

   ```
   dd if=<volume 1> of=<volume> bs=8192 skip=16 seek=16 count=1 conv=notrunc
   ```

3. Run `fsck_advfs -y` with all volumes.  It says
   `volume <v>: its entry of the volume table is damaged: repairing` and writes
   the volume's own entry.
4. Look at the result, with `fsck_advfs` and at the files.
5. Only then do steps 2 and 3 on the disks.

### A file that nothing leads to

A file can still be there although its tag does not lead to it, and the tag
cannot be repaired as above.  This is an error, not a leak.  `-p` reports it,
writes no repair and exits with 4, except where the table or the text below it
says otherwise.  It does not free the mcells or blocks of such a file.  `-y`
gives the file its tag back, or a new one if the tag is that of another file or
of several.  A file without a name then gets one in `lost+found`.

An mcell that nothing leads to is no leak while a directory has a name for its
tag, and that tag is not in use.  A directory that nothing leads to counts too,
and so does a name with another sequence number.  This holds only for a name
that can be read, and for a tag that the tag directory has a place for, as
below.

A file can have two first mcells with the same tag and sequence number.  If
they are the same byte for byte, the first one is the file.  If they differ,
the tag of another file leads to one of them, and that file has no other first
mcell, then the other one is the file.

| Message | What `-y` does |
|---------|----------------|
| `tag <n> does not lead to its file, which has no name and starts at mcell <p>.<c> on volume <v>` | Points the tag to this mcell.  `-p` does this too in the case below. |
| `tag <n> does not lead to its file, which has a name and starts at mcell <p>.<c> on volume <v>` | Points the tag to this mcell.  `-p` does this too. |
| `volume <v>: mcell <p>.<c> has a file with tag <n>, but the tag does not lead to it` | Gives the file tag `<n>` again if nothing else uses it and no other mcell starts a file with it, and a new tag otherwise. |
| `tag <n>: its mcell <p>.<c> on volume <v> has the tag <m>` | Writes `<n>` into the mcell, if everything else shows that it is that of file `<n>`.  For an empty file see below. |
| `tag <n>: its mcell <p>.<c> on volume <v> has the tag <m>, and it is not known which file it belongs to` | Nothing.  See below. |
| `volume <v>: mcell <p>.<c> has a part of file <n>, which has a name, but its tag and its first mcell are lost` | Keeps these mcells and their blocks.  See [A file without its start](#a-file-without-its-start). |
| `volume <v>: mcell <p>.<c> has a part of file <n>, which can have a name in a directory that is damaged` | Frees the mcells.  `-p` writes no repair. |
| `volume <v>: mcell <p>.<c> has a part of file <n>, which has a name, but there is no place for its tag` | Frees the mcells and removes the name.  `-p` writes no repair. |
| `tag <n> is free with sequence <x>, but something of a file with sequence <y> is left` | Gives the free tag the sequence number `<y>`.  See below. |

The exception is a directory that is not damaged and is empty, or has only
names of the form `#<tag>`, when its tag is free.  A run that ends half way can
leave a new `lost+found` like that.  `-p` gives it its tag back, and it gets a
name `#<tag>` in a new `lost+found`.

The mcell can also be a copy of that of file `<m>`, which has overwritten it.
Then file `<n>` is lost.  `-y` frees its tag, with `tag <n> has no valid mcell`,
and removes its name, if the file has no later mcells.  File `<m>` does not
change, and no copy of it is made.

In the case of `its tag and its first mcell are lost`, the start of the file is
lost.  The rest is kept.  See
[A file without its start](#a-file-without-its-start).

The tag of such a file is free.  A new file must not get the same tag with the
same sequence number, as it would be opened under the old name.  So
`fsck_advfs` raises the sequence number of the free tag if it is lower.  This
repair loses nothing, but `-p` does not write it here, because of the other
error.

Limit: the sequence number of a tag has 15 bits.  The module goes on from 7fff
to the start again.  So after up to 32,768 new files in the same tag, a kept
name can open another file.  Finish the repair soon.

Limit: if a directory is damaged so that not all names can be read, its names
are lost for good.  `-y` then frees later mcells of a file that can have had
such a name, and exits with 1 if nothing else is left.  `-p` frees none.  The
same is so for a tag number that the tag directory has no place for, although
the name can be read.

Limit: if the tag is in use and leads to a first mcell that is destroyed, `-y`
frees the tag, and says `tag <n> has no valid mcell`.  Then the file counts as
[one without its start](#a-file-without-its-start): its later mcells and its
name are kept, and the exit status is 4.  If it has no later mcells, the name is
removed too.

It is not known which file the mcell belongs to if

- the attributes name a third file,
- the next mcell of the map has another tag,
- something else has the same blocks,
- one of its blocks is free in the storage bitmap,
- the owners of all blocks cannot be found out,
- or file `<m>` cannot be checked: its mcell cannot be read or has another tag,
  or its tag is free, no other first mcell of it is found, and a name still
  leads to it or this run has freed it.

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

Nothing is left to keep of a file without a name if it was deleted, if it has
no blocks and no attributes, or if others use all its blocks.  Another file does
not count for that if some of its blocks have several owners: its map can be
wrong.  The mcells of a file of which nothing is left are leaks.
If its tag is still in use, that is an error which needs `-y`:
`tag <n> leads to no file, and nothing is left of the one that it had`.  A file
with a damaged extent map is kept, unless it was deleted.

### A file without its start

The tag and the first mcell of a file can be destroyed while its name and later
mcells are still there.  In every mode `fsck_advfs` says then:

```
volume <v>: mcell <p>.<c> has a part of file <n>, which has a name, but its tag and its first mcell are lost
        file <n>: pages <a>-<b> are in blocks <c>-<d> of volume <v>
directory <d>: "<name>" is tag <n>, which does not lead to its file, but there are mcells of it
```

The second line comes once for each run of blocks of the file.  After 20 of
them, the rest is printed only with `-v`.  A line can have these endings, also
several of them, in this order:

| Ending | Meaning |
|--------|---------|
| `, but it can be fewer` | Nothing tells where the run ends.  All blocks that follow, are in use and that no other mcell has are kept and listed with it.  Some of them can be something else.  If something else has blocks in the middle, these are left out and the rest comes on a line of its own. |
| `, and it is not known if more follow` | The same, but there is no such block behind the first one, or the storage bitmap cannot be read.  In that case nothing is freed. |
| `, and some of these blocks can be of something else, too` | Another mcell or file has some of them, or can have them. |
| `, or they are of file <m>, whose map went on there` | The map of file `<m>` was cut in front of this mcell.  So the mcell may have got a wrong tag, and the pages can be those of file `<m>`. |

The last one is known only in the run that cuts the map.  So read the output of
the first `-y`: a later run no longer says it.  In general a listed page can
belong to another file if the tag number in an mcell was damaged.  So look at
the contents before you use them.

At the end comes this, or the number of such files if there are several:

```
File <n> has a name, but its start is lost.  The rest is kept, as it can be the only copy.  "A file without its start" in fsck_advfs.md tells how to save it and how to go on.
```

The mcells and their blocks are kept, and other files are not affected.  `-p`
writes no repair.  `-y` repairs everything else, and exits with 4, also in every
later run.  The module cannot open or delete such a name: it reports damage
(`EUCLEAN`), so `rm` does not help.  `-S` leaves the file out.  The first mcell
had the size and the attributes of the file, so these are lost.  Pages that are
not in the list are lost too.

What to do:

1. Keep a copy of each volume.  Or at least copy the other files out with `-S`.
2. Run `fsck_advfs -y -v` with all volumes.  It makes all other repairs and
   frees nothing of these parts.  Keep the output of this first `-y` in a file
   on another disk, and read the list.  No later run can tell all of it again.

   ```
   $ fsck_advfs -y -v <volumes> > /other/disk/first-y.txt
   ```
3. Look for the file in a backup.  The name is in the message.
4. If there is none, copy the listed pages into a new file, one for each lost
   file.  A page and a block have 8192 bytes each.  Use one `dd` for each line,
   with the volume that the line names:

   ```
   $ dd if=<volume> of=part bs=8192 skip=<c> seek=<a> count=<d-c+1> conv=notrunc
   ```

   The size of the file is not known.  So the last page can have old bytes
   behind the end of the file.  Look at what is in the pages, above all on lines
   with one of the endings above.
5. Then run `fsck_advfs -y --drop-parts` with all volumes.  It frees all such
   parts of all files of the domain and removes their names.  For each file it
   says
   `volume <v>: mcell <p>.<c> has a part of file <n>, which has lost its start, and is not wanted`.
   Before it frees them, it lists their pages and blocks again, in the same
   lines as above, and then says
   `These blocks of file <n> become free if nothing else uses them.  Only the first run with -y could tell if they can be of another file.`
   The first `-y` can have repaired the other file.  Then nothing on the volume
   shows the doubt any more.  The data is gone then.  The volume ends clean if
   nothing else is wrong.

`--drop-parts` works only if a plain `-y` has nothing left to repair, and the
journal needs no replay.  Otherwise it writes nothing, exits with 4 and says:

```
NOT CLEAN: something else needs a repair first, so nothing was written.  Run fsck_advfs -y without --drop-parts, and read what it says about parts of files: that is what --drop-parts frees.
```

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
and the blocks of the mcell are not allocated, it is a leak, which `-p` frees,
except in [these cases](#blocks-marked-free-and-blocks-that-nothing-uses).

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
pages, no option repairs that, and nothing of the file is freed.  See
[An mcell that fits nowhere](#an-mcell-that-fits-nowhere).  This is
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

### An mcell that fits nowhere

Sometimes `tag <n>: its extent map leaves out mcell <p>.<c>` stays after `-y`,
and the exit status is 4.  `-y` then also says, on one line:

```
An mcell with the tag of file <n> fits nowhere in the extent map of that file.
Either a power cut has left it over, or it is a lost part of the map of this
file, or of another one if its tag is damaged.  Nothing tells which, so nothing
is freed that could belong to a file.  Delete no file yet: "An mcell that fits
nowhere" in fsck_advfs.md tells how to go on.
```

The tag of the mcell says which file it belongs to, but the tag can be the
damaged part.  Then file `<n>` can be whole, while the pages belong to another
file.  `fsck_advfs` cannot tell.  **To delete file `<n>` and run `fsck_advfs
-p` can then destroy pages of the other file for good.**

All other repairs are written, but leaks are not reported or freed.  `-p` keeps
ending with 4, also at boot.  Only one file is named.  There can be more, each
with its `leaves out` line.

Do these steps in this order:

1. Copy all files out, [with `-S`](#copying-files-out) or from a read-only
   mount, and keep that copy.  If there is room, keep an image of the volumes
   too: only that still has the lost pages.
2. Check file `<n>`, every other file that an `[ERR]` line of the first `-y` or
   of `fsck_advfs -n` names, and as many of the other files as you have a
   backup for.  The first `-y` can have repaired what told of the other file.
   `advfsdb <volume> names <n>` shows the path of file `<n>`.  A file that is
   too short, or has zeros where the backup has data, can be the one that lost
   the pages.
3. The safe way on is to make a new file system and copy the files to it.  Take
   a damaged file from the backup.
4. Keep the volume only if all files have been found good, or have been
   restored from a backup.  Then copy file `<n>` to a new file, delete the
   original with all its names, unmount, and run `fsck_advfs -p`.  This frees
   the mcell and its blocks for good, whichever file they belonged to.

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
hole, except in
[these cases](#blocks-marked-free-and-blocks-that-nothing-uses).  The
line with the number of freed blocks is the only sign.  Nothing tells such an
entry from a punched hole: a crash while many pieces of a file were freed can
leave one piece allocated that fits the hole exactly.  Directories are an
exception, as they never have a hole.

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
| Gives leaked space back | no | yes, but see below | yes |
| Puts files without a name into `lost+found` | no | yes | yes |
| Repairs errors that lose nothing | no | yes | yes |
| Repairs that can lose something | no | no | yes |

`-p` does not free leaked blocks, and does not repair the storage bitmap, if
a file or directory can
lack the right blocks, and other blocks have no owner: see
[Blocks marked free, and blocks that nothing uses](#blocks-marked-free-and-blocks-that-nothing-uses).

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

Where `-y` has cut a damaged extent map of a regular file, it says at the end of
the check what the file lacks, in pages of 8 KiB counted from 0:
`tag <n>: what it had in pages <a>-<b> is lost, and they read as zeros`, or
`tag <n>: its pages <a>-<b> can have wrong contents`, as the damaged entry also
tells where the run of blocks in front of it ends.  If the size of the file was
negative, the message is `tag <n>: what it had from page <a> on is lost, and
its size is not known`.  A range of lost pages includes a hole in front of the
damaged entry, so it can be larger than the loss.  After about 20 lines about
lost pages of one file, further ranges are joined: `tag <n>: what it had in
parts of the pages <a>-<b> is lost, and they read as zeros`.  After 20 lines
about wrong contents of one file, one line says `tag <n>: pages in front of
other lost ones can have wrong contents, too`.  These lines are only there if
the repairs are written: if `-y` ends with `this damage cannot be repaired.
Nothing was written`, it names no lost pages.  The lines do not change the exit
status: the volume can be `CLEAN: repaired` although a file has lost data.
Restore such files from a backup.  To keep what can still be read, save the
files with [`-S`](#copying-files-out) before you use `-y`.

`-y` is also needed to get back [a file that nothing leads
to](#a-file-that-nothing-leads-to) (with one exception, told there), and to link
[a broken chain of extent mcells](#a-broken-chain-of-extent-mcells).

If blocks have several owners, `-y` leaves them to one and gives each of the
others a copy.  It copies the whole run of blocks if there is free space for it
in one piece.  Otherwise it copies only the shared blocks, to wherever there is
space.  No file can have the blocks 0 to 32, which hold the superblock and the
first page of the RBMT.  A page that leads to one of them always becomes a
hole, and then only the shared blocks of its run are copied.  The message is
`tag <n>: pages <a>-<b> led to blocks that no file can have, and read as zeros
now`.  Of every other block that is shared with the metadata the file gets a
copy, because the damaged map can be that of the metadata, and the block that
of the file.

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

A symbolic link whose map is damaged only looks as if it had no target, and a
directory can have no pages because of its damaged map.  These get a name in
`lost+found` too, and `-p` then exits with 4.  `-y` then frees such a link, with
`symlink <n> has lost its target`.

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
keeps its blocks.  If the size of the volume was damaged too, and one of the
places that store it has a size that ends before the shared block, that block
may not belong to the volume at all.  The message then ends with
`, and something else has some of its blocks, but these can be behind the end of
the volume`, and there is no repair for this file.  The first message is also
used if the record behind the header makes no sense.  If a page of the metadata
cannot be read, or mcells name the same blocks too often to count them all, the
message ends with `, and it is not known whether other files have its blocks`,
and there is no repair.

`-y` does not free the file in two cases.  No option repairs them, the exit
status is 4, and the file is kept:

- `tag <n> has no valid extent record, but other mcells have more of its map`:
  other mcells of the file still have blocks of it.
- `tag <n>: the record with its extent map has <k> extents, but there is only
  room for 2`, if the entries can be old ones.

The second message has a repair if only one number can be right.  `-y` writes it
then, and `-p` repairs nothing and exits with 4:

- 1, if the first entry has no blocks.  This needs a file without other mcells
  of its map.
- 2, if the first entry leads to blocks, all blocks of both are marked as used,
  and nothing else has them.  Without other mcells the second entry is the end
  of the map, so it has no blocks.  If another mcell goes on with the map, the
  second entry has to lead to blocks, and its page has to come before the first
  one of that mcell.  And if the block behind those of the first entry is marked
  as used without an owner, the second entry can be an old one.

If there are other mcells of the map, but the first one does not lead to them,
no number is right for sure.

If the first entry is not for page 0, more than the number is damaged.  Then the
file is treated as one without a valid extent record.

With several volumes the first mcell of a file can have no extents, and only
lead to the next one.  A damaged header of such a record is repaired like the
others.

While a place has a smaller size of a volume than the one that is used, the
repairs of the superblock and of the volume attributes wait for the others, with
`: this waits for the other repairs`.  So does the copy of the domain root on a
volume other than 1, as its size entry is written with it.  If no file needs the
smaller size, they follow in a round that starts with `Checking again, and
repairing the sizes of the volumes.`  If a file needs it, as above, `-y` makes
all other repairs, says `What the volumes say about their sizes was not
repaired: with the larger one, the next run would free a file.` and exits with
4.  A further `-y` changes nothing.  The storage bitmap of such a volume is not
repaired either if it is at its right place but has been erased, and ends
behind the smaller size: the page there does not have the files of the volume
itself as in use.  The place can be the one of a wrong size, and a repair would
make that size look right.  The next run would then rule out the smaller size,
and free the file.  No blocks are allocated on this
volume either, so files that share blocks keep doing so.  The message then has a
second line, `The storage bitmap was not repaired either: it does not seem to be
where the volume says.`  A volume whose copy of the domain root was
left out cannot be mounted until the size is settled.  A size that cannot be
that of the volume does not count as a smaller one: one that ends before two
files of the volume itself, or before its storage bitmap if that is really
there.

`-S` does not get the contents of the file with the damaged header: the copy
reads as zeros, with `not complete: the file has no valid extent record`.  To
settle it, first make a copy of all volumes.

- If only the type of the record is wrong, write it again.  It is 1 for an
  extent map.  `advfsdb <volume> tag <n>` shows the mcell `<p>.<c>` of the file,
  and `advfsdb <volume> volumes` where the BMT is.  The byte is at offset
  42 + 292 * `<c>` in page `<p>` of the BMT: `advfsdb --rw <volume> poke <block>
  <offset> 01`.  For another volume than 1 give `-v <v>` and `-V`.  Look at the
  extents with `advfsdb <volume> stat "#<n>"`, then run `-y`.  On test images
  the file had its map again, the other owner of the block got a copy, and the
  sizes were repaired.  If more than the type is damaged, the file can get wrong
  contents this way.
- Making the sizes equal by hand loses data while the header is damaged.  With
  the larger size in all places, `-y` frees the file.  With the smaller size,
  `-y` cuts off what is behind it, from this file and from the other owner of
  the block.  Copies that `-y` made of shared blocks while the sizes differed
  can be behind the smaller size, and are cut off with it too.  Do the latter
  only if the smaller size is known to be right.

The message can also end with `, and so has another one with the same blocks`.
Either of the two files can have the right map, so neither is written, and
`fsck_advfs` exits with 4, also with `-y`.  Save the files with `-S`.  It cannot
copy the contents of these two.

The message can also end with `, and something else has some of its blocks`.
Then the shared blocks are in the mcells behind the first one.  Nothing is
written to the file, also with `-y`, and `fsck_advfs` exits with 4.  The rest of
the file can be good, but a copy of a shared block could show the contents of
another file to the owner of this one.  Save the files with `-S`.  It cannot
copy the contents of this one.

`tag <n>: the record with its extent map has a damaged header and no extents,
but the rest of the map does not start at page 0`: a map always starts at page
0, so the first pages of the file are lost.  The file stays as it is, also with
`-y`, and `fsck_advfs` exits with 4.  Save the files with `-S`.  As above, it
does not get the contents of this one: the copy reads as zeros.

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

### Blocks marked free, and blocks that nothing uses

The map of a file or directory can lead to blocks that the storage bitmap
marks as free.  If the same domain also has blocks that are allocated and that
nothing uses, the map can lead to a wrong place.  One wrong word in the map is
enough for that.  Then the blocks without an owner are the real ones of the
file.  Nothing tells this from a damaged bitmap together with a leak.

Two more cases are treated in the same way:

- The map leads to blocks that `mkfs_advfs` set aside and never gives to a
  file.  It sets more space aside on volume 1 than it uses: around the storage
  bitmap, and behind the tag directory and the root directory.  Unused blocks
  there are not reported as leaks.
- A directory has a hole, or its map ends before its size.  A directory never
  has a hole, so the blocks with the missing names can be those without an
  owner.

So in all three cases `-p` repairs nothing if the domain also has blocks
without an owner, and exits with 4.  As with other repairs that need `-y`, it
still writes a journal that it has replayed.  `-n` exits with 4, too.  `-y`
names each such file or directory, and then repairs as it would without this
rule: it marks blocks that are marked free as used, closes the hole of a
directory, and frees the blocks without an owner.  The messages are:

```
tag <n>: blocks <a>-<b> of volume <v>, for its page <p>, are marked free: its data can be in blocks that nothing uses
tag <n>: blocks <a>-<b> of volume <v>, for its page <p>, are set aside by mkfs: its data can be in blocks that nothing uses
directory <n> lacks pages: they can be in blocks that nothing uses
```

With `-y` these lines are all printed.  `-n` prints only 20 of one kind without
`-v`.  Do this:

1. Run `fsck_advfs -n -v`.
2. Copy the files out [with `-S`](#copying-files-out), and look at what each
   named file has at the named page.  A page is 8 KiB, counted from 0.  For a
   directory, look for names that are missing.
3. If that is wrong, look with `advfsdb <volume> block <b>` at the blocks of
   the lines `blocks <a>-<b> are allocated, but nothing uses them`, and copy
   them before you run `-y`.

`-y` does not write over these blocks when it frees them.  But they are free
then: later writes can, and so can `-y` itself if it needs new blocks, for
example for `lost+found`.

Without blocks that have no owner, or without one of the three cases, `-p`
repairs as before.  It then also closes the hole of a directory.

Limits:

- If some of the space that `mkfs_advfs` set aside is marked free, the bitmap
  was probably made new, and files can have that space.  The same is so if
  more than two files have some of it.  `fsck_advfs` then does not treat a map
  that leads there as wrong.
- After `-y`, a file that leads into the space set aside still does.  If a
  later crash leaves blocks without an owner, `-p` refuses again, and `-y` is
  needed.  Copy the file to a new one, or delete it.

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
- the storage bitmap has
  [a wrong place or length](#a-wrong-place-or-length-of-the-storage-bitmap),
- a read failed at any time since the volume was opened, even once,
- a loop device has taken the image since it was opened,
- the repairs do not come to an end,
- `-y` has no space for a copy of shared blocks,
- a file needs the smaller size of a volume, and after the other repairs
  something in use would be behind the size that the next run uses, or there
  would be no smaller size in front of the first block that the file shares,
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

After a failed flush, the program tells the system to forget the pages that it
keeps in memory, so that the next run reads what the disk has.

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

On a volume whose storage bitmap has
[a wrong place or length](#a-wrong-place-or-length-of-the-storage-bitmap),
`-S` reads the wrong blocks as the bitmap.  Messages about the bitmap and about
blocks without an owner can come from this.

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
- If the target already has a `lost+found` from the volume, the name is
  `lost+found.1`, `lost+found.2` and so on.
- A file in `lost+found` is named `#<tag>`.  If that name is taken, numbers
  that tell the files apart are added.
- Files that were deleted while in use are not copied.  Other files without a
  name are, also with link count 0.
- A file with a size that is not possible is reported.  The other files are
  still copied.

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
is missing, and `fsck_advfs -p` frees them, except in
[these cases](#blocks-marked-free-and-blocks-that-nothing-uses).
Look at the named files before you run `-p`: it ends the evidence.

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
| `not complete: a file with size <n> and <m> pages is not possible here` | The target refused the size or a position in the file. |
| `the size is lost, the copy has all pages` | The stored size is negative. |
| `the file is lost` | A name leads to a file that cannot be read. |
| `the file is lost, and so is its name` | A tag in use leads to no file, and no name of it was found. |
| `another name of a directory that is copied already` | The directory is copied once. |
| `not complete: the file <why>` | The map of the file is damaged. |
| `not complete: its extent map leaves out a part, and pages of the copy can be wrong` | A file lacks an mcell, or, on Tru64 UNIX, has blocks that another file has too. |
| `its extent map leaves out a part: names can be missing` | The same for a directory. |
| `<n> pages could not be read` | They are holes in the copy. |
| `extended attributes are lost` | The attributes are damaged. |
| `<n> pages behind the end of the file are left out, and they have data: the size can be wrong` | This counts as a problem.  Without data in these pages it is only a note. |

If set-id bits or capabilities were left out, a line says for how many files.
This does not count as a problem.  The last line is
`<n> files copied, <m> problems`.  `, stopped early` is added if the copy
could not be finished, for example because the target is full.

## Volumes of Tru64 UNIX

`fsck_advfs` checks (`-n`) and copies out (`-S`) domains that Tru64 UNIX made,
of the on-disk versions 2, 3 and 4.  With `-p` and `-y` it can also
[write the log](#writing-the-log--p-and--y) of a domain of version 3 or 4 that
has one volume and no clones, and make [safe repairs](#safe-repairs) on it.
`-y` also [repairs errors in names](#repairs-of-names).  Other damage is not
repaired yet.

**Make a copy of each volume before you use `-p` or `-y`.**

```
$ fsck_advfs -n vol1.img vol2.img
$ fsck_advfs -S saved vol1.img vol2.img
$ fsck_advfs -p copy.img
```

Support is limited to what was tested.  See
[What was tested](../50_validation/tru64_images.md#what-was-tested).  No
Tru64 system was available.  Do not rely on the copy as the only one: keep the
volumes.

[`advfs-migrate`](advfs-migrate.md) reads them too, and
[`advfsdb`](advfsdb.md#volumes-made-by-tru64-unix) shows what is on them.  It
refuses `--rw` and some of its commands.
[`advfs-replay`](advfs-replay.md#volumes-made-by-tru64-unix) shows their log, and
refuses its other commands.  The other tools that open volumes refuse them, each
with its own exit status:

```
x.img: a volume made by Tru64 UNIX; only "fsck_advfs", which checks it and saves its files, "advfs-migrate", which moves them to a new volume, and "advfsdb" without --rw, which shows it, can use it.  Nothing was changed
```

Neither `-n` nor `-S` writes to the volumes.  Give all volumes of the domain.
Volumes of Tru64 UNIX and others cannot be given together.  A volume whose
superblock is lost is still taken for one of Tru64 UNIX if the first page of its
metadata is there.

### The check

```
$ fsck_advfs -n vol1.img vol2.img
```

`-n` is the default.  Nothing is written to the volumes.  Give all volumes of
the domain in one command.  `-v` and `--strict` work as for other volumes.

The check first applies the log in memory, as Tru64 does when it recovers, and
then looks at the result.  So changes that are only in the log are not
reported as damage.  It looks at:

- the superblock, the log and the storage bitmap, also compared with the
  blocks that the files have,
- the tables of mcells (RBMT and BMT): each mcell is in the free list of its
  page or in the chains of one file,
- the records in the mcells: a known type, the right size, and values that fit,
- the tag directories with their lists of free tags,
- the extent maps and the number of mcells that they say they have,
- the attributes of the files, the names, the link counts and the targets of
  symbolic links,
- the directories and their indexes,
- the frags and their free lists,
- the quota files, compared with what the files use.

The contents of files are not checked.

A clean volume:

```
$ fsck_advfs -n v4-basic.img
1 filesets, 15 files, 20 of 56 mcells in use
CLEAN
```

The second line from the end counts the tags in use in all filesets, so also
directories and files that the file system keeps for itself.

A copy of this volume where one name was removed from a directory:

```
$ fsck_advfs -n damaged.img
[ERR]  Fileset "basic": no name leads to tag 11, a file in directory 8.
1 filesets, 15 files, 20 of 56 mcells in use
NOT CLEAN: 1 errors, 0 leaks
```

A volume that was not unmounted:

```
$ fsck_advfs -n v4-dirtylog.img
The domain was not unmounted.  The last changes of 1 pages are taken from the log.
[LEAK] Fileset "dirty": user 3 has 0 files with 0 blocks, but the quota file says 1 with 12304.
[LEAK] Fileset "dirty": user 7 has 1 files with 2 blocks, but the quota file says 0 with 0.
[LEAK] Fileset "dirty": user 8 has 1 files with 16 blocks, but the quota file says 0 with 0.
[LEAK] Fileset "dirty": user 9 has 1 files with 12304 blocks, but the quota file says 0 with 0.
[LEAK] Fileset "dirty": user 100 has 1 files with 16 blocks, but the quota file says 3 with 34.
1 filesets, 15 files, 20 of 56 mcells in use
CLEAN: 5 leaks
```

These volumes were made by the generator in
[tests/tru64-image](../../tests/tru64-image/NOTES.md).

#### Errors and leaks on Tru64

`[ERR]` is damage.  `[LEAK]` is lost space, or work that Tru64 finishes or
repairs itself, for example files that it was deleting, or quota values after a
crash, which `quotacheck` repairs.  `-p` and `-y` repair some errors and some
leaks, see [safe repairs](#safe-repairs), and `-y` repairs
[errors in names](#repairs-of-names).

#### Exit status of the check

This table is for `-n`.  For `-p` and `-y` see
[Exit status of -p and -y](#exit-status-of--p-and--y).

| Code | Last line | Meaning |
|------|-----------|---------|
| 0 | `CLEAN` or `CLEAN: <n> leaks` | No errors. |
| 4 | `NOT CLEAN: <e> errors, <l> leaks` | There are errors, or there are leaks and `--strict` was given. |
| 8 | `INCOMPLETE: give all volumes of the domain, and no others` | A volume is missing.  The rest of the domain is not checked then. |
| 8 | `NOT KNOWN: not everything could be read`, or `NOT CLEAN` after a line about read errors | The device may be failing.  Copy it first. |
| 8 | | A volume cannot be opened, one volume was given twice, volumes of Tru64 and others were given together, or there is not enough memory. |

A missing volume is noticed if one of the given volumes says how many the
domain has now, or if volume 1 is missing and no other one tells where the
filesets are.  A domain without filesets is clean.

#### Messages of the check

In the messages, a file is `Fileset "<name>": tag <n>`, and the tag is its file
number.  `Volume <v>: the <name>` is a file that AdvFS keeps for itself, like
the BMT or the log.  An mcell is named by its number and its page.  Without
`-v`, at most 20 messages of one kind are printed.  All lines in these tables
are errors, unless they are marked as leaks or notes.

The log, the volumes and the filesets:

| Message | Meaning |
|---------|---------|
| `The domain was not unmounted.  The last changes of <n> pages are taken from the log.`, `The last changes of <n> pages are taken from the log.` | Note.  The log was applied in memory.  `-p` and `-y` can [write it](#writing-the-log--p-and--y). |
| `<n> changes were not finished, and are left out as far as possible. ...` | Note.  Files that were changed last can be missing or incomplete. |
| `The last write to the log is not complete, and is left out. ...` | Note.  Normal after a crash. |
| `The last write to the log is not complete: <n> pages at the end of the log are left out. ...` | Note.  Up to 32 pages are normal after a crash.  With more, the last changes can be missing, and [`-p` does not write the log](#what--p-does-not-do-but--y-does). |
| `<n> pages on the disk already have changes that are left out.  So the log was damaged after they were written, or in rare cases a power cut has left that.  ...` | Note.  [`-p` does not write the log](#what--p-does-not-do-but--y-does). |
| `<n> pages on the disk look as if they already have changes that are left out.  ...` | Note.  A crash can leave that, and [`-p` writes the log](#what--p-does-not-do-but--y-does). |
| `It is not known whether pages on the disk already have changes that are left out.  ...` | Note.  [`-p` does not write the log](#what--p-does-not-do-but--y-does). |
| `The end of the log is left out, ...`, `The log cannot be used: <why>. ...`, `The log has no record, and ...`, `The domain was unmounted, but it is not sure where its log ends. ...` | The log is damaged.  Not all of it, or none of it, was applied. |
| `Volume <v>: <n> pages of the log have the id of another domain, ...` | These pages belong to another domain, or the id is damaged. |
| `<volume>: the start of the metadata is damaged; taking it for volume <v>.` | The number of the volume was guessed. |
| `Volume <v>: the superblock does not have the magic number of AdvFS.` | The superblock is damaged. |
| `Volume <v>: the metadata table <why>; <n> of its pages were found by a search.` | The map of the RBMT or BMT is damaged. |
| `Volume <v>: its attributes are lost.`, `Volume <v> has <n> blocks of 512 bytes, but only <m> are here.` | The volume record is damaged, or the image is too short. |
| `The domain has <n> volumes, but only <m> were given.`, `Volumes <a> and <b> have the ids of different domains. ...` | The wrong set of volumes was given. |
| `The directory of the filesets is damaged.`, `Fileset <n>: its name and its tag directory are lost.`, `Fileset "<name>": the tag directory <why>.`, `Fileset "<name>" has no root directory.` | A fileset is damaged. |
| `Fileset <n> has the state <s> and not that of one in use: ...`, `Fileset <n> says that it is a clone, and that it is none: ...`, `Fileset "<name>" says that it has <n> clones, and there are <m>.`, `Fileset "<name>" is a clone, and its original is lost: ...` | The fileset is damaged, or an operation on it was not finished. |
| `Volume <v>: fileset <n> was being deleted. ...` | Leak.  Tru64 goes on with that when it mounts the domain. |

Blocks:

| Message | Meaning |
|---------|---------|
| `Volume <v>: <k> KB belong to more than one file.` | Two maps have the same blocks. |
| `Volume <v>: files have <k> KB that are free in the storage bitmap: ...` | Tru64 could give these blocks to another file. |
| `Volume <v>: <k> KB are in use, but no file has them: ...` | A file can lack a part.  This is an error here, not a leak. |
| `<n> files have no blocks for some of their pages.  These can be holes, or what is in use and no file has.` | Comes with the line above.  Then the blocks are [not freed](#safe-repairs). |
| `Volume <v>: the storage bitmap cannot be read, ...`, `Volume <v>: page <p> of the storage bitmap has a wrong checksum.` | The storage bitmap is damaged. |
| `Fileset "<name>": the frag file is lost: ...`, `... is damaged: ...`, `... has blocks of other files: ...` | Small files and the ends of others can be lost or wrong. |

Mcells and their records (`<t>` is `BMT` or `RBMT`):

| Message | Meaning |
|---------|---------|
| `Volume <v>: page <p> of the <t> cannot be read.`, `Volume <v>: the header of page <p> of the <t> is damaged.` | A page of the table is damaged. |
| `Volume <v>: the list of free mcells of page <p> of the <t> goes to ...`, `... page <p> of the <t> has <n> free mcells in its list, but says <m>.`, `... leads to page <q> for more free mcells, which ...` | A free list is wrong. |
| `Volume <v>: the BMT has no list of pages with free mcells.`, `... the list of pages with free mcells goes to page <p>, which ...`, `... page <p> of the BMT has no free mcells, but is in the list ...` | The list of pages with free mcells is wrong. |
| `Volume <v>: page <p> of the <t> has <n> free mcells that are not in its list.`, `Volume <v>: <n> pages of the BMT with free mcells are not in the list of these.` | Leak. |
| `Volume <v>: mcell <c> of page <p> of the <t> ...` | What is wrong with this one mcell or one of its records, for example `has a record of type <n>, which is not known`, or a value that the field cannot have. |
| `Volume <v>: mcell <c> of page <p> of the BMT says that Tru64 UNIX could not recover the domain.` | Tru64 has marked the domain. |
| `Volume <v>: the BMT has no list of deleted files.`, `... the list of deleted files goes to mcell <c> of page <p>, ...` | The list is damaged. |
| `Volume <v>: <n> deleted files, or ends of files, still have blocks. ...`, `Volume <v>: <n> mcells are of files in filesets that are being deleted. ...` | Leak.  Tru64 frees them when it mounts the domain. |
| `Volume <v>: <n> mcells of the <t> are in use, but no file has them.` | Leak. |

Files, their maps and the tag directories:

| Message | Meaning |
|---------|---------|
| `<file>: its tag goes to mcell <c> of page <p> on volume <v>, which ...`, also with `the chain of its records`, `the chain of its extents` or `its place` | A chain of mcells is broken: the mcell is free, does not exist, cannot be read, belongs to another file or is there twice. |
| `<file>: no tag leads to the file of mcell <c> of page <p> on volume <v>.` | A file is there, but has no tag. |
| `<file>: its first mcell lacks a record that each file has.`, `<file> has no attributes of a bitfile.` | A record is missing. |
| `<file> has pages of <n> blocks, ...`, `<file> has the state <n>, ...` | The attributes are wrong. |
| `<file>: a map consists of <n> mcells, but it says <m>.`, `<file> <why>.` | The extent map is damaged, for example `has lost a part of its map`. |
| `<tags> has no page that can be used.`, `<tags>: page <p> cannot be read.`, `... page <p> says that it is page <q>.`, `... <n> pages are in use, but it says <m>.`, `... page <p> has <n> tags in use and <m> used up, but says ...` | A tag directory is damaged.  `<tags>` is `Fileset "<name>": the tag directory`, or `Volume <v>: the directory of the filesets`.  The tag of a file in the list of deleted files counts as in use, as Tru64 counts it so until the file is gone. |
| `<tags>: the list of free tags of page <p> goes to ...`, `<tags>: the list of pages with free tags goes to page <p>, which ...` | A list of free tags is wrong. |
| `<tags>: <n> free tags of page <p> are not in its list.`, `<tags>: <n> pages with free tags are not in the list of these.` | Leak. |

Attributes, names and directories (each line begins with `Fileset "<name>":`):

| Message | Meaning |
|---------|---------|
| `tag <n> has no attributes.`, `tag <n> has the mode <m>, which is no kind of file.`, `tag <n> has the size <s>.` | The attributes of the file are damaged. |
| `tag <n> is a symbolic link of <s> bytes, but its target is lost.`, or `shorter` | The target of the link is damaged. |
| `tag <n> has <p> pages, but its size is only <s> bytes.` | Leak. |
| `tag <n> has a record of an index with <k> bytes.` | The record has the wrong length.  It can be another record with a wrong type.  No repair. |
| `directory <d> has the size <s>, which is not one of whole pages.`, `page <p> of directory <d> cannot be read.`, `directory <d> has <n> pages, but page <p> has no blocks.` | The directory is damaged. |
| `directory <d> has <n> pages behind its end.` | Leak. |
| `directory <d> has <n> pages behind its end, and there are names in them.` | These are names of files that exist, or such a page cannot be read.  The size of the directory can be damaged.  No repair. |
| `directory <d>, page <p>: the entry at <o> ...`, `the name at <o> has no end`, `the last entry is at <o>, but the page says <m>`, `directory <d>, page <p> has the type <t>.` | A page of the directory is damaged.  [`-y` repairs](#repairs-of-names) only the last entry and the type. |
| `directory <d> has the name "<x>" for tag <n>, which ...` | The name leads to no file, to another one, or to one that cannot have a name here.  [`-y` repairs it](#repairs-of-names). |
| `directory <d> has the name "<x>" for tag <n>, which is the index of a directory.` | It can be a file whose attributes are damaged.  No repair. |
| `directory <d> has no "."` (or `".."`), `... has "<x>" for tag <n> as its ".."` (or `"."`), `... has "." twice.`, `... has the name "<x>" twice.`, `... has "<x>" for tag <n> where ".." has to be.` | Wrong names in the directory.  [`-y` repairs them](#repairs-of-names), but not the last one. |
| `directory <d> says that it is in <a>, but its ".." is <b>.`, `directory <d> is in <a>, but says that it is in <b>.`, `directory <d> has a second name, ...`, `directory <d> is in itself, ...` | The tree of directories is wrong.  [`-y` repairs it](#repairs-of-names). |
| `no name leads to tag <n>, a file in directory <d>.`, `tag <n> has <a> links, but says <b>.` | The names and the link count do not agree.  [`-y` repairs it](#repairs-of-names). |
| `tag <n> was deleted while it was in use, and is still there.` | Leak. |
| `tag <n> says that it is in <d>, which is no directory.` | No name leads to the file.  Its name can be in `<d>`, if only the mode of `<d>` is damaged.  No repair. |
| `tag <n> has no link, but a name in its directory leads nowhere.` | That name can be the one of the file.  No repair. |
| `tag <n> has a name, but says that it was deleted.` | The attributes or the name are damaged.  Not said of a clone.  No repair. |
| `the index of directory <d> (tag <n>) ...`, `tag <n> is the index of a directory, but no directory has it.` (the line can go on) | An index is damaged, or does not fit the directory.  [`-y` repairs it](#repairs-of-names), but not an index that has the attributes of a file or a damaged record. |
| `This is a copy of advfsdb metadump without the indexes of <n> directories, so these were not checked.` | No damage.  `advfsdb metadump` replaces the names in a volume, so it leaves out the indexes made from them.  This line begins without a fileset. |

Frags and quotas (each line begins with `Fileset "<name>":`):

| Message | Meaning |
|---------|---------|
| `the frag of tag <n> (...) ...` | A file has a wrong frag, or one that another file has too. |
| `page <p> of the frag file cannot be read.`, `the group of frags at page <p> has ...`, `the list of free frags of the group at page <p> ...`, `the group of frags at page <p> ... free ones ...` | A group of frags or its free list is damaged. |
| `the list of groups with free frags of <k> KB goes to page <p>, which ...`, `... ends at page <p>, but the fileset says <q>.`, `there are <n> free groups of frags, but the fileset says <m>.` | A list of groups is wrong. |
| `<n> frags of the group at page <p> are not free, but no file has them.`, `the group of frags at page <p> has free ones, but is in no list.` | Leak. |
| `the quota file of the users, tag <n>, does not exist.` (or `groups`) | A quota file is lost. |
| `user <u> has <n> files with <b> blocks, but the quota file says ...` (or `group`) | Leak.  Normal after a crash; `quotacheck` repairs it.  Tru64 does not always count the blocks of the index of a directory, so both numbers are right.  A deleted file that still had a user at the crash is counted, as the mount that frees it takes it off the quotas.  A deleted file whose last user was gone is not counted, and the index of a directory never is.  If it is not known what a counted one has, for example a directory with an index, the entries of its owners are not reported. |

### Writing the log: -p and -y

Tru64 writes changes of metadata to its log first.  After a crash, some of them
are only there.  `-p` and `-y` write them to their places on the volume.  They
also make [safe repairs](#safe-repairs), and `-y`
[repairs names](#repairs-of-names).

**Make a copy of each volume first.**  For an image:

```
$ cp --sparse=always volume.img copy.img
```

For a device, use `dd` to make an image of it.

One more reason for the copy is a limit of the format: records of the Tru64 log
have no checksum.  A damaged bit inside the changes themselves is not found, and
the wrong bytes go to the volume.  Damage in the last record is not found either,
as it looks like a crash.

For example, for a volume that was not unmounted:

```
$ fsck_advfs -p copy.img
```

The messages of the check come first, as with `-n`.  Then
`The log is written to the volume now.  You should have a copy of the volume.`,
or `The repairs are written to the volume now.  You should have a copy of the
volume.` if there is something to repair.  The last line is `CLEAN: the log was
replayed` or `CLEAN: repaired`.

#### What happens

1. The log is applied in memory, and the whole result is checked, as with `-n`.
2. If there are errors that can be counted again, or leaks, the
   [safe repairs](#safe-repairs) are made in memory, and the result is checked
   again.  With errors in names, `-y`
   [repairs those first](#repairs-of-names).
3. If no error is left and nothing else
   [speaks against it](#when-nothing-is-written), the pages from the log are
   written.
4. The repairs go into the log as one record, and then to their places.  After a
   crash in the middle, the next run finds all of them in the log, or none.
5. The log gets a new, empty record right behind its end, so that the old ones
   are not replayed again.
6. The volume is marked as unmounted.
7. The volume is checked once more.  The last lines are about what is on it now.

Without repairs, step 4 is left out.

If the run is stopped, or the power fails, run `fsck_advfs` again with the same
option.  It does the same again.

#### A volume that needs nothing

A volume with nothing to replay and nothing to repair is not changed:

```
$ fsck_advfs -p v4-basic.img
1 filesets, 15 files, 20 of 56 mcells in use
CLEAN
```

This is so if the domain was unmounted, the disk has all that the log has, and
there are no errors or leaks that can be repaired.  Version 2, clones and several
volumes are never changed.  A volume of version 4
can have changes in its log after a clean unmount.  Then they are written, as
after a crash.

`-p` and `-y` need write access to the volume, also if there is nothing to
write.  A second run after a repair finds nothing to write.

#### Safe repairs

These are numbers and lists that can be counted again from the rest of the
domain.  `-p` and `-y` make the same ones.  They are made only if the check finds
no other error.  With `-y`, [errors in names](#repairs-of-names) are repaired
first.

These errors are repaired:

| Errors | What is done |
|--------|--------------|
| A wrong list or count of free mcells in a page, a page that leads to a page that does not exist, a wrong list of pages with free mcells | The lists and counts are made again. |
| A tag directory page with a wrong page number or wrong counts, a wrong list of free tags, a wrong list of pages with free tags | The numbers and lists are made again. |
| `files have <k> KB that are free in the storage bitmap` | The blocks are marked as in use.  Not if the domain also has blocks in use that no file has. |
| `<k> KB are in use, but no file has them` | The blocks are freed.  Only in the case below. |
| `page <p> of the storage bitmap has a wrong checksum` | The checksum is written again. |

The storage bitmap and the maps of the files can disagree in two ways.  In these
cases nothing is repaired or written, and the exit status is 4:

- Files have blocks that are free in the bitmap, and blocks are in use that no
  file has.  This is for the whole domain: one volume can have the first and
  another one the second.  A map can lead to a wrong place then, and the blocks
  without a file are the real ones of that file.
- Blocks are in use that no file has, and a file or a directory has no blocks
  for a page within its size.  The same holds if the file of the fragments has
  only some of the 16 pages of a group.  The message is
  `<n> files have no blocks for some of their pages.  These can be holes, or what is in use and no file has.`

So a volume with sparse files and such blocks is refused, although it can be
only a leak.  This is on purpose, as nothing tells a hole from a part that a map
has lost.

These leaks are repaired:

- free mcells and free tags that are in no list,
- mcells that are in use but that no file has,
- quota files: the numbers of files and blocks are set.  Limits are not changed.
  A deleted file is taken off them only if its deletion is finished.  One that
  stays on the list stays counted.  If it is not known what it has, only
  the files whose deletion is finished are taken off the entries of its owners,
- deleted files, and ends cut off files, that still have blocks: the deletion is
  finished, as Tru64 does when it mounts the domain.

These stay as leaks:

- deletions of files with a fragment, of directories with an index, of index
  files and of striped files.  Only Tru64 can finish them,
- deleted files of a fileset that cannot be found,
- filesets that were being deleted, and their mcells,
- leaks of fragments and of groups of fragments,
- pages that a file or a directory has behind its size,
- quota entries whose page has no blocks yet, and in version 3 a number of
  blocks that does not fit in 32 bits.

[Errors in names](#repairs-of-names) are repaired by `-y`.  All other errors
have no repair yet.  With one of them nothing is written, also no other repair
and not the log.

Sometimes the volume has only leaks, and they cannot be repaired.  The message is
then `<reason>: they stay.`  The log is written without these repairs, if it has
to be written.  The run ends as for a volume with leaks: exit status 0, or 4
with `--strict`.  The reasons are those in the table of
[when nothing is written](#when-nothing-is-written), and
`The leaks cannot be repaired`.  With `Not enough memory` nothing is written.

After the repairs are written, these lines can follow:

| Message | Meaning |
|---------|---------|
| `Finished the deletion of <n> files.` | Also counts ends that were cut off files. |
| `Freed <n> KB that no file has.` | These blocks are now free in the storage bitmap. |
| `Took <n> names out of their directories.` | Only with `-y`. |
| `Corrected the link count or the parent of a file <n> times.` | Only with `-y`. |
| `Gave <n> files without a name the name #TAG, where they were or in the root directory.` | Only with `-y`.  This is printed on two lines.  It counts `.tags` and the quota files too. |
| `Removed the indexes of <n> directories.  They work without.` | Only with `-y`. |

A corrected number in a name, a new `.` or `..`, a corrected end of a directory
page and a freed index that no directory had have no line of their own.

#### Repairs of names

Only `-y` makes them, on a domain of version 3 or 4 with one volume and no
clones, and only if the check finds no error without a repair.  The other
reasons for [writing nothing](#when-nothing-is-written) hold too.  `-p` writes
nothing, not even the log, says
`Repairs of names can lose some of them, so this needs -y: nothing was written.`
and exits with 4.

No file is removed by these repairs, and the contents of no file change.  But
names can be lost.  So can the place of a directory in the tree, and indexes.
Save the files with `-S` first, and keep a copy of the volume.

| Error | What `-y` does |
|-------|----------------|
| A name for a file that does not exist, is another one now, or cannot have a name there | The name is taken out.  If it only has the wrong sequence number, the number is corrected instead.  This is done if the file has no other name and says that it is in this directory, or if it says that it has more links than names were found. |
| A name twice, or a second `.` or `..` | One is taken out.  A name in the place of `.` or `..` does not count as the same name twice.  It gets the right name. |
| A second name of a directory | One is taken out.  The one in the directory that it says it is in stays, if there is one. |
| A directory that is in itself | One name on the way round is taken out.  The directory then gets a new one. |
| A missing `.` or `..`, or one for the wrong tag | It is written.  Not if the entry there has another name and another tag. |
| A directory that says it is in another one than the one with its name | It gets that one as its parent. |
| A wrong link count | It is set to the number of names.  `.` and `..` count for the directories where they have to lead. |
| A wrong place of the last entry of a directory page, or a wrong page type | It is written. |
| A file or directory that no name leads to | It [gets a name](#names-for-files-without-one). |
| A damaged index | The [index is removed](#indexes). |
| An index that no directory has | It is freed.  Not if it has the attributes of a file or a damaged record. |

The names are repaired in rounds, and the volume is checked after each one.
Then come the safe repairs.  All of it is written as one record of the log.

##### Damaged attributes

Damage in the attributes of a file can look like damage in names.  A repair of
names could then lose a name or a file.  So nothing is written and the exit
status is 4 in these cases:

- A name leads to the index of a directory.
- A record of an index has the wrong length.
- A file without a name says that it is in a file that is no directory.
- A directory has names of files that exist in pages behind its end.
- A file has no link, and a name in its directory leads nowhere.
- A file has a name, but says that it was deleted.

The messages are in [the check](#messages-of-the-check).

##### Names for files without one

The file `<n>` gets the name `#<n>`.  If that name is taken, it gets `#<n>.1`,
`#<n>.2` and so on, up to `#<n>.99`.  The three files that the file system keeps
for itself get their own names: `.tags`, `quota.user` and `quota.group`, in the
root directory.

A file gets its name in the directory where it says that it is.  It gets it in
the root directory if that one does not exist, or is inside the file itself.
There is no `lost+found`, as Tru64 has none.  If the file says that it is in a
file that exists and is no directory, nothing is written.

The name goes into a free place of the pages that the directory has.  No page is
added.  If there is no room, the file gets its name in the root directory.  If
that is full too, the message is
`The errors cannot be repaired: nothing was written.` and the exit status is 4.

##### Indexes

A large directory has an index for its names.  `-y` removes a damaged one and
does not build it again.  This also happens to the index of a directory that
`-y` adds a name to or takes one out of, as the index no longer fits.

The directory works without its index.  It is slower if it is large.  Tru64 only
makes an index when a directory gets its second page, so it does not come back
by itself.  Copying the names to a new directory gives one.

The blocks of a removed index are freed.

#### What -p does not do, but -y does

`-p` does not [repair names](#repairs-of-names).

The end of the log can be incomplete, because the last write to it did not
finish.  These pages are left out.  Up to 32 of them are normal after a crash,
and `-p` writes the log.  Two or more pages in a row can be missing at the end.
That is a normal crash too.  With more than 32, the last changes can be missing.
`-p` then writes nothing and `-y` writes the log.  What was in those pages is
lost.

The disk can also have changes that are left out behind the end.  A page gets to
its place only after its changes are in the log.  So this can mean that the log
was damaged after they were written.  But a crash can also leave pages that only
look so.  The last change can put back what was there before, as when a file is
made and removed.  If nothing of that was on the disk, a page can look newer.  A
power cut should not be refused.  So `-p` refuses because of such pages only if
one of these holds:

- A record that starts behind the first missing page of the log is on the disk
  in full, and no page lacks what one of these later records changed.
- At least 8 complete left-out records are on the disk, and at least four times
  as many as are missing there.

For the second rule, the records count like this:

- A record counts only if all of it can be read.
- It is missing if any of its bytes is not on the disk, unless a later record
  that can be read explains this.
- It is on the disk if it is not missing, and on at least one of its pages more
  than half of the bytes that differ are on the disk and would be lost.
- Other records count as neither, and so do records that the replay leaves
  alone.

So even 24 left-out records do not always lead to a refusal.  In a test of a
reviewer, `-p` still wrote the log in 20 of 24 such runs.

If one of the two rules holds, `-p` writes nothing.
`-y` writes the log, and these pages go back to older contents.  It says so
before it writes:

```
<n> pages on the disk already have changes that are left out.  So the log was damaged after they were written, or in rare cases a power cut has left that.  With the log they go back to older contents.
```

In the other cases where pages look newer, `-p` writes the log and exits as
usual.  Before it writes, it says:

```
<n> pages on the disk look as if they already have changes that are left out.  A crash can leave that.  But if the log was damaged, these pages go back to older contents.
```

`-n` and `-y` say this too.  If you see it, run `-n` first.  If there was no
crash, keep a copy of the volume before `-p` or `-y`.  The files that `-S` saves
are made with the log, so they can have the older contents as well.

Sometimes the program cannot find out whether the disk has such changes,
because of a read error or because the log is made so that the search would take
too long.  Then `-p` writes nothing either, and `-y` says before it writes:

```
It is not known whether pages on the disk already have changes that are left out.  With the log these would go back to older contents.
```

The program sees all this from the contents of the pages, as metadata pages have
no log position on disk.  This is a limit that stays.

In rare cases `-p` refuses an ordinary power cut of Tru64 UNIX that had several
log pages on their way.  It happens like this: a change is in the log but not
yet in its place, the next log page is lost, and the page behind it reached the
disk and holds only records that put those bytes back.  Nothing is written then,
and `-y` replays the log.

To keep such refusals rare, some damage is not refused either:

- damage in the newest page of the log, if it has few changes,
- damage when only some of the changed pages were on the disk.

If pages look newer then, the message above tells it.  Some damage gets no
warning at all:

- The changes behind the damage were not on the disk yet, and the damage is in
  the last 32 pages of the log.  These changes are dropped, and the messages and
  the exit status are as after a crash, because this looks exactly like a crash.
  HP's recovery does the same.
- In rare cases damage hides too much of a change that is on the disk.  Then the
  log is replayed without a warning.

A page of the log of which only some blocks were written can be anywhere among
the left-out pages behind the end, as several pages can be on their way at once.
It is taken for a crash if the other blocks can be from the round before, and all
is within a few writes.  Damage in front of the end, or a page with something
else, is still damage, and nothing is written.  Such a page can also have parts
of two records of a recovery: Tru64 UNIX was stopped while it wrote its record
there, and `fsck_advfs -p` was stopped while it wrote its own.

A crash can also leave only the first page of a record that has several, where
the recovery starts.  Then nothing is replayed.  `-p` and `-y` write the new
record and mark the volume as unmounted.

#### When nothing is written

The message ends with `: nothing was written.`  The last line is then
`NOT CLEAN: the log has to be replayed`.  With errors or read errors it says
that instead.  With only leaks, a refused safe repair says
[`they stay`](#safe-repairs) instead.

| Message begins with | Why | What to do |
|---------------------|-----|------------|
| `Such errors on a volume made by Tru64 UNIX cannot be repaired yet` | The check found errors that cannot be counted again and are not [in names](#repairs-of-names), also after the log was applied in memory.  This includes [two cases of the storage bitmap](#safe-repairs). | See [A damaged volume](#a-damaged-volume). |
| `The errors cannot be repaired` | The repairs could not be made, or they change nothing.  For example, the root directory has no room for a [new name](#names-for-files-without-one). | The same. |
| `Repairs of names can lose some of them, so this needs -y` | There are [errors in names](#repairs-of-names).  Only with `-p`. | Save the files with `-S`, make a copy, then use `-y`. |
| `The repairs would leave errors` | The check of the repaired volume, in memory, still finds errors. | The same. |
| `There are more repairs than one record of the log can have` | The repairs need more than 32 pages of the log.  This holds for `-p` and `-y`. | Save the files with `-S`, or move them with [`advfs-migrate`](advfs-migrate.md). |
| `So many repairs at once need -y` | The repairs and the pages left out at the end of the log are more than 32 together.  Only with `-p`. | Make a copy, then use `-y`. |
| `Not enough memory` | There was not enough memory for the repairs.  The exit status is 8, and there is no `the log has to be replayed` line. | Run it again with more free memory. |
| `/dev/null cannot be opened` | The program needs it to check the repairs. | Make `/dev/null` usable, and run it again. |
| `Volumes older than version 3 are only checked` | A volume of the domain has version 2 or older. | Save the files with `-S`, or move them with [`advfs-migrate`](advfs-migrate.md). |
| `Domains with more than one volume are only checked` | Writing them is not built yet. | The same. |
| `Domains with clones are only checked` | Writing them is not built yet. | The same. |
| `Only Tru64 UNIX can take back the changes that were not finished` | The log has changes that were started and not completed. | Mount the volume on a Tru64 system, which finishes the recovery.  Without one, save the files with `-S`. |
| `The last changes can be missing, so this needs -y` | More than 32 pages at the end of the log are left out.  Only with `-p`. | Make a copy, then use `-y`.  Or save the files with `-S` first. |
| `The log seems to be older than the disk, but a power cut can look like this too, so this needs -y to replay the log` | The disk has changes that are left out behind the end of the log, and this is [taken for damage](#what--p-does-not-do-but--y-does).  In rare cases it is a power cut of Tru64 UNIX with several log pages on their way.  Nothing is written.  Only with `-p`. | Save the files with `-S` first.  Make a copy, then use `-y`. |
| `The log can be older than the disk, so this needs -y` | It is not known whether the disk has such changes.  Only with `-p`. | The same. |
| `Not everything could be read` | There are read errors.  The exit status is 8. | Copy the device to an image and work on the image. |

For example, a copy of the generated image `v4-clone.img` whose volume was
marked as mounted:

```
$ fsck_advfs -p v4-clone.img
The domain was not unmounted.  The last changes of 0 pages are taken from the log.
Domains with clones are only checked: nothing was written.
2 filesets, 62 files, 72 of 3640 mcells in use
NOT CLEAN: the log has to be replayed
```

If a volume of the domain is missing, the last line is
`INCOMPLETE: give all volumes of the domain, and no others`, and nothing is
written.

#### Other messages

| Message | Meaning and what to do |
|---------|------------------------|
| `The log is written to the volume now.  You should have a copy of the volume.`, or `The repairs are written ...` | Writing starts.  A signal (hang-up, interrupt or terminate) waits until it is done. |
| `[ERR]  writing the changes failed; run fsck again` | A write or a flush failed.  Check the device, copy it if it may be failing, and run the same command again.  The next run writes the pages again, also those that read the same.  After a failed flush, the program first tells the system to forget the pages that it keeps in memory, so that the next run reads what the disk has.  The exit status is 8.  No `CLEAN` or `NOT CLEAN` line follows. |
| `[ERR]  not enough memory: nothing was written` | Run it again with more free memory.  The exit status is 8. |
| `[ERR]  the log cannot be written to this volume: nothing was written` | The program cannot write this log safely.  Reasons are a full log, where the place for the new record is still needed by the recovery, or a small log, where the repairs need more than a quarter of it.  Save the files with `-S`.  The exit status is 8. |
| `<volume>: it is in use by a loop device` | The image was given to a loop device while `fsck_advfs` ran.  Nothing was written.  Detach it and run again.  The exit status is 8. |

A volume that cannot be opened for writing is refused before the check, for
example with `<volume>: Permission denied`,
`<volume>: the device is mounted or in use` or
`<volume>: another program is changing it`.  The exit status is 8.

#### Exit status of -p and -y

| Code | Last line | Meaning |
|------|-----------|---------|
| 0 | `CLEAN` or `CLEAN: <n> leaks` | Nothing had to be written.  Leaks that cannot be repaired stay. |
| 0 | `CLEAN: the log was replayed` or `CLEAN: the log was replayed, <n> leaks` | The log was written.  The status is 0, not 1. |
| 1 | `CLEAN: repaired` or `CLEAN: repaired, <n> leaks` | The repairs were written, and with them the log. |
| 4 | `NOT CLEAN: the log has to be replayed` | `fsck_advfs` refuses.  Nothing was written. |
| 4 | `NOT CLEAN: <e> errors, <l> leaks` | There are errors.  Nothing was written. |
| 4 | `NOT CLEAN: <n> leaks`, `NOT CLEAN: the log was replayed, <n> leaks` or `NOT CLEAN: repaired, <n> leaks` | `--strict` was given and there are leaks.  In the last two cases the volume was written. |
| 8 | | A read or write error, a missing volume, a volume that cannot be opened, or not enough memory. |

### A damaged volume

Apart from the [safe repairs](#safe-repairs) and, with `-y`, the
[repairs of names](#repairs-of-names), damage on a volume of Tru64 is not
repaired yet.  A volume with any such damage is not written at all.  See
[the plan](../40_design/tru64_repair_plan.md).

This includes a volume whose storage bitmap and maps disagree in one of the two
[cases that are not repaired](#safe-repairs).  A file can then have a wrong or a
lost part, so compare the copies with a backup.

1. Make a copy of each volume, and work on the copies.
2. Save the files with `-S`, see below, or move them to a new volume with
   [`advfs-migrate`](advfs-migrate.md).
3. Look at what the check named.  `-S` does not run this check for volumes of
   Tru64, so `0 problems` does not mean that nothing is damaged.  For the
   damaged copy above, `-S` saves the file without a name as `lost+found/#11`
   and reports `0 problems`.

### Copying the files out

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
- Files without a name go to `lost+found` in the directory of their fileset.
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
- The log is applied in memory, as Tru64 does when it recovers.  Nothing is
  written to the volumes.  The files are copied with their last changes.  This
  is done for a domain that was not unmounted, and for every domain of version
  4, as Tru64 also looks at its log after a clean unmount.  If a domain was
  unmounted and the end of its log is damaged, the log is not applied.
- Changes that were not finished are left out as far as possible.  This counts
  as a problem.
- If the log cannot be used, the files are copied as they are without it.  This
  is a problem, and the exit status is 4.  The same holds for a log that has no
  record although the domain was not unmounted, or although it was written to.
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
| `The log cannot be used: <why>.  The last changes can be missing or incomplete.` | None of the log is applied. |
| `The log has no record, and the domain was not unmounted.  The last changes can be missing or incomplete.` | There is nothing to apply, but there should be. |
| `The end of the log is left out, as something before it is damaged or was never written.  The last changes can be missing.` | After a crash.  The log is applied up to there. |
| `The domain was unmounted, but it is not sure where its log ends.  <n> pages are not the same as in the log, and are left as they are.` | The end of the log is damaged.  The log is not applied, as what is left of it can be older than the disk. |
| `The log has no record, and is damaged.  The last changes can be missing or incomplete.` | Its pages were written, but none can be used. |
| `<n> changes were not finished, and are left out as far as possible.  Files that were changed last can be missing or incomplete.` | See above. |
| `Volume <n>: its attributes are lost.` | The metadata of the volume is damaged. |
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

Each of these counts as a problem.  Six more messages tell what was done
with the log.  They are not problems:

| Message | Meaning |
|---------|---------|
| `The last changes of <n> pages are taken from the log.` | The domain was unmounted, and its log had more than the disk. |
| `The domain was not unmounted.  The last changes of <n> pages are taken from the log.` | As above, after a crash.  `<n>` can be 0. |
| `The last write to the log is not complete, and is left out.  After a crash that is normal.` | The system stopped while it wrote to the log. |
| `The last write to the log is not complete: <n> pages at the end of the log are left out.  ...` | Note.  The same, but newer pages are there behind one that is missing.  Up to 32 pages it goes on with `After a crash that is normal.`  That is the largest write of the driver of this project.  With more it says that the last changes can be missing: an old page in the middle of the log can be damage, too. |
| `<n> pages on the disk already have changes that are left out.  So the log was damaged after they were written, or in rare cases a power cut has left that.  With the log they go back to older contents.` | The copy has the older contents of these pages. |
| `<n> pages on the disk look as if they already have changes that are left out.  A crash can leave that.  But if the log was damaged, these pages go back to older contents.` | A crash can leave that.  If the log was damaged, the copy has the older contents of these pages. |
| `It is not known whether pages on the disk already have changes that are left out.  With the log these would go back to older contents.` | The copy can have older contents of some pages. |

If no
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
| 8 | Operational error: cannot open, read or write, not an AdvFS volume, a volume of format version 5 or newer, a volume of the domain is missing, the superblock of a volume is destroyed, or not enough memory. |
| 16 | Wrong usage. |

`-p` or `-y` exit with 0 if the journal replay was all there was to do, even
though the volume was written.  For volumes of Tru64 UNIX see
[Exit status of -p and -y](#exit-status-of--p-and--y).

With `-S`, the codes are:

| Code | Meaning |
|------|---------|
| 0 | No problems.  Set-id bits and capabilities that were left out do not count. |
| 4 | Something is missing or incomplete, was not restored, or could not be checked. |
| 8 | The copy could not start or was stopped: the volume cannot be opened, the target cannot be used or is not empty, the target is full or cannot be written, no fileset is found in a domain of Tru64 UNIX, or not enough memory. |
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
