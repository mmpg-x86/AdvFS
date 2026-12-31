# Unwritten space: what the two version 4 layouts can do without it

Status: decided on 2026-12-30 by the maintainer: the seven tests are listed as
not applicable. The own version 4 keeps writing zeros. The rest of the
recommendation is not implemented.

"Unwritten" means that a file has blocks which read as zeros although nobody
wrote zeros to them. Neither the project's own version 4 nor the
[Tru64 layout](tru64_layout.md) has a mark for it. [Version 5](format_v5.md) has
one, but it is a separate format outside main. Seven xfstests ask for the mark:
generic/009, 092, 094, 677, 679, 796 and 797.

The project's own version 4 will be retired once xfstests run on the Tru64
layout ([roadmap](linux_production_roadmap.md)). So the choice matters most for
the Tru64 layout.

## Today

Read in the code and in test output:

- Own version 4: `fallocate()` takes blocks and writes zeros
  (`advfs_fill_range()` in `advfs_file.c`). The label is the only thing in which
  the seven tests differ from what they expect, "data" in place of "unwritten".
  Checked on the results of a run on 6.18: six outputs are equal once the label
  is ignored. generic/094 stops at the first missing label, so it ran once more
  with a checker that does not look for it, 200 rounds with and 200 without
  syncing, and passed.
- generic/757 is very slow for the same reason: the zeros are real writes. In a
  test run its first replay round wrote 802 blocks of 1 MB, and there can be up
  to 100 rounds.
- Tru64 layout: no `fallocate` at all
  ([limits](tru64_write_steps.md#known-limits)). The seven tests need the
  `falloc` command, so they should say "not run". This has not been run.

## What others do

**Tru64** (HP's source in `advfs-bsd/legacy-msfs/dist`):

- A search found no `fallocate`, `posix_fallocate` or fcntl that reserves space
  for users. `ADVFS_TESTSTORAGE` takes blocks without clearing them, but only
  in builds with `ADVFS_NO_ZERO_ALLOCATE`, "in test filesystems".
- A file that is written in order gets up to 16 pages of 8 KB ahead of its end,
  at most a quarter of the page number (`fs_write_add_stg()`; not with quotas
  or direct I/O). These pages are cleared in the cache (`fs_zero_fill_pages()`),
  not necessarily on disk before the transaction. The file size keeps readers
  from them, and truncation removes them.
- An HP design paper,
  [AdvFS user file pre-allocation](https://www.slideshare.net/slideshow/advfs-user-file-preallocation/248313412),
  was seen only as a search result and not read. It seems to be about HP-UX.
  Whether Tru64's C library had `posix_fallocate()` was not found.

**Linux FAT** has no such mark either (`fat_fallocate()` in `fs/fat/file.c`).
Without `KEEP_SIZE` it extends the file and writes zeros. With `KEEP_SIZE` it
adds clusters behind the end and does not clear them. It refuses all other modes.

**Programs**, from public sources:

- If the file system says `EOPNOTSUPP`, glibc's `posix_fallocate()` writes into
  each block itself. The
  [man page](https://man7.org/linux/man-pages/man3/posix_fallocate.3.html) calls
  this inefficient, says that concurrent writes can be overwritten with zeros,
  and that `O_APPEND` and `O_WRONLY` give `EBADF`. See also
  [glibc bug 15661](https://sourceware.org/ml/glibc-bugs/2013-06/msg00170.html).
  [musl returns the error](https://openwall.com/lists/musl/2020/09/13/2).
  Because of the fallback, XFS developers
  [discussed faking success](https://lkml.iu.edu/2511.0/06562.html) in 2025.
- PostgreSQL has its own zero writing for `EINVAL` and `EOPNOTSUPP`, but with
  glibc [does not see the error](https://www.postgresql.org/message-id/4aa3d83d-9630-61ac-85a7-a55490be49a6%40gmx.net).
  In 2026 it got
  [`file_extend_method=write_zeros`](https://www.postgresql.org/message-id/E1voE6V-001P2S-2c%40gemulon.postgresql.org),
  for trouble with btrfs and XFS.
- MariaDB calls `fallocate(2)` and
  [writes zeros itself](https://github.com/MariaDB/server/commit/ee1407f74dc063a851e1fe41b980ccc1ce4c01bb)
  on `EOPNOTSUPP`.
- MySQL has had failures on ext3, which has no `fallocate`
  ([74167](https://bugs.mysql.com/bug.php?id=74167), with `O_DIRECT`,
  [102384](https://bugs.mysql.com/102384), at initialization).

## Options

| | A: write zeros | B: refuse | C: reserve behind the end without clearing |
|---|---|---|---|
| What it does | As own version 4 today | `EOPNOTSUPP` for plain and `KEEP_SIZE` preallocation | As FAT with `KEEP_SIZE`; inside the file as A |
| Programs see | Success, zeros | glibc emulates. musl and direct callers get the error. MariaDB writes zeros. Some MySQL versions may fail | Success, zeros |
| Later writes and `ENOSPC` | Space is there | Through glibc: space is there once the call succeeds, with the race. Direct callers: nothing reserved | Space is there |
| Speed | Time grows with the size. Data is written twice | No less is written through glibc, with one system call for each 4 KiB or less | Fast behind the end, else as A |
| Seven tests | Fail, or are listed as not applicable | Not run by themselves | Still do not all pass |

**A.** No race and right contents. Overwrites in place cannot run out of space.

**B.** The tests go away only because a working feature is taken away. About
130 generic tests ask for `falloc` (counted in the test sources), so more than the
seven would stop running on own version 4.

**C.** The risk is that old data of other files shows through, if a crash or a
bug moves the size before the blocks are cleared. The order must be right in
writing and in log replay, and `fsck_advfs` and HP's tools must accept such
blocks. Writing to Tru64 volumes already can leave blocks behind the end after a
crash, and clears them before the file grows over them
([steps](tru64_write_steps.md)), so a part of this exists. It is still more code
for a rare case. generic/092, 094, 679 and 796 expect the mark on blocks inside the
file, which C writes as data. 677 and 797 only have it behind the end. They
might pass if `FIEMAP` reported all blocks behind the end as unwritten, which
stays true after a remount. This was not tried.

**D, rejected:** report "unwritten" in `FIEMAP` for blocks inside the file, from
a note in memory. It would only please the tests and be false after a remount.

## Recommendation

1. **A for both layouts.**
2. In the Tru64 layout, keep refusing `fallocate` until writing there passes its
   other xfstests, then add A. Until then programs see B, and that has to be
   listed as a limit.
3. C only later, if a measurement shows a need.
4. Mark the seven tests "not run" for a format without unwritten space, through
   the [xfstests patch](../../tests/xfstests-advfs.patch), with the reason
   printed. They never count as passed. Done: the tests look at the volume, so a
   volume of version 5 still runs them.
5. Keep their checks of the contents in a test of the project's own, so that
   nothing is hidden. Done: [preallocation.sh](../../tests/vm/preallocation.sh).

Not verified: anything on a real Tru64 system, the behaviour of the database
versions in use today, and the effect of each option in a test run.
