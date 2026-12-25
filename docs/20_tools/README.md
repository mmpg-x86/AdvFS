# AdvFS userspace tools

**Audience:** users of AdvFS volumes and developers of the port.
**Scope:** which tool to use, how to approach a damaged volume, and how the
tools are tested.

---

## Which tool

| Task | Tool | Page |
|------|------|------|
| Make a new volume | `mkfs_advfs` | [mkfs_advfs.md](mkfs_advfs.md) |
| Check and repair, copy files out | `fsck_advfs` | [fsck_advfs.md](fsck_advfs.md) |
| Look at what is on disk, change single fields | `advfsdb` | [advfsdb.md](advfsdb.md) |
| Look at the journal, replay it | `advfs-replay` | [advfs-replay.md](advfs-replay.md) |

Build all of them with `make all` in the top directory.  The programs are
then in `tools/<name>/`.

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

   Set-user-ID and set-group-ID bits and file capabilities are not restored, and of the extended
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

`fsck_advfs`, in every mode, and `advfs-replay`, with every command, refuse a
volume of version 5 or newer and change nothing.  `fsck_advfs` exits with 8,
`advfs-replay` with 1.  The superblock has a magic number at its start, and a
second old one further on.  A volume is refused if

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
only with `-F` or after a yes.  `advfsimg-populate` writes only to a volume
whose superblock it knows.  It says `not a volume made by mkfs_advfs, or its
version is not known` and exits with 1.  `advfsdb` does not refuse the volume.
It reads it as one of version 4, so what it shows can be wrong.  It has no
command that writes.

Limit: if a change to version 5 was interrupted, and the first magic number of
the old superblock is damaged later, the volume is refused, although it is still
one of version 4.

## Limits

- Domains with several volumes are supported: give all volumes to the tool.
  `fsck_advfs` takes them as arguments.  `advfs-replay` takes the others with
  `-V`.  This has been tested with domains of two volumes that the
  Linux module made, not with more.
- `mkfs_advfs` makes single volumes only.
- Only one program at a time can change an image or a device through
  `fsck_advfs -p` or `-y` or `advfs-replay replay`.  Others are told `another program is changing it`.  On
  a file system without locks nothing is checked.
- Extended attributes are only read if the mcells that hold them are on BMT
  pages of version 4.  For version 3 the tools only say that there are some.
- The `Makefile.netbsd` builds have not been run.
- Block devices have only been tested in VMs, as virtio disks.
- The tools have not been tried on a volume made by Tru64 UNIX.  Block
  numbers there count 512-byte units.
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
