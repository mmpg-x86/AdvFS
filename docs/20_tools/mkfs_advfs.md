# mkfs_advfs: make an AdvFS volume

**Audience:** users of AdvFS volumes and developers of the port.
**Source:** [`tools/mkfs/main.c`](../../tools/mkfs/main.c).

---

## Synopsis

```
mkfs_advfs [-F] [-s size[kmgt]] [-l size[kmgt]] [-f fileset] <device|image>
```

`mkfs_advfs` makes a domain with one volume and one fileset.  The volume is a
block device or an image file.  An image file is created if it does not
exist.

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
size.  On a block device the first 32 blocks and the last 1 MiB of the volume
are zeroed, so that old signatures are gone.  If the volume is smaller than the
device, the signatures of a RAID member and of a GPT partition table near the
end of the device are cleared too.

Without `-F`, `mkfs_advfs` looks at the first 264 KiB first, and near the end
for the signatures of a RAID member and of a GPT partition table.  Other data
is not seen: a target with zeros in the first 264 KiB and neither of these at
the end is overwritten.

| What is found | On a terminal | Without a terminal |
|---------------|---------------|--------------------|
| nothing but zeros | goes on | goes on |
| an AdvFS volume or unknown data | asks | goes on |
| another file system, ZFS, bcache, a partition table, a RAID, LVM or LUKS member, swap space | asks | refuses |

Only the signatures that `mkfs_advfs` knows are recognised.  Others count as
unknown data.  An end of the target that cannot be read counts as another file
system: without a terminal it needs `-F`.

`mkfs_advfs` opens and locks the target first, and only then looks at it.  A
device that is mounted or in use, and an image that a loop device uses, are
refused, also with `-F`.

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

The line that sums up the new volume goes to standard output.  Errors and
questions go to standard error.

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
