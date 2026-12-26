# Volumes for the upgrade to version 5

Volumes of version 4 that the module has filled. `tests/unit/test_upgrade_plan`
makes the metadata of version 5 for them in a copy, checks it, and compares all
files. `tests/unit/test_upgrade_run` upgrades `names` and simulates power cuts.

- `kinds` has files of all kinds: sizes around the ends of blocks, holes, blocks
  behind the end, link targets, devices, attributes, access lists, flags and
  quotas.
- `names` has a large folder, and one below another 300 times.
- `pieces` has two files of thousands of pieces.

`make.sh` made them in a VM, with some larger volumes that are not here. The
directory for the images needs `fill.py` from here and `list.py` from
`tests/old-volumes`:

    ADVFS_TEST_IMAGES=<directory> QEMU_MEM=8000 scripts/qemu-xfstests.sh \
        -t 1700 -s 1G -o <results> <bzImage> <advfs.ko> tests/upgrade/make.sh

They are then in `volumes` in the results. To try them:

    tests/unit/test_upgrade_plan -v <volume>...

Pack new ones with `xz -9e`.
