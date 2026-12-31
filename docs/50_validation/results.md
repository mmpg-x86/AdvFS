# Test results by code and format

**Scope:** what has been tested, with which code, on which format.

The logs of the test runs are not in the repository. All numbers below are as
reported by the project's test runs. Each table names the code and the format.
A version 5 number is never a result of main.

## Old formats, code on main

| Test | Format | Result |
|---|---|---|
| Public Tru64 5.1B domains, read by the module | Tru64 3 and 4 | All six domains read, all 12 recorded checksums match |
| The same, `fsck_advfs -S`, by hand | Tru64 3 and 4 | All files read, no problem reported |
| 422 damaged old volumes mounted under KASAN (361 mounted) | Old formats | Nothing found, and no Tru64 volume changed by a byte |
| Fuzzing of the tools | Old formats | Three mistakes in fsck found and fixed: a damaged attribute header passed as clean, a damaged map header where `-y` freed the file, and lost empty files |
| About 120,000 damaged volumes through the copy tools (rescue, migrate) | Old formats | No crash, nothing written outside the target |

Version 1 has no real volume. Its test only changes the number of a generated
version 2 volume, see
[tests/old-volumes](../../tests/old-volumes/README.md).

What runs from the repository: `make test`, `make tru64`, `make tru64-judge`,
`make fuzz`, the journal simulator in [tests/logsim](../../tests/logsim/README.md),
the KUnit tests of the module, and the scripts in `tests/vm/`. The public Tru64
volumes are not part of the automated tests.

## The project's own version 4, code on main

| Test | Result |
|---|---|
| First xfstests baseline, 2026-12-24, group quick | 58 pass, 86 fail of 652 |
| xfstests, as the roadmap recorded it | 464 pass, 10 fail, 326 do not apply |
| xfstests, later run, state of 2026-12-25 | 466 pass, 9 fail |

The ten failures of the older run were generic/081 (mkfs and the journal),
generic/009, 092, 094, 677, 679, 796, 797 (unwritten space) and generic/020, 486
(long attribute values). Since then the
[xfstests patch](../../tests/xfstests-advfs.patch) tells the tests the largest
attribute of AdvFS, and that this version cannot mark space as unwritten
([why](../40_design/unwritten_space.md)), so those seven count as "not run" from
2026-12-30 on. Which tests fail in the later run is not recorded here.

Creating 100,000 empty files, measured on 2026-12-25:

| Measurement | AdvFS, own version 4 | XFS |
|---|---|---|
| Written to the drive, one process | 6.7 GB | 30 MB |
| Flushes, one process | 13,057 | 9 |
| Processor time, one process | 2.9 s | 2.9 s |
| Files per second, one process | about 16,000 | about 35,000 |
| Files per second, 16 processes | about 11,000 | about 123,000 |

About 67 KB of journal were written for each empty file. The likely reasons,
not proven one by one: a whole 8 KiB journal page for every record, a
transaction of its own for each file record stored in the background, and one
lock for all transactions. Another run of the same day, on one machine, gave
14,000 and 11,000 for AdvFS and 36,000 and 125,000 for XFS. Large reads and
writes matched ext4 and XFS at about 2 GB/s.

## Version 5 branches (code not on main, paused)

Format version 5, see [format_v5.md](../40_design/format_v5.md).

### xfstests, generic group

811 generic tests exist, 801 were selected.

| Block size | Kernel | Pass | Fail | Not run |
|---|---|---|---|---|
| 4 KiB | Normal and KASAN | 508 | 0 | 293 |
| 16 KiB | | 496 | 1 (generic/042) | |
| 64 KiB | | 491 | 3 (042, 500, 563: log size, thin pool) | |

The 293 not run with 4 KiB blocks: 199 need shared blocks, 28 encryption, 20
swapping contents, 13 fs-verity, 10 atomic writes, 7 DAX, and 16 single cases.

### Crashes, size and damage

| Test | Result |
|---|---|
| Power cuts under KASAN, 12 hours | 1,033 rounds, 609 power cuts, nothing found |
| Model of the log, before kernel code | 1,000,000 simulated histories |
| Large sizes | 64 TiB volume with 20 million pieces and 50 million names, 8 EiB file, 255 volumes, 1 PiB mounted, 16 PiB in the tools: clean |
| Fuzzing of the version 5 library code, two rounds | About 130 million inputs, no access out of bounds, no change of the format needed |
| 710 damaged volumes mounted under KASAN (608 mounted) | Nothing found |

The power cut run in the first row proves less than it seems. The simulated
disk kept nearly all data that had not been written out at the moment of the
cut, so few changes were really lost. A new long run with corrected disks is
planned.

### Speed

Several transactions at a time, 8 processes, RAM disk, files per second:

| Work | Before | After |
|---|---|---|
| Create | 56,000 | 145,000 |
| Delete | 23,000 | 61,000 |
| Write | 30,000 | 46,000 |

Before that work, with 32 processes: create 52,000 per second (ext4 205,000),
delete 21,000 (ext4 131,000). A folder with 4 million names was created in 81 s
(ext4 106 s).

## HP's tools as judges

The code is on main, see [tests/hp-tools](../../tests/hp-tools/README.md). The
volumes are in Tru64 layouts.

| Volumes | Result of `fixfdmn -n` |
|---|---|
| Six public Tru64 5.1B domains, versions 3 and 4, copies | Exit status 0. In the two single-volume domains it wants to "correct" a good file |
| Twelve generated version 4 domains | Exit status 0 |
| Generated version 3 domains | Found a real mistake in them. With aligned places 14 of 16 pass |
| Version 2 | Refused, it knows 3 and 4 only |
| One changed byte, 120 tries on each of three volumes | 43, 65 and 59 percent reported |

HP's log recovery replays generated logs of versions 3 and 4, and every byte is
compared. The same test compares what the replay of the tools sees. HP's code
also replays records that the writer in `lib/advfs` makes, also with pages
missing or torn, see
[`tests/hp-tools`](../../tests/hp-tools/README.md#the-recovery-of-hps-kernel).
That test uses the library alone. On 2026-12-30 it passed with the seeds 1, 101,
202 and 303, each for 30 random logs of both versions. Three mistakes that were
put into a copy of the writer made it fail.

### Writing by the module

[`tests/vm/tru64-write.sh`](../../tests/vm/tru64-write.sh) writes to copies of
generated Tru64 volumes with the mount option `tru64_write`, and compares each
byte with what may change.

| Measurement | Result |
|---|---|
| Volumes written | 11, all generated |
| Writes | 9,407 |
| HP's recovery code on the logs that the module wrote | Accepted and replayed them |
| Failures on a fast kernel | 0 |
| Failures on a kernel with KASAN and lockdep | 0 |

These figures predate the buffer lifetime fix. The [simulator](../../tests/t64sim/README.md)
now checks reference ownership during replay writeback before each batch.

### Using and freeing space, 2026-12-30

Code of the former branch `kernel/tru64-space`, on main since PR 73.
The volumes are generated ones in the Tru64 version 4 layout, written with
`tru64_write`. See [tru64_write_steps.md](../40_design/tru64_write_steps.md).

The power cut [simulator](../../tests/t64sim/README.md), now with freed data and
alone transactions: 20,000 histories, no failures.

VM tests, on Linux 6.18.44 and mainline, with KASAN and lockdep:

| Test | Result |
|---|---|
| `tru64-space.sh`, `v4-basic`, `v4-extents`, `v4-sparse` | Passed on both |
| `tru64-crash.sh`, the same three volumes | Passed on both |
| `tru64-write.sh` | Passed on both |
| `tru64-damage.sh`, `tru64-mkfs.sh`, `tru64-volume.sh` | Passed on both |
| `tru64-images.sh` | All listings equal but one, see below |

[`tru64-space.sh`](../../tests/vm/tru64-space.sh) and its crash part are judged
by `check.py`, by HP's `fixfdmn` and by HP's log recovery.
It also lets the writes of new blocks fail. Without the check for that, the file
gets a size with blocks that have old contents of the disk.

`tru64-damage.sh` found an array index that was used before its check, in
the code that reads the log. The fix is on main
([PR 72](https://github.com/mmpg-x86/AdvFS/pull/72)).

`tru64-images.sh` reports `v4-mkfsbig` as different, because its listing in the
local corpus is an empty file. It failed in the same way before this code.

Mutants are copies of the code that were broken on purpose, to see if the tests
notice.

| Mutant | Noticed |
|---|---|
| New blocks are not zeroed | Yes |
| Nothing is cleared past the end | Yes |
| Freed blocks are used again too early | Yes |
| Freed blocks are given back early (simulator) | Yes |
| Freed blocks are given back after an error (simulator) | Yes |
| An alone transaction is not in its place (simulator) | Yes |
| The size is stored after a failed write of the data | Yes |
| The size is stored without a wait for the data | Yes, since PR 80 |
| The larger BMT is not put in its place first | Yes, since PR 80 |

The last two were not noticed at first. Now HP's recovery in the tests replays
with the maps from before the replay, and `tru64-space.sh` cuts the power while
dm-delay holds data back (it needs `CONFIG_DM_DELAY`). As reported in PR 80,
both mistakes are noticed, and the module without them passes.

### New files and names, 2026-12-30

Code of the former branch `kernel/tru64-create`, on main since PR 78. The volumes are
generated ones in the Tru64 version 4 layout, written with `tru64_write`. See
[tru64_write_steps.md](../40_design/tru64_write_steps.md#new-files-and-names).

VM tests, on Linux 6.18.44 with KASAN and lockdep, before the branch was
rebased:

| Test | Result | Time |
|---|---|---|
| `tru64-names.sh` | Passed | 253 s |
| `tru64-names-crash.sh` | Passed | 278 s |

[`tru64-names.sh`](../../tests/vm/tru64-names.sh) makes files, directories, hard
links, symbolic links and device nodes, also from several programs and on a full
volume. In one directory four programs made 8,800 names. The crash part cuts the
power at points of a recorded run. The images are checked by `check.py`, by HP's
`fixfdmn` and by HP's recovery code.

### xfstests on the Tru64 layout, 2026-12-31

The first run of the xfstests group quick (652 tests) with
`scripts/qemu-xfstests.sh -T`, on a Linux 6.18.44 debug kernel (KASAN,
lockdep). The code is from branches that are not on main yet (deleting,
renaming, fragments), on top of main at `eda5c8c8`. After each test
[`check.py`](../../tests/tru64-image/check.py) checks the volume.

| Pass | Not run | Fail |
|---|---|---|
| 156 | 481 | 15 |

The 15 failures:

| Tests | Cause | Now |
|---|---|---|
| 108, 409, 410, 411, 731 | Test setup: mounts made by a test itself did not have `tru64_write` | Pass, since the script and the patch know the layout |
| 321, 520, 782, 784, 790, 792 | Test setup: `quota.user` and `quota.group` in the root directory | Pass, the same way |
| 402 | Test setup: times have 32 bits of seconds | Passes, the same way |
| 563 | A real mistake: writeback was not charged to the cgroup of the writer | Passes with the fix (branch `kernel/tru64-cgroup`) |
| 805 | A mistake of the kernel's block layer; it fails on our own layout too on 6.18 | Passes on 7.4 |
| 704 | Needs direct I/O, which files on Tru64 volumes do not have yet | Open |

Why tests did not run, the largest groups:

| Needs | Tests |
|---|---|
| Reflink or dedupe | 159 |
| `fallocate` in all its forms (allocate, punch, zero, collapse, insert) | about 77 |
| Direct I/O | 42 |
| Encryption | 23 |
| Extended attributes of users | 23 |
| `shutdown` ioctl | 18 |
| exchangerange | 18 |
| ACLs | 15 |
| Swap files | 12 |
| fsverity | 10 |
| O_TMPFILE | 4 |
| NFS export | 4 |

Of these, direct I/O, `fallocate`, user attributes, ACLs, shutdown, swap files,
O_TMPFILE and NFS export are there on our own version 4 and are what is left to
do for the Tru64 layout; the others AdvFS does not have at all.

The longer group auto is not finished, so it has no result yet.

### Volumes made by the module and an independent reader, 2026-12-30

Code of main at `eda5c8c8`. The volumes are in the Tru64 version 4 layout,
except where said. No test here is on a running Tru64 system. See
[tru64_images.md](tru64_images.md#collection-of-volumes).

[`tru64-make-volumes.sh`](../../tests/vm/tru64-make-volumes.sh) made 11 volumes
on Linux 6.18.44 with KASAN and lockdep:

| Test | Result |
|---|---|
| Making the 11 volumes | Passed, no kernel report |
| HP's `fixfdmn` and `check.py` on the 11 clean volumes, `big` by hand on the host | Nothing wrong |
| The same, the 11 crashed volumes after HP's own recovery ([tests/hp-tools](../../tests/hp-tools/README.md)) | Nothing wrong |
| `tru64-images.sh`, the four large generated images, versions 3 and 4: four volumes, directories of 20,000 names | Passed |
| The 10 filesets of the public real Tru64 5.1B volumes, [independent reader](tru64_images.md#an-independent-reader) with its patch | All equal |
| `tru64-fuse.sh`, the independent reader with its patch: the generated images, the large ones, the 11 clean volumes and the 11 crashed ones after HP's own recovery | 59 filesets with 178,011 files, all equal. 5 filesets of version 2 are left out, the driver cannot read them |
| `tru64-images.sh`, the 11 crashed volumes: the module replays the log in memory and reads all files | Passed |

The independent reader ran on a kernel without KASAN, as it does not use the
module. In its first form it differed from the listings in many files. HP's
source supported our side each time, see
[the mistakes](tru64_images.md#mistakes-found-in-the-driver). No mistake of the
module, of `mkfs_advfs -T` or of the image generator was found.

Not covered: striped files, files whose data Tru64 logs, and property lists,
clones or several disks on volumes that the module has written. The module
cannot make these yet. No file was deleted or renamed on these volumes, and the
module makes no fragments and no index.

## The check of Tru64 volumes

`fsck_advfs -n` on volumes of Tru64 layouts, 2026-12-30. See
[fsck_advfs.md](../20_tools/fsck_advfs.md#the-check).

| Volumes | Result |
|---|---|
| All generated volumes | Clean. After an unclean shutdown only quota leaks |
| Real Tru64 volumes, in local tests | Clean |
| 34 volumes that the kernel module wrote | Clean |
| Versions 3 and 4, damaged by `tests/tru64-image/test-check.py` in about 30 kinds of places | The test looks for the expected message |
| What Tru64 leaves behind in versions 3 and 4: deleted files that still have blocks, ends that were cut off, a fileset that is being deleted, no fileset at all | No errors, at most leaks |

[`tests/hp-tools/test-damage.py`](../../tests/hp-tools/README.md#damaged-volumes)
changes one byte in a generated volume and asks `fsck_advfs -n` and `fixfdmn`.

| Run | Result |
|---|---|
| 10,000 volumes | Only one damage was found by `fixfdmn` alone: the domain id in the log pages differed from that of the domain. That check was then added |
| A later run, 300 volumes | Both found damage in 171, neither in 94, only `fsck_advfs` in 35, only `fixfdmn` in 0 |

## Honest gaps

- The xfstests run on volumes in the Tru64 layout used code that is not on main
  yet, and only the group quick.
- Removing and renaming files and giving fragments back are not built, so they
  are not tested.
- No real Tru64 system has looked at anything that the project wrote. Nobody in
  the project has one.
- No aged volume from real use is available. The public volumes are small test
  volumes.
- The public volumes have no index files, property lists, symbolic links, device
  files or logs that need recovery.
