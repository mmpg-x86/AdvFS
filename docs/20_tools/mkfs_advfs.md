# mkfs_advfs: make an AdvFS volume

**Audience:** users of AdvFS volumes and developers of the port.
**Source:** [`tools/mkfs/main.c`](../../tools/mkfs/main.c), and
[`tools/mkfs/v5.c`](../../tools/mkfs/v5.c) for version 5.

---

## Synopsis

```
mkfs_advfs [-F] [-s size[kmgt]] [-l size[kmgt]] [-f fileset] <device|image>
mkfs_advfs -x v5 [-F] [-K] [-S] [-b 4k|16k|64k] [-s size] [-l size]
           [-d name] [-f fileset] <device|image>
```

`mkfs_advfs` makes a domain with one volume and one fileset.  The volume is a
block device or an image file.  An image file is created if it does not
exist.

The options and sections below are for the version 4 format, which is what
`mkfs_advfs` makes without `-x`.  For `-x v5` see [Volumes of version
5](#volumes-of-version-5).

## Options

| Option | Meaning |
|--------|---------|
| `-s size` | Size in bytes, or with `k`, `m`, `g` or `t` (powers of 1024).  Default: the size of the device or of the image. |
| `-l size` | Size of the journal, written like that of `-s`.  272k (34 pages) to 512m (65536 pages), a multiple of 8 KiB.  See [The journal](#the-journal). |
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

## What happens to old data

For an image file the old content is thrown away, and the file gets the new
size.  If the file system cannot hold a file of that size, the image stays as
it is.

On a block device the first 32 blocks and the last 1 MiB of the volume are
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
knows it: an AdvFS volume, another file system, ZFS, bcache, a partition table
(also GPT on sectors of 4 KiB), a BSD disklabel, a RAID, LVM or LUKS member, or
swap space (also with a hibernated system).  Else it says `data`.  It says `an
end that cannot be read` if it cannot read where a RAID or GPT signature can
be.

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

## Volumes of version 5

**EXPERIMENTAL.**  `mkfs_advfs -x v5` makes a volume of [format version
5](README.md#format-version-5).  The format can still change, and then nothing
can read such a volume any more.  Use it for development only.  The Linux module
mounts it read-only, and writes it only with the mount option `experimental`, on
Linux 6.17 or later.

| Option | Meaning |
|--------|---------|
| `-b size` | Block size: `4k` (default), `16k` or `64k`. |
| `-l size` | Size of the log.  At least 2 MiB, with 16k blocks 8 MiB, with 64k blocks 32 MiB.  At most 256 MiB and a quarter of the volume.  It is rounded down to 64 KiB. |
| `-d name` | Name of the file system, up to 63 bytes.  Default: empty. |
| `-f name` | Name of the fileset, 1 to 31 bytes.  Default: `default`. |
| `-s size` | As for version 4. |
| `-F` | As for version 4. |
| `-K` | Do not discard the device first. |
| `-S` | Do not write the whole log.  For image files that have to stay small. |

Without `-l` the log is 1/128 of a volume below 8 GiB, but at least the minimum
above.  From 8 GiB on it is 1/2048 of the volume, at least 64 MiB and at most
256 MiB.

`mkfs_advfs` writes zeros over the whole log, so that the log owns its space on
a thin pool or in a sparse image.  Else a write to a new part of the log can
fail when the pool is full, and the volume loses its log.  These are plain
writes, after the discard.  If they fail, `mkfs_advfs` fails and the volume is
not valid.  With `-S` only the two ends of the log are written.  The upgrade
with [`fsck_advfs -U`](fsck_advfs.md#upgrading-a-volume-to-version-5) always
writes the whole log.  `-K` and `-S` without `-x v5` are refused with
`mkfs_advfs: -K and -S are for version 5`.

```
$ mkfs_advfs -x v5 -s 64m v.img
mkfs_advfs: v.img (version 5, EXPERIMENTAL: 16384 blocks of 4096 bytes, log of 2 MiB)
```

The new file system has one volume and one fileset with an empty root folder,
and an empty log.  A 20th of the volume, at most 64 MiB, is noted as reserved
for metadata.

`mkfs_advfs` writes everything but the header first and reads it again with a
complete check of version 5.  A volume with an error or a leak gets no header,
so it is never valid.  Then it writes the two copies of the header, and the
header at byte 131072 last.

The smallest volume is 8 MiB with blocks of 4 KiB, 32 MiB with 16 KiB and
128 MiB with 64 KiB.  A smaller one is refused because of the log, for example
`a log of 2 MiB needs a volume of 8 MiB`.

With blocks of 64 KiB the system should have at least 4 GiB of memory.  Even
with more, a write can fail with "no memory" when memory is fragmented, as on
XFS with blocks of that size.  Blocks of 4 KiB do not have this problem.

On a drive with sectors larger than the block size it warns, because a power cut
can destroy more than one block: `<device> has sectors of <n> bytes: ...
better use -b <size>`.  Sectors larger than 64 KiB are refused.

What is said above about [old data](#what-happens-to-old-data) holds here too.
On a block device `mkfs_advfs` also discards the range of the new volume, unless
`-K` is given.  This happens after all checks and questions.  Before the discard,
`mkfs_advfs` clears the start of the device, with the superblock, the header and
its near copy, and the far copy of an old volume of version 5.  It also clears
page 32 (byte 262144), where the metadata of version 4 starts.  `fsck_advfs` can
make a lost superblock again from that page.  Then `mkfs_advfs` flushes the
device.  So a power cut in the discard does not leave an old header without its
metadata, or that page of an old volume.  After the discard it clears the same
places again, with the rest that it always clears.  With `-K` they are cleared
once.

Nothing behind the end of the volume is discarded.  A device that has no discard
is no error.  If a discard fails, `mkfs_advfs` says `the device cannot be
discarded: <reason>` and goes on.  It does not depend on what discarded blocks
contain.  Image files are emptied instead, as with version 4, also with `-K`.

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
- The smallest volume is 433 blocks (3464 KiB).  With `-l` it is larger,
  because the volume has to hold the journal too: 482 blocks (3856 KiB) for
  `-l 272k`.  The storage bitmap, and the journal behind it, start 40% into a
  large volume, so the journal has to fit in what is left.
- The largest volume is 4294967294 blocks of 8 KiB (32 TiB less 16 KiB).  A
  larger size is refused with `size too large`.  A larger device needs `-s`.
- On a block device, `-s` must not be larger than the device.
