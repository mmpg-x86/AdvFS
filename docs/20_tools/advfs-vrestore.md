# advfs-vrestore: get files out of vdump backups

**Audience:** users who have backups made by `vdump` of Tru64 UNIX.
**Source:** [`tools/advfs-vrestore/main.c`](../../tools/advfs-vrestore/main.c),
[`lib/userspace/advfs_vdump.c`](../../lib/userspace/advfs_vdump.c).

---

`advfs-vrestore` reads a backup that `vdump` made, and copies the files out on
Linux.  Such a backup is called a save-set.  The program does not need an
AdvFS volume, and it does not make backups.

It has been tested only with backups that its test program
([`tests/unit/test_vrestore.c`](../../tests/unit/test_vrestore.c)) makes, not
with a backup made by Tru64 UNIX.  Read [Limits](#limits).

## Synopsis

```
advfs-vrestore -I backup...
advfs-vrestore -t [-v] [-i path]... backup...
advfs-vrestore -x [-v] [-i path]... -C dir backup...
```

`backup` is a file that holds a save-set, or `-` for standard input.

## Commands and options

Give exactly one of `-I`, `-t` and `-x`.

| Command | What it does |
|---------|--------------|
| `-I` | Read the whole backup and print what is known about it. |
| `-t` | List the names, and report what cannot be read.  Nothing is written. |
| `-x` | Copy the files to the directory given with `-C`. |

| Option | Meaning |
|--------|---------|
| `-C dir` | The target of `-x`.  Needed with `-x`, and not allowed with `-I` or `-t`. |
| `-i path` | Only this file, or this directory and what is in it.  It can be given more than once.  Not with `-I`. |
| `-v` | With `-t`: a long listing with mode, link count, owner, group, size and time of the last change (UTC).  With `-x`: print the names.  Not with `-I`. |

Names are relative to the directory that was backed up, which is `.`.  A
leading `/` or `./` in `-i` is ignored.  There are no wildcards.  In the
output, bytes that are not printable ASCII, and the backslash, are shown as
`\xNN`.  The files get the names as they are in the backup.

The target of `-x` must be a new directory, or an empty one that belongs to the
user who runs the program.  A symbolic link is refused.  While files are
copied, the target and the directories in it have mode 0700.  They get their
mode, times and attributes at the end.

With `-i`, the directories above a selected file are made too.  They get their
owner, mode and times, but not their extended attributes.  A second name of a
file (a hard link) can only be copied if the first name is selected too.

## Reading from a tape or another machine

A tape has to be read in pieces that are at least as large as its blocks.  The
program does so, but this has not been tested with a tape device.  `dd` with
`bs` can be used instead, with `-`:

```
$ dd if=/dev/nst0 bs=2048k | advfs-vrestore -x -C restored -
```

2048k is the largest block size that the program accepts.  This has not been
tried with a tape drive.

A save-set on another machine can be read over `ssh`:

```
$ ssh host 'dd if=/path/to/home.vd bs=64k' | advfs-vrestore -x -C restored -
```

This has been run with a local pipe, not with `ssh`.

## A backup on several tapes

Give one file for each tape, in the order of the tapes:

```
$ advfs-vrestore -x -C restored tape1 tape2
```

The files are read as one stream.  This has been tested with a save-set that
was cut in two between blocks, not with real tapes.

The program stops at the end of the first save-set.  A second save-set behind
it is not read, whether it is in the same file or in the next one.  This is
reported and counts as a problem.  Read each save-set with its own command.

## Exit status

| Code | Meaning |
|------|---------|
| 0 | No problems were found.  Devices, pipes, set-id bits and quotas that were left out do not count. |
| 1 | Something is missing or damaged or could not be restored, a path of `-i` is not in the backup, the run stopped early, or with `-t` or `-x` not all names could be written to standard output. |
| 2 | Nothing could be done: wrong usage, this is not a backup of `vdump`, its format is too new, or the target cannot be used.  Also when `-I` cannot write its output, and when memory runs out in the program's own tables, which can happen late in a run. |

Status 0 does not prove that the contents are right.  A backup without spare
blocks has no checksum for its data.  See [Damaged backups](#damaged-backups).

## What is restored

- Names and file contents.
- Holes.  Parts of a file for which the backup has no data are not written.
- Hard links.
- Symbolic links.
- Modes, with the sticky bit, and the set-gid bit of directories.  If the
  system refuses the set-gid bit, the rest of the mode is set.
- Access and modification times, with microseconds.
- Owner and group, only if the program runs as root.
- Extended attributes of files and directories, as `user.tru64.<name>`.  The
  target file system must take them.  Failures are counted and reported.

A target directory that `advfs-vrestore` makes gets the mode, times, owner and
attributes of the directory that was backed up.  One that was there before
keeps its own, and gets none of the extended attributes that the backup has for
that directory.

## What is not restored

- Devices and pipes.  They are listed, and counted when they are left out.
- Set-user-ID and set-group-ID bits of files.  The number of files is printed.
- Access control lists are not in force.  An attribute whose name starts with
  `DEC_ACL` is stored like the others, as `user.tru64.DEC_ACL...`, and a line
  says how many files and directories had one.
- Quotas.  A line says that they were left out.
- Extended attributes of symbolic links.  A line says how many links had some.

## Damaged backups

A save-set is a row of blocks of one size.  `vdump` can add a spare block after
every few blocks (`-I` shows the number).  With spare blocks, one damaged block
in each such group is restored, and a line says how many blocks were restored.
Two damaged blocks in one group are lost.

Without spare blocks only the headers of the blocks are checked.  Damaged data
of a file is then copied as it is, and nothing is reported.

When blocks are lost, the program goes on with the next good one.  A file with
missing data is copied as far as possible:

- `<file>: <n> bytes inside of it are lost, they are 0 now`.  The file has its
  full size.
- `<file>: only the first <n> of <m> bytes can be read`.  The file is cut
  there.  This is what happens if the program cannot tell where the data behind
  the lost blocks belongs, as is usual in a compressed backup.

A file whose description (its name and attributes) was in a lost block is not
restored, and no message names it.  Treat every message about missing blocks as
a sign that whole files can be missing.  Compare with a list of the files if
you have one.

### lost+found

The directory `lost+found` in the target gets what has no place:

- files and directories whose directory is not known, because its record is
  lost or damaged,
- files and directories with a name that is empty, `.`, `..`, has a `/`, or
  is longer than 255 bytes,
- files and directories whose name is taken by something else,
- directories more than 512 levels deep.

They are named `#<inode>`, after their number in the backed-up file system.
The old name is not kept.  A directory keeps what is in it.  If the target
already has a `lost+found`, the new one is `lost+found.1`, and so on.

## Messages

Messages go to standard error.  A message that starts with a path is about that
file.  With `-t`, a file with missing data is named `inode <n>`.

| Message | Meaning |
|---------|---------|
| `This is not a backup made by vdump.` | No block header was found at the start. |
| `The format of this backup is too new.` | The format is newer than 5.1. |
| `<input>: <reason>` | An input cannot be opened or read. |
| `The end of the backup is missing.` | No end record was seen.  Also if a tape was not given. |
| `<n> block is missing before block <m>.` or `<n> blocks are missing ...` | These blocks are lost.  Also if a tape was left out. |
| `Block <n> is damaged, the rest of it is left out.` | A record in the block cannot be right. |
| `There is something else behind the end of the backup, it is left out.` | For example another save-set. |
| `Another backup starts here, it is left out.` | A block of another save-set came before the end of this one. |
| `<n> damaged blocks were restored.` | The spare blocks were used.  Not a problem. |
| `Block <n>: a file, link or directory has a damaged record and is lost.` | Its name or attributes cannot be read. |
| `Inode <n> has mode <m>, which is not that of its record.` | The type is taken from the record. |
| `Block <n> is there again; it is left out.` | A tape had it twice.  Nothing is lost. |
| `At least <n> blocks are missing before block <n>.` | Block numbers have 16 bits, so it can be 65536 more. |
| `<file>: <error>; going on behind it.` | A place on the disk or tape cannot be read.  A spare block restores it if there is one. |
| `<file>: too many errors, the rest of it is left out.` | Save what can be read of it with another program first. |
| `Inode <n> has a name that is not possible.` | It goes to `lost+found`. |
| `Directory <n> is there twice.` | The second record is ignored. |
| `There is data without a file.` | The data is dropped. |
| `Data of inode <n> has a wrong place.` | The position in the file cannot be right. |
| `Compressed data of inode <n> is damaged.` | It cannot be decompressed. |
| `Extended attributes of inode <n> are not complete.` | Part of them is missing. |
| `Extended attributes of inode <n> are damaged.` | They cannot be read. |
| `<file>: only the first <n> of <m> bytes can be read` | See [Damaged backups](#damaged-backups). |
| `<file>: <n> bytes inside of it are lost, they are 0 now` | See [Damaged backups](#damaged-backups). |
| `<path>: there is something else with this name` | A directory goes to `lost+found`. |
| `<path>: there is something else with this name, look for #<n> in lost+found` | The same for a file or link. |
| `<name>: its directory is not in the backup, look for #<n> in lost+found` | The record of the directory is lost. |
| `<name>: it is below itself, look for #<n> in lost+found` | The records of some directories are damaged. |
| `<name>: it is too deep, look for #<n> in lost+found` | It is below more than 512 directories. |
| `<path>: it has <n> bytes, but its size is given as <n>` | All bytes are copied. |
| `<path>: this is another name of a file that was not copied:` | A hard link without its first name.  The next line names that one. |
| `<path>: not in the backup` | Nothing matches this `-i`. |
| `<path>: directory not made: <reason>` | What is in it is not copied either. |
| `<path>: not created: <reason>` | The file or link was not made. |
| `<path>: not complete: <reason>` | Writing the file failed.  What was written stays under its name, and the file is not counted.  Unless the file is too large for the target, the run stops. |
| `<path>: not complete` | The run stopped while the file was written.  It stays under its name and is not counted. |
| `<path>: size not set: <reason>` | The file cannot be cut or extended to its size. |
| `<path>: owner not set: <reason>` | Also `mode`, `times` and `attributes`. |
| `<path>: <n> extended attributes not set` | The target did not take them. |
| `<dir>: not empty` | The target has files. |
| `<dir>: not a directory` | The target is a file or a symbolic link. |
| `<dir>: belongs to another user, give a new directory` | |
| `<dir>: others can write to it: <reason>` | The mode of the target cannot be changed, and others can write to it. |
| `<n> devices or pipes were left out.` | |
| `Set-id bits of <n> files were left out.` | |
| `<n> files or directories had an access control list.  ...` | See [What is not restored](#what-is-not-restored). |
| `Extended attributes of <n> symbolic links were left out.` | |
| `Quotas were left out.` | |
| `Not all names could be written: <reason>` | Standard output failed. |
| `There are too many directories.` | The run ends with status 2. |
| `Out of memory.` | |

The last line of `-t` and `-x` is `<n> files found, <m> problems` or
`<n> files copied, <m> problems`.  The number of files counts files, symbolic
links and hard links, not directories.  Devices and pipes are only counted with
`-t`.  `, stopped early` is added if writing failed, or if memory ran out while
the backup was read.  It is also added if a part of the input could not be
read, although the program then goes on with the rest.

## Examples

These backups were made by the writer of the test program, not by `vdump`.

```
$ advfs-vrestore -I home.vd
Format version:   5.1
Directory:        /usr/users
Made:             2001-04-03 05:04:05 UTC
Block size:       8192
Compressed:       no
Spare blocks:     one for each 4
Blocks:           8, 0 lost, 0 restored
Directories:      2
Files:            3, 40012 bytes
Symbolic links:   1
Hard links:       1
Devices, pipes:   1
Quota records:    0

$ advfs-vrestore -t -v home.vd
drwxr-xr-x   1  1000  1000          512 2001-04-03 05:04:07 .
-rw-r-----   1  1000  1000            6 2001-04-03 05:04:15 hello.txt
lrwxrwxrwx   1  1000  1000           11 2001-04-03 05:04:20 latest -> docs/report
-rwsr-xr-x   1  1000  1000            6 2001-04-03 05:04:18 tool
prw-r--r--   1  1000  1000            0 2001-04-03 05:04:21 pipe
drwxr-x---   1  1000  1000          512 2001-04-03 05:04:08 docs
-rw-r--r--   1  1000  1000        40000 2001-04-03 05:04:16 docs/report
-rw-r-----   1  1000  1000            0 2001-04-03 05:04:15 docs/greeting
6 files found, 0 problems

$ advfs-vrestore -x -C out home.vd
1 devices or pipes were left out.
Set-id bits of 1 files were left out.
1 files or directories had an access control list.  It is not in force, look at user.tru64.DEC_ACL*.
5 files copied, 0 problems

$ getfattr -d -m - out/hello.txt
# file: out/hello.txt
user.tru64.DEC_ACL_ACCESS="x"
user.tru64.comment="for text"
```

`docs/greeting` is a second name of `hello.txt`.  Selecting `docs` alone cannot
copy it:

```
$ advfs-vrestore -x -C out2 -i docs home.vd
docs/greeting: this is another name of a file that was not copied:
    hello.txt
1 files copied, 1 problems
```

`one-bad.vd` and `two-bad.vd` are like `home.vd`, but without the access
control list, and with damaged blocks.  One
damaged block, restored with the spare block:

```
$ advfs-vrestore -x -C o5 one-bad.vd
1 damaged blocks were restored.
1 devices or pipes were left out.
Set-id bits of 1 files were left out.
5 files copied, 0 problems
```

Two damaged blocks in one group:

```
$ advfs-vrestore -x -C o6 two-bad.vd
2 blocks are missing before block 5.
docs/report: 15776 bytes inside of it are lost, they are 0 now
1 devices or pipes were left out.
Set-id bits of 1 files were left out.
5 files copied, 2 problems
```

`tape1` and `tape2` are `home.vd` cut in two.  The second one is not given:

```
$ advfs-vrestore -x -C x4 tape1
The end of the backup is missing.
docs/report: only the first 21661 of 40000 bytes can be read
1 devices or pipes were left out.
Set-id bits of 1 files were left out.
1 files or directories had an access control list.  It is not in force, look at user.tru64.DEC_ACL*.
4 files copied, 2 problems
```

## Limits

- Tested only with backups that the test program makes.  No backup made by
  Tru64 UNIX was available.
- The formats are those up to 5.1, as the source of `vdump` describes them.
  The tests write versions 4.0, 5.0 and 5.1.  Newer versions are refused.
- Only the first save-set of the input is read.
- There is no decryption.  What the program says about an encrypted save-set
  has not been checked.
- Block sizes from 2 KiB to 2 MiB, in steps of 1 KiB, and at most 32 blocks
  for each spare block.
- More than 16 MiB of extended attributes on one file are not read.
- Not tested on NetBSD.  Outside Linux the program sets no extended
  attributes, and reports them as not set.
- Restoring owners as root has not been checked.
