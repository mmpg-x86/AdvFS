# advfs-volume

**Audience:** users of a mounted AdvFS who add or remove disks.
**Scope:** the four commands, what they need and what they refuse.

---

`advfs-volume` lists, adds and removes the volumes of a mounted filesystem.
The filesystem stays in use.  The work is done by the Linux module.  The
program is built by `make all` as `tools/advfs-volume/advfs-volume`, on Linux
only.

```
advfs-volume list [-b] directory
advfs-volume add [-F] [-n number] device directory
advfs-volume remove number|device directory
advfs-volume cancel number|device directory
```

`directory` is any directory of the filesystem.

| Option | Meaning |
|--------|---------|
| `-b` | `list`: sizes in bytes. |
| `-F` | `add`: overwrite whatever is on the device, without asking. |
| `-n number` | `add`: the number of the new volume.  By default it is the first free one. |

The exit status is 0 if all went well, 1 if not and 2 for wrong usage.

`add`, `remove` and `cancel` are for root.  They need a mount that can be
written.  For [format version 5](README.md#format-version-5) that is one with
the option `experimental`, on Linux 6.17 or later.

`list` is for everybody who can open the directory with version 5.  With
version 4 it reads the list from the disks, so it is for root.

## list

```
$ advfs-volume list /mnt/test
NUMBER  STATE             SIZE     USED     FREE  DEVICE
     1  in use          300.0M        -        -  /dev/loop0
     2  in use          400.0M        -        -  /dev/dm-0
```

`USED` counts also what the volume needs for itself.  With version 4, `USED`
and `FREE` are shown as `-`.  With version 5, the state of a volume can also be
`being added` or `being removed`.

The list of version 5 comes from the module.  A module that cannot give it
leads to `the module cannot tell what volumes there are`.  With such a module,
`remove` shows no amounts, and `remove` and `cancel` take only the number.

## add

```
# advfs-volume add /dev/vdb /mnt/test
/dev/vdb is volume 2 now
From now on every mount of /dev/vda needs this besides its other options, also in /etc/fstab:
  -o volumes=/dev/vdb
```

**Everything on the device is lost.**

Every later mount needs all volumes: one of them as the device, and the others
with the option `volumes=`.  Change `/etc/fstab`.  `add` prints that option.

`add` refuses these, also with `-F`:

- a file that is not a block device.  Make a loop device of an image with
  `losetup -f --show`,
- a device that is in use, for example one that is mounted,
- a device that is a volume of this filesystem,
- a path with a colon, or one of 256 bytes or more.

Without `-F`, `add` looks for data on the device, in the same places as
[`mkfs_advfs`](mkfs_advfs.md#what-happens-to-old-data).  If it finds some and
standard input is a terminal, it asks.  Else it refuses.

## remove

```
# advfs-volume remove 2 /mnt/test
What is on volume 2 goes to the others now.  Ctrl-C cancels that, and the volume is kept.
Volume 2 is removed.
The only volume left is /dev/vda, so the filesystem of /mnt/test is mounted without the option volumes= from now on.  Change /etc/fstab, too.
```

The volume is given by its number or its device.  All that is on it is moved to
the other volumes, which need enough room for it.  With version 5, `remove`
prints how much is in use and then how much is left to move.

Ctrl-C, SIGTERM or SIGHUP stops the removal.  The volume is then in use again.
With `nohup`, the end of the terminal does not stop it.
What was moved stays on the other volumes.  The same is true if the removal
fails.

These cannot be removed:

| Version | Volume |
|---------|--------|
| 5 | Volume 1. |
| 5 | The one that was mounted.  Mount by volume 1. |
| 4 | The one with the log and the one with the tag directory.  On a filesystem that `mkfs_advfs` made, that is volume 1. |
| 4 and 5 | One with blocks of a swap file that is in use. |

With version 5, a crash or an unmount during a removal leaves the volume `being
removed`.  It gets no new files.  `remove` goes on with the removal, and
`cancel` keeps the volume.

## cancel

```
# advfs-volume cancel 2 /mnt/test
Volume 2 is in use again.
```

This is only for version 5, and only for a removal that was interrupted by a
crash or an unmount.  It does not stop a removal that is running: it waits for
it to end.  To stop one, stop the `remove` program.
