# advfs-migrate: move an old volume to a new one

**Audience:** users who have an old AdvFS volume and want its files on a new
one.
**Source:** [`tools/advfs-migrate/main.c`](../../tools/advfs-migrate/main.c).

---

## What it does

`advfs-migrate` reads the old volume itself and copies its files into a
directory.  The directory is on a new volume, which is mounted.  Then it
compares the copy with the old volume.

The old volume can be one of the Linux module or one of Tru64 UNIX (on-disk
versions 2 to 4, and version 1 as an experiment).  Support for Tru64 is limited
to [what was tested](../50_validation/tru64_images.md#what-was-tested).

**Warning:** ACLs of Tru64 UNIX are not in force on the new volume.  Files can
be readable for more users than before.  Check the permissions of the new files
before others get access to them.  See [Tru64 ACLs](#tru64-acls).

- The old volume is only read.  It is not converted and not repaired.
- The tool does not write the new volume itself.  The kernel does, as for any
  program that makes files.
- It does not make or mount the new volume.
- It does not continue a copy that was interrupted.

Keep the old volume until you have checked the new one.

## Walk through

Run these as root.  `old.img` and `new.img` can also be block devices.  An
image needs `-o loop` to be mounted.  A device does not.

```
# mkfs_advfs -s 10g new.img
# mount -t advfs -o loop new.img /mnt/new
# advfs-migrate old.img /mnt/new
# echo $?
# umount /mnt/new
```

The old volume must not be mounted.  The new volume must have room for all the
files.

Read the exit status.  After any status but 0, read the messages before you use
the new volume.  See [Exit statuses](#exit-statuses).

## Synopsis

```
advfs-migrate [-adi] [-f fileset] [-V volume]... source directory
advfs-migrate -c [-a] [-f fileset] [-V volume]... source directory
advfs-migrate -l [-V volume]... source
```

## Options

| Option | Meaning |
|--------|---------|
| `-V volume` | Another volume of the domain.  Give it once for each.  All volumes are needed. |
| `-l` | List the filesets, and copy nothing. |
| `-f name` | Copy this fileset of a Tru64 domain. |
| `-d` | Copy all filesets of a Tru64 domain, each to a directory of its own. |
| `-c` | Copy nothing.  Compare `directory` with the old volume. |
| `-i` | Copy although parts of the source are known to be missing.  Not with `-c`. |
| `-a` | `directory` may be on a file system other than AdvFS. |

`-f` and `-d` are only for Tru64 domains.  A domain of the Linux module has one
fileset.

## The target directory

The directory must exist.  The tool does not make it: a missing directory often
means that the new volume is not mounted.

Without `-a` it must be on a mounted AdvFS volume.  To copy, it must also be
empty and belong to the user who runs the tool.  While the tool copies, the
directory has mode 0700.  Then it gets the mode of the old root directory.
With `-d` it keeps its own mode.

The block size and the format version of the new volume do not matter to the
tool.  `mkfs_advfs` decides them.  Today its block size is always 8192.

## Exit statuses

| Status | Meaning |
|--------|---------|
| 0 | All of the source is accounted for.  Also the status of `-l`. |
| 4 | Something is lost or different, or a Tru64 ACL is not in force. |
| 8 | Nothing was copied, or not all could be. |
| 16 | Wrong usage. |

The exit status is 0 only if every fileset, name, link, byte and attribute of
the source is accounted for.  Everything else is named, and the status says so.
Two things are named and do not change the status, because they are a choice:

- the filesets that `-f` leaves out,
- clones that are left out.

Change times are not copied and are not counted.

The last line of the copy is `<n> files copied, <m> problems`.  `<m>` also
counts the problems that were reported before the copy started.
`, stopped early` is added if the copy did not finish.

## Tru64 UNIX: filesets and clones

A domain of Tru64 can have several filesets.  List them first:

```
# advfs-migrate -l old.img
  orig
  clone (a clone of orig)
```

If there is one fileset that is not a clone, it is copied without `-f`.
Otherwise the tool lists the filesets and stops with status 8.  Then there are
two ways:

- One volume for each fileset.  Use `-f name`.  `-f` also copies a clone, in
  full.
- One volume for all.  Use `-d`.  Each fileset gets a directory with its name.
  If the name cannot be used, the directory is `fileset.<tag>`, with a number
  added if that is taken.  Clones are left out.

Every fileset that is left out is named:

```
Fileset first is left out (-f copies it).
Fileset clone is a clone, and left out (-f copies it).
```

A clone does not share blocks with its original in the copy.

The tool checks that the clones are all there.  These are problems, which need
`-i` to copy:

- A fileset says that it has another number of clones than were found, for
  example `Fileset "orig" says that it has 2 clones, and there are 1.`  Clones
  that are being deleted are allowed for.
- A fileset says that it is a clone, and that it is none.
- A fileset has a state that is neither that of one in use nor of one being
  deleted.

`-c` cannot be used with `-d`.  To check one fileset of such a copy again, use
`-c -f name` with its directory:

```
# advfs-migrate -c -f orig old.img /mnt/new/orig
```

## Volumes that were not unmounted, and -i

For a volume of the Linux module, the tool replays the journal in memory.  A
volume that was not unmounted then needs no option.

The tool cannot replay the log of Tru64 UNIX.

| Tru64 volume | What happens without `-i` |
|--------------|---------------------------|
| version 1 (EXPERIMENTAL) | nothing is copied |
| version 2 or 3, unmounted | copied |
| version 2 or 3, not unmounted | nothing is copied |
| version 4 | nothing is copied, also if it was unmounted |

On version 4 the last changes can be in the log only, also after a clean
unmount.  Whenever the log can be needed, the tool says:

```
The last changes can be in the log of Tru64 UNIX only, also after a clean unmount.  This tool cannot replay it.
```

The layout of version 1 is not known.  Such a volume is read like version 2,
which is a guess.  The tool says so for each volume:

```
<volume>: EXPERIMENTAL: a volume of version 1, whose layout is not known.  It is read like version 2, which is a guess: look at the contents of all files.
```

With `-i` it is copied.  Look at the contents of all files.  The comparison
reads the old volume in the same way, so it does not show a wrong guess.

Without `-i` it then stops:

```
Nothing is copied.  With -i it goes on without what is missing.
```

`-i` is needed for every case where something is known to be missing before
the copy starts.  Other examples are:

- a volume that was not given,
- a journal that cannot be used,
- maps of Tru64 files that do not agree with the storage bitmap,
- a source that is itself a copy which was interrupted.  It has the attribute
  of [an interrupted run](#an-interrupted-run): `The source is a copy itself,
  and it was interrupted: not all files are there.`

With `-i` the exit status is at best 4.

`-c` and `-l` copy nothing and take no `-i`.  `-c` prints what is known to be
missing and compares.  Its exit status is then at best 4.  `-c` with `-i` is
wrong usage.

## What is copied

- Files, directories, symbolic links, FIFOs and sockets.
- Hard links stay hard links.
- Holes stay holes.
- Owners, groups and modes, with set-user-ID, set-group-ID and sticky bits.
  A set-ID bit is left out if the owner or group could not be set.
- Access and modification times.
- Device nodes of a Linux module volume.
- The attributes of the old root directory, on the target directory.
- All extended attributes of a Linux module volume, under their own names.
  This includes POSIX ACLs and file capabilities.
- Properties of Tru64 files, as `user.tru64.<name>` attributes.  This includes
  the ACLs, which are [not in force](#tru64-acls).
- Files that have no name go to `lost+found/#<tag>`.  Each file or folder that
  no directory names is reported, and the exit status is then 4:
  `"#<tag>" (tag <n>): its name is lost, the copy is in lost+found`.  What is
  in such a folder keeps its name and has no message of its own.

On a volume of the Linux module, the header of the extent map record of a file
can be damaged while the map behind it makes sense.  Then the file is copied,
but it can have the contents of another file.  The copy of a regular file
belongs to the user who runs the tool and has mode 0600, without the extended
attributes and flags of the original.  The message shows the old mode, owner
and group, and the status is 4.  A directory is copied as usual, and can lack
names.  See [fsck_advfs](fsck_advfs.md#a-damaged-header-of-an-extent-map).

Run the tool as root.  Without root, owners are not set, and what needs their
rights is left out.  This is counted as a problem, so the status is not 0.

## What is not copied

- **Device nodes of Tru64.**  Their numbers mean other devices on Linux.  Each
  is reported, and the comparison shows it as missing.  Make them again by hand.
- **Tru64 ACLs as ACLs.**  See [Tru64 ACLs](#tru64-acls).
- **File flags** (`chflags`).  They are reported.
- **Change times.**  The new volume has its own.
- Properties whose name is longer than 244 bytes.  They are reported.
- Extended attributes that the new file system refuses.  They are reported.
  Linux does not allow `user.` attributes on symbolic links, FIFOs, sockets and
  devices.
- Extended attributes of a version 3 volume of the Linux module.  They are
  reported.
- Snapshot sharing.  A clone is copied as ordinary files.

## Tru64 ACLs

Tru64 keeps an ACL in the property list of a file.  The tool keeps it as an
attribute whose name starts with `user.tru64.DEC_ACL`.  Such an attribute does
not limit access.  Other users can have more rights than before.

The lists are not converted to POSIX ACLs.  The public manuals of Tru64
describe the entries of a list, but they differ between the versions.  They do
not say how a list is stored in the property.  No volume with a list was
available.

After the copy the tool says how many files and directories had a list:

```
1 files or directories had an access control list.  It is not in force, look at user.tru64.DEC_ACL*.
```

The comparison, with `-c` too, says it in these words:

```
1 files or directories had an access control list that is not in force
```

The exit status is then 4, also if everything else is the same.

A symbolic link, FIFO or socket cannot have the attribute on Linux.  That is
reported.

## The comparison

After the copy the tool reads both sides and compares:

- the names in every directory, both ways,
- file types, sizes and contents,
- targets of symbolic links,
- which names are hard links to the same file,
- the link count that the old volume has for a file with the number of names
  that were found,
- files of the old volume that no directory leads to,
- owners, groups and modes (not the mode of a symbolic link),
- access times (not of symbolic links) and modification times, to the
  microsecond,
- device numbers,
- extended attributes, both ways.  `security.` attributes other than
  `security.capability` that only the copy has are ignored.

For a file whose extent map has a damaged header, it says `the header of its
extent map is damaged on the volume`.  This counts as a thing that cannot be
compared.  The attributes of such a regular file are not compared.

It does not compare change times or file flags.  A part that is a hole on one
side must read as zeros on the other.  If the copy has fewer holes, that is a
note, not a difference.

The comparison prints one line for each difference, and then a summary:

```
/dir/two: mode 0755 in place of 4755
10 files compared, 1 differences, 0 things that cannot be compared
```

"Cannot be compared" is for what is damaged or lost on the old volume.  Both
numbers give status 4.  Examples of the second kind:

```
"quota.user" (tag 4): the volume has 1 names for it, but says 2
/#12: a file without a name on the volume
/lost+found: 1 files that have no name on the volume
```

The copy reports a lost name too: `"quota.user" (tag 4): has 1 names, but
there were 2`.

For a volume of the Linux module, the check of `fsck_advfs` runs too.  If it
finds errors, their number is printed, and this counts.

The check can also find areas that are allocated although no file has them:

```
<n> areas of the volume are allocated, but no file has them: files can lack a part.
```

This counts too.  The exit status is 4, after a copy and with `-c`.  The copy
then names each file whose extent map ends before its size:
`its extent map ends at page <p> of <n>, so it can lack a part`.  A file with a
hole at its end can be named too.  `-c` prints only the number of areas.

A crash while a file was being deleted can leave such areas too.  Then nothing
is missing, and `fsck_advfs -p` frees them.  Look at the named files before you
run `fsck_advfs -p` on the old volume: it ends the evidence.

`-c` compares again later:

```
# advfs-migrate -c old.img /mnt/new
```

Use it before the new volume is put to use.  A change there is a difference.
Reading a file or a directory can change its access time, which counts too.

The comparison reads the old volume with the same code as the copy.  It finds
what went wrong on the way to the new volume.  It does not find an error in the
reading of the old format.

## An interrupted run

Before it copies, the tool sets the attribute `user.advfs-migrate.unfinished`
on the target directory.  It removes it when the copy has come to its end and
is written to disk, before the comparison.  The attribute says only that the
copy did not come to its end.  What could not be copied is reported, and does
not keep it.  A run that is interrupted, or that stops early, for example on a
full volume, leaves it.  Later runs refuse the directory, `-c` too:

```
/mnt/new: an earlier run was interrupted, and not all files are there.  Make the volume again with mkfs_advfs, or empty the directory and remove its attribute user.advfs-migrate.unfinished.
```

Start again with a new volume.  The tool does not continue: it cannot tell a
half copied file from a complete one without comparing all of it.

If the run is interrupted during the comparison, the copy has come to its end.
Run `-c`.

A directory that takes no extended attributes (possible with `-a`) gets no such
mark.  The tool says so.

## Limits

- On NetBSD the tool sets no mark for an interrupted run.  The NetBSD build has
  not been run.
- A damaged volume is copied as far as it can be read.  What is lost is
  reported.  To repair a volume of the Linux module first, see
  [A damaged volume](README.md#a-damaged-volume), and work on a copy.
- No Tru64 system was available.  Check files that matter.
- Whether a source is mounted is found by Linux means.  See
  [Limits](README.md#limits).

## Tests

`make tru64` runs `tests/tru64-image/test-migrate.py`.  It runs the tool on
images in the Tru64 layout, into a plain directory (`-a`), with and without
damage.

`tests/vm/migrate.sh` moves volumes in a VM, with the Linux module:

```
$ scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/migrate.sh
```

With `ADVFS_TEST_IMAGES=tests/tru64-image/images`, after `make tru64`, it also
moves volumes in the Tru64 layout.
