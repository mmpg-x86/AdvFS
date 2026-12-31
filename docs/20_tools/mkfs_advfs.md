# mkfs_advfs: make an AdvFS volume

**Audience:** users of AdvFS volumes and developers of the port.
**Source:** [`tools/mkfs/main.c`](../../tools/mkfs/main.c) and
[`tools/mkfs/tru64.c`](../../tools/mkfs/tru64.c).

---

## Synopsis

```
mkfs_advfs [-FT] [-s size[kmgt]] [-l size[kmgt]] [-f fileset] <device|image>
```

`mkfs_advfs` makes a domain with one volume and one fileset.  The volume is a
block device or an image file.  An image file is created if it does not
exist.

## Options

| Option | Meaning |
|--------|---------|
| `-s size` | Size in bytes, or with `k`, `m`, `g` or `t` (powers of 1024).  Default: the size of the device or of the image. |
| `-T` | Make a volume [in the layout of Tru64 UNIX](#volumes-in-the-layout-of-tru64-unix).  This is not the default. |
| `-l size` | Size of the journal, written like that of `-s`.  272k (34 pages) to 512m (65536 pages), a multiple of 8 KiB.  With `-T` the limits [differ](#sizes).  See [The journal](#the-journal). |
| `-f name` | Name of the fileset, 1 to 31 bytes.  Default: `default`. |
| `-F` | Overwrite what is there, without asking. |
| `-b 8192` | Accepted.  The block size is always 8192, and other values are refused. |
| `-d name` | Accepted and printed, but not stored.  The on-disk format has no place for a domain name. |

The size can also be given after the image, as in `mkfs_advfs x.img 64m`.

## The journal

With `-l`, `mkfs_advfs` makes the journal with the volume, behind the storage
bitmap, and fills it with zeros.

Without `-l` the new volume has no journal.  The first mount for writing by the
Linux module makes one, of 512 pages, or of 256, 128 or 64 if there is no
room for that.

This section does not hold with `-T`.  See
[Volumes in the layout of Tru64 UNIX](#volumes-in-the-layout-of-tru64-unix).

## What happens to old data

For an image file the old content is thrown away, and the file gets the new
size.  If the file system cannot hold a file of that size, the image stays as
it is.

On a block device the first 33 blocks and the last 1 MiB of the volume are
zeroed, so that old signatures are gone.  If the volume is smaller than the
device, the last 1 MiB of the device is zeroed too.  If that fails,
`mkfs_advfs` says `cannot clear the end of the device` and goes on.

Without `-F`, `mkfs_advfs` looks for data first:

| Target | Where it looks |
|--------|----------------|
| image file | all of it, but not its holes |
| block device | the first 264 KiB, 256 KiB at 1 MiB, 2 MiB, 4 MiB and each further doubling, and the last 1 MiB |

Limit: on a block device, data elsewhere is not seen.  A device that is zeros
in all of these places is overwritten.

| What is found | On a terminal | Without a terminal |
|---------------|---------------|--------------------|
| nothing but zeros | goes on | goes on |
| anything else | asks | refuses |

The question, and the message of a refusal, say what is there if `mkfs_advfs`
knows it: an AdvFS volume (also one of Tru64 UNIX), another file system, ZFS,
bcache, a partition table (also GPT on sectors of 4 KiB), a BSD disklabel, a
RAID, LVM or LUKS member, or swap space (also with a hibernated system).  Else
it says `data`.  It says `an end that cannot be read` if it cannot read where a
RAID or GPT signature can be.

A [volume of format version 5](README.md#format-version-5) is called
`an AdvFS volume of version 5`, if its superblock has the magic number of that
version.  As other data, it is replaced only with `-F` or after a yes.

`mkfs_advfs` asks on `/dev/tty`, so the question is seen also if the messages
go to a file.  It asks only if standard input is a terminal.

`mkfs_advfs` opens and locks the target first, and only then looks at it.  A
device that is mounted or in use, and a block device or an image that a loop
device uses, are refused, also with `-F`.  `mkfs_advfs` looks for a loop device
again after the question.

## Checks

The journal of `-l` is emptied first.  Metadata is read back after it is
written.  Then `mkfs_advfs` runs the checker of `fsck_advfs` on the new volume,
with the superblock in memory only.  Any error or leak makes it fail.

The superblock is written last, after the check.  So a volume that fails the
check, or that `mkfs_advfs` did not finish, does not get one.  If
`mkfs_advfs` fails after it started to write, it also clears the block of the
superblock.

With `-T` the checks are [different](#how-it-is-made).

## Volumes in the layout of Tru64 UNIX

```
$ mkfs_advfs -T -s 64m t.img
mkfs_advfs: t.img (8192 blocks, domain 'default')
```

With `-T`, `mkfs_advfs` makes a volume in the layout of Tru64 UNIX, on-disk
version 4.  It is meant to be what Tru64 has after `mkfdmn` and `mkfset`, and
after the fileset was mounted and unmounted once.

No Tru64 system was available.  HP's `fixfdmn -n` finds nothing wrong on the
new volumes that were [tried](#what-was-tried).  Nobody has mounted such a
volume on Tru64.

`-T` is not the default yet.

### What can read it

| Program | What it does with the volume |
|---------|------------------------------|
| Linux kernel module | Mounts it read-only. With the option `tru64_write`, which is for tests only, it overwrites blocks that a file already has, changes the size and owner of files, and makes new files and names. It does not remove or rename files. |
| [`fsck_advfs -n`](fsck_advfs.md#the-check) | Checks it. |
| [`fsck_advfs -p`, `-y`](fsck_advfs.md#writing-the-log--p-and--y) | Writes its log to it, for example after a crash. |
| [`fsck_advfs -S`](fsck_advfs.md#volumes-of-tru64-unix) | Copies the files out. |
| [`advfs-migrate`](advfs-migrate.md) | Copies the files to a new volume. |
| [`advfsdb`](advfsdb.md#volumes-made-by-tru64-unix) | Shows what is on it, and copies its files or its [metadata](advfsdb.md#copying-volumes-of-tru64-unix). |
| [`advfs-replay`](advfs-replay.md#volumes-made-by-tru64-unix) `scan`, `dump`, `verify`, `replay --dry-run` | Shows the log. |

The other tools refuse it, and so does `advfsdb`
with `--rw` or with `log`, `export`, `frag`, `repair` or `poke`.

```
$ advfsdb --rw t.img ls
t.img: a volume made by Tru64 UNIX; only "fsck_advfs", which checks it and saves its files, "advfs-migrate", which moves them to a new volume, and "advfsdb" without --rw, which shows it, can use it.  Nothing was changed
```

### What is on the new volume

- A domain of one volume, with an empty log.
- One fileset, named by `-f`.
- The root directory, owned by user 0 and group 0, mode 0755.
- The directory `.tags`, mode 0700.
- The files `quota.user` and `quota.group`, user 0, group 20, mode 0640, 8 KiB
  each.

There is no `lost+found`.

The fileset has the flag that keeps small files and the ends of files out of
frags.  The Linux module cannot make frags yet.

The times on the volume are the time when it was made.  `-d` and `-b 8192` are
accepted, as without `-T`.

### Sizes

| What | Limit |
|------|-------|
| Smallest volume | 876 blocks (7008 KiB) with the default log.  A larger log needs a larger volume. |
| Largest volume | 268435455 blocks (2 TiB less 8 KiB).  The layout counts blocks of 512 bytes in 32 bits. |
| Log (`-l`) | 512 pages (4 MiB, the default) to 65532 pages (524256 KiB).  The number of pages is a multiple of 4. |

A log is always made, also without `-l`.

```
$ mkfs_advfs -T -s 64m -l 2m a.img
mkfs_advfs: a journal has 512 to 65532 pages of 8192 bytes, and a multiple of 4
$ mkfs_advfs -T -s 1m a.img
mkfs_advfs: size too small for the metadata and the journal (min 876 pages)
```

### How it is made

The question about old data, the locks and the clearing of old signatures are
the same as without `-T`.

Each page is read back after it is written.  Then the new volume is read with
the code that `fsck_advfs -S` uses for volumes of Tru64.  It must find no
problem and one fileset.  The check of `fsck_advfs` is not run.

The superblock comes last.  It has only the magic number of Tru64.  If
`mkfs_advfs` fails after it started to write, it clears the pages of the
superblock and of the first table of metadata.

### What was tried

- `fsck_advfs -S` and `advfsdb metadump` read a new volume of 64 MiB.
- HP's `fixfdmn -n` finds nothing on volumes of 8 MiB, 64 MiB, 3 GiB with a
  log of 64 MiB, 2047 GiB, and the smallest one.
- The recovery of HP's kernel replays nothing on the first three.

`fixfdmn` does not look at everything.  See
[tests/hp-tools/README.md](../../tests/hp-tools/README.md).

The script `tests/vm/tru64-mkfs.sh` mounts new volumes with the Linux module in
a virtual machine.

## Examples

```
$ mkfs_advfs -s 64m x.img
mkfs_advfs: x.img (8192 blocks, domain 'default')

$ mkfs_advfs -s 64m -d mydom -f data y.img
mkfs_advfs: y.img (8192 blocks, domain 'mydom')

$ mkfs_advfs -s 64m -l 4m j.img
mkfs_advfs: j.img (8192 blocks, domain 'default')
```

A file with an ext4 file system on it, in a script:

```
$ mkfs_advfs ext.img </dev/null
mkfs_advfs: ext.img has ext2, ext3 or ext4 on it, use -F to overwrite it
mkfs_advfs: nothing written
```

On a terminal:

```
$ mkfs_advfs p.img
p.img has an AdvFS volume on it.  Overwrite it? (y/N) n
mkfs_advfs: nothing written
```

Refused arguments:

```
$ mkfs_advfs -s 64m -b 4096 z.img
mkfs_advfs: the block size is always 8192
$ mkfs_advfs -s 100k z.img
mkfs_advfs: size too small for the metadata (min 433 pages)
$ mkfs_advfs -s 64m -l 100k z.img
mkfs_advfs: a journal has 34 to 65536 pages of 8192 bytes
$ mkfs_advfs -s 64m -l 512m z.img
mkfs_advfs: size too small for the metadata and the journal (min 68800 pages)
```

The line that sums up the new volume goes to standard output.  Errors go to
standard error, and the question to `/dev/tty`.

## mkfs.advfs

[`tools/mkfs/mkfs.advfs`](../../tools/mkfs/mkfs.advfs) is a wrapper for
xfstests and `mkfs(8)`.  It runs the `mkfs_advfs` that is in the same directory
and passes all options on.  The options can be in front of the target or behind
it:

```
$ mkfs.advfs x.img </dev/null
mkfs_advfs: x.img has an AdvFS volume on it, use -F to overwrite it
mkfs_advfs: nothing written
$ mkfs.advfs x.img -F
mkfs_advfs: x.img (8192 blocks, domain 'default')
```

## Exit codes

| Code | Meaning |
|------|---------|
| 0 | The volume was made and passed the check. |
| 1 | Anything else, including wrong usage. |

## Limits

- One volume and one fileset.
- The sizes below are for volumes without `-T`.  For `-T` see [Sizes](#sizes).
- The smallest volume is 433 blocks (3464 KiB).  With `-l` it is larger,
  because the volume has to hold the journal too: 482 blocks (3856 KiB) for
  `-l 272k`.  The storage bitmap, and the journal behind it, start 40% into a
  large volume, so the journal has to fit in what is left.
- The largest volume is 4294967294 blocks of 8 KiB (32 TiB less 16 KiB).  A
  larger size is refused with `size too large`.  A larger device needs `-s`.
- On a block device, `-s` must not be larger than the device.
