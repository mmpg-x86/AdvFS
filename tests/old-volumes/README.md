# Volumes made by older modules

AdvFS volumes must keep working with every later module. The test
`tests/vm/old-volumes.sh` mounts the volumes here with the module it is given:

    scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/old-volumes.sh

For each of our own volumes it compares all files with the listing, first
read-only and then read-write. It changes some files, simulates a power
failure, mounts again and compares again. `fsck_advfs` must find nothing new,
and the header of the volume must stay as it was. It also checks that a volume
of version 5 of the format is refused, and that nothing is written to it.

A pull request that changes the format must pass this test. When a change of
the format is merged, add volumes of the module before it. Do not replace the
ones that are here.

## The files

`NAME.img.xz` is the volume and `NAME.list` has its files. `list.py` writes one
line for each:

    path|type|mode|uid|gid|size|links|mtime|target or device|md5|attributes

The names of our own volumes start with the commit of the module and the mkfs
that made them:

| Commit  | What it is                                                         |
|---------|--------------------------------------------------------------------|
| 9afbe82 | the first module, without directories below the root               |
| 1bbad26 | the last one that wrote each transaction to the journal on its own |
| 41b2490 | many transactions in one write, old records stay after an unmount  |
| 1d1c797 | the numbers of the journal start again before they run out         |

- `clean` was unmounted.
- `dirty` is a copy of the device while it was mounted, so the journal has to
  be replayed.
- `two.1` and `two.2` are a filesystem with two volumes, also with a journal to
  replay.

The module of 9afbe82 loses files when it replays its own journal, so there is
no `dirty` of it. It also leaves three errors in the volume that `fsck_advfs`
reports. The test knows these.

mkfs has never made version 3 of our format, and the module refuses it. For that
the test changes the version in the header of a volume.

`tru64-*` are volumes in the format of Tru64, version 2 to 4. They are not from
a Tru64 system: a generator made them from the description of the format. Images
of real systems do not belong into this repository.

Nobody has checked version 2 with a real volume, we have none. HP's code has
what is different: the free parts of the frag file are linked through headers of
their own. It does not say how such a group of frags was made, so that is taken
from what the code expects. `tru64-v2-frags` has only such groups. In
`tru64-v3-raised` Tru64 has raised the number to 3, which it only does in the
first page of each BMT, and has added groups of the new kind. They are the cases
`v2-small` and `v3-raised-small` of `tests/tru64-image/mktru64.py`.

Version 1 was used for field tests only, and HP's code says nothing about its
layout. With the mount option `experimental` the module reads it like version 2,
which is a guess. The test only changes the number in a volume of version 2: it
shows that the option works, and not that the guess is right.

## Making new ones

`make.sh` and `fill.py` made our own volumes. `make.sh` runs in the VM with the
old module, and the tools directory has the old mkfs:

    ADVFS_TOOLS_DIR=<old checkout>/tools ADVFS_TEST_IMAGES=$PWD/tests/old-volumes \
        scripts/qemu-xfstests.sh -s 64M -o <results> <bzImage> <old advfs.ko> \
        tests/old-volumes/make.sh

The volumes and listings are then in `volumes` in the results. Compress them
with `xz -9e` and put the commit in front of the names. The first module needs a
kernel 6.12, and its mkfs as `mkfs` in the directory of the images.
