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

## Databases, 2026-12-31

PostgreSQL 18.7, built from source, and MySQL 8.4.13, official binaries, run by
[`scripts/machines/db.sh`](../../scripts/machines/db.sh). One VM under QEMU/KVM
with 4 processors and 5 GB, a mainline kernel with KASAN, lockdep and kmemleak,
and no real drive. ext4 with the same setup is the comparison.

| Name below | Code | Format |
|---|---|---|
| Version 4 | Module of main at `eda5c8c8` | The project's own version 4 |
| Version 5 | Kernel module at `1d1506e3`, a branch, not main | Version 5 |

### The test suites of the databases

All that the suites write is on the tested filesystem, on an image file on the
host. The times only say what a run takes. The host was loaded very differently,
so they do not compare the filesystems.

| Suite | ext4 | Version 4 | Version 5 |
|---|---|---|---|
| PostgreSQL main, 235 tests | All pass, 376 s | All pass, 550 s | All pass, 394 s |
| PostgreSQL isolation (concurrency), 130 tests | All pass, 698 s | All pass, 814 s | All pass, 264 s |
| PostgreSQL TAP, recovery and backup, 8 folders, 1590 tests | All pass, 3110 s | All pass, 6429 s | All pass, 1780 s in two parts |
| MySQL `innodb`, `innodb_undo`, `innodb_zip` | 390 pass, 4 fail, 5854 s | 391 pass, 4 fail | 1 fail of 395, 2382 s |

The four MySQL failures are the same tests on ext4 and version 4:

- Three failed because the limit of open files in the VM was too low. With a
  higher limit they pass on ext4 and version 4. The version 5 run already had
  that limit.
- `innodb.alter_kill` fails on all three, ext4 too, so it is not a matter of
  AdvFS.

About 475 MySQL tests were skipped. 309 of them need MySQL's debug server and 98
are marked as big.

`fsck_advfs` found the volumes clean after the PostgreSQL suites and the
version 5 MySQL suite. After the main and
isolation suites the checksums of the PostgreSQL data were right, too. The
version 4 MySQL run was stopped by the time limit of the VM, after the tests
and before the final `fsck_advfs`. The later run of the four tests ended with a
clean one.

### Crash rounds

[`dbcuts.py`](../../tests/machines/dbcuts.py) uses a disk in memory
(`null_blk`) with a write cache. In each round clients change tables and note
what the database has confirmed. In the middle of that the power is cut, or, in
about one round in five, the filesystem is shut down by ioctl. Then come mount,
recovery by the database and these checks:

- Every confirmed transaction is there, and nothing that was not sent.
- Row contents by checksum, a transfer sum, created and dropped tables.
- The database's own checks: `pg_amcheck` and `pg_checksums`, or `mysqlcheck`
  and `innochecksum`.
- `fsck_advfs --strict` (`e2fsck` for ext4) and the kernel log.

A new disk comes after 6 rounds, with settings of the database chosen at random,
such as direct I/O, the WAL sync method and io_uring.

All rounds below are with the corrected disk.

| Filesystem and database | Rounds | Power cuts | Shutdowns | Confirmed writes | Seconds per round |
|---|---|---|---|---|---|
| ext4, PostgreSQL | 9 | 9 | 0 | 2,507 | 112 |
| ext4, MySQL (ended by the time limit) | 34 | 25 | 9 | 12,686 | 62 |
| Version 4, PostgreSQL (three runs) | 106 | 83 | 23 | 113,074 | 63 |
| Version 4, MySQL (ended by the time limit) | 41 | 36 | 5 | 6,636 | 67 |
| Version 5, PostgreSQL | 49 | 41 | 8 | 56,900 | 66 |
| Version 5, MySQL | 62 | 50 | 12 | 29,259 | 47 |
| Version 5 at `0b4d8cd7`, PostgreSQL | 90 | 72 | 18 | 127,853 | 54 |
| Version 5 at `0b4d8cd7`, MySQL | 93 | 70 | 23 | 40,827 | 50 |

No confirmed write was lost. No database check and no `fsck` found damage. KASAN,
lockdep and the module reported nothing, so no bug in the kernel module was
found. Two of the three PostgreSQL runs on version 4 ended early, because the
test took normal messages of PostgreSQL for damage: a folder that was already
removed, and a torn record at the end of its log. The test knows both now, and
the rounds before that count.

A short repeat on main at `d0b03e01` gave the same: all 235 tests of the
PostgreSQL main suite passed in 435 s with the start of the VM, and 13 rounds
under PostgreSQL with 10 power cuts and 15,004 confirmed writes lost nothing.

`0b4d8cd7` is the version 5 branch with a later fix for failed writes. Only the
crash rounds ran on it, not the test suites.

On versions 4 and 5 a round takes 45 to 80 s, after 2 to 12 minutes of
preparation. An hour gives 40 to 70 rounds.

### The corrected disk

A simulated disk must really lose what was not flushed. Three things were wrong
with the usual one:

| Problem | Correction |
|---|---|
| Switching `null_blk` off directly under a filesystem first lets the filesystem write everything out | `dm-linear` is above it. For the cut its table is replaced without flushing |
| `null_blk` writes a page that is written a second time past its own cache, so it survives | [`null_blk-cache.patch`](../../tests/machines/null_blk-cache.patch) |
| The device-mapper target `error` answers a flush with success, so the database confirmed a write that the disk never had. It showed as one lost transaction on ext4 | The target `flakey` with `error_reads` and `error_writes` |

Every new disk first proves in the test itself that it loses data that was not
flushed, keeps flushed data and refuses a flush after the cut. Rounds before
these corrections are not counted.

### Limits

- Image files and a disk in memory. No real drive and no real loss of power.
- XFS was not compared.
- The skipped MySQL tests did not run.
- PostgreSQL's test servers switch `fsync` off. The main and isolation suites
  ran on a server with it on, the TAP tests start their own servers.
- Tru64 volumes came later, see [below](#tru64-volumes-2026-12-31-and-2027-01-01).
- The rounds are few compared with the long run of power cuts above.
- Under KASAN the PostgreSQL recovery tests used 5,821 s of kernel processor
  time on version 4, 1,864 s on ext4 and 999 s on version 5. This is a hint at
  slow spots in version 4 that nobody has looked into.

### Tru64 volumes, 2026-12-31 and 2027-01-01

The volumes were made by `mkfs_advfs -T` (Tru64 version 4 layout, one volume)
and mounted with `tru64_write`. None was a real Tru64 volume. VM, kernel and
test programs are those above, with the name `t64` in `db.sh`. The simulated
disk has sectors of 512 bytes, as Tru64 metadata is in pieces of 1024 bytes.

Three states of main ran: `4e768307` (the first with deleting and renaming),
`876379c1` (also shutdown by ioctl) and `f43f7dec` (also direct I/O,
preallocation and holes).

At `4e768307`, what the databases need worked: shared mmap for writing, rename,
links, `O_DSYNC` and `copy_file_range`. Missing were direct I/O (MySQL's default
for its files, it can use `fsync`), holes (optional, for MySQL's page
compression), `fallocate` (both databases go on without it), and `O_TMPFILE` and
user attributes (neither needs them). The crash test uses direct I/O and holes
only where a new volume has them.

| Suite | Code | Result |
|---|---|---|
| PostgreSQL main, 235 tests | `4e768307` | All pass, 453 s with VM start |
| PostgreSQL main, again | `f43f7dec` | All pass, 419 s with VM start |
| PostgreSQL isolation, 130 tests | `4e768307` | All pass, 482 s with VM start |
| PostgreSQL TAP, recovery and backup, 1590 tests | `4e768307` | All pass, 3909 s |
| MySQL, `innodb_flush_method=fsync` | `4e768307` | Stopped by hand at 77 % after 2 h 20 min, 5 failures |
| MySQL, `fsync`, more time to start | `876379c1` | 4 fail, 14373 s |
| MySQL, default settings (direct I/O) | `f43f7dec` | 1 fail, 4202 s |

The MySQL runs are the `innodb`, `innodb_undo` and `innodb_zip` suites.

In the first run four of the five failed because the server did not start within
180 s. At `876379c1` the failures were `innodb_open_file_hang`, `lob_recovery`,
`temp_table_savepoint` and `innodb_undo.truncate_xa`. At `f43f7dec` those four
pass, and only `innodb.alter_kill` fails, as on ext4.

`fsck_advfs --strict` was clean after all suites that ran to their end.

#### The slow spot

A write behind the end of a file cleared the gap on the device at once and
waited. Without `fallocate` in the filesystem, glibc's `posix_fallocate` writes
one byte in each 8 KB block, and each block cost at least one disk write.

| Measured | Tru64 volume | Version 4 |
|---|---|---|
| `posix_fallocate` of 8 MB, at `876379c1` | 1.9 s, 2048 disk writes, 2049 more in `fsync` | 1 disk write |
| New MySQL data folder, 32 KB pages, at `4e768307` | 74 s, 61541 disk writes | 8.5 s, 2906 disk writes |
| `posix_fallocate` of 8 MB, at `f43f7dec` | 1 disk write | 1 disk write |
| New MySQL data folder, 32 KB pages, at `f43f7dec` | 11.6 s, 3126 disk writes | Not measured |

ext4 needs no disk write for the `posix_fallocate`, before `fsync`.

`f43f7dec` has `fallocate`, so glibc does not do that any more. The clearing
itself is as before, on version 4 too: a program that writes one byte in each KB
behind the end still costs 8192 disk writes for 8 MB on both, at `f43f7dec`.

#### Crash rounds

| Code and database | Rounds | Power cuts | Shutdowns | Confirmed writes | Seconds per round |
|---|---|---|---|---|---|
| `4e768307`, PostgreSQL | 14 | 14 | 0 | 14,422 | 67 |
| `4e768307`, MySQL | 13 | 13 | 0 | 2,316 | 70 |
| `876379c1`, PostgreSQL | 68 | 61 | 7 | 64,983 | 72 |
| `876379c1`, MySQL | 71 | 61 | 10 | 16,122 | 66 |
| `f43f7dec`, PostgreSQL | 39 | 30 | 9 | 56,916 | 79 |
| `f43f7dec`, MySQL | 40 | 33 | 7 | 17,565 | 72 |

Nothing was lost, there was no damage and no kernel report. At `f43f7dec` some
disks used direct I/O.

After a cut, `fsck_advfs --strict` reports leaks: files with blocks behind their
end. Tru64 allows that, so the test accepts exactly this message and no other.
[`check.py -c`](../../tests/tru64-image/check.py) looked at each volume too.
MySQL's first run stopped on these leaks after one round, before the test knew
them. That round is not counted.

#### Limits

One volume only, made by our own tools, with no fragments made by Tru64. Image
files and a disk in memory. No Tru64 system has looked at the volumes, and HP's
tools did not check them.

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

### Old data after a crash, 2026-12-31

`tru64-crash.sh` failed once in about 15 runs, on mainline: on a nearly full
volume, a file had the old contents of a freed block after a crash.

The cause was in the code on main, for volumes mounted with `tru64_write`. It
needs these steps:

1. A file with a hole at its end is stored.
2. It gets shorter by only that hole. No block is freed, so there was no
   transaction, and the volume kept the larger size.
3. A write behind the new end gets a new block. It counted as behind the end,
   so it was not cleared.
4. Another file is synced. The log then has the new block, but neither the new
   size nor the data.
5. The power fails. The file has its larger size again, and shows what was in
   the block before, which can be from another file.

Now new blocks are also cleared up to the size that is on the volume
([rule](../40_design/tru64_write_steps.md#a-write)).

| Test of these steps | Before | After |
|---|---|---|
| Tru64 volumes, `hole_cut` in `tru64-space.sh` | 28 of 40 show old data | 40 of 40 good |
| The project's own layout, `crash-hole.sh` | 20 of 20 good | 20 of 20 good |

The own layout stores the size and the blocks in one transaction, so it did not
have this mistake. The crash tests now keep the volume and the recorded writes
of the first crash that fails.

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

### xfstests on the Tru64 layout, 2027-01-01

The first run of the whole xfstests group auto (801 tests) with
`scripts/qemu-xfstests.sh -T`, on a Linux 6.18.44 debug kernel (KASAN,
lockdep), with test and scratch volumes of 1 GB. The code is commit
`d29c9cea`. It has branches that are not all on main (deleting and renaming,
shutdown, direct I/O, preallocation, attributes, swap files).

| Pass | Not run | Not passing |
|---|---|---|
| 360 | 436 | 5 |

The 5 that did not pass:

| Test | Cause | Now |
|---|---|---|
| 417 | A read-only mount could not be made writable with a remount | Passes with branch `kernel/tru64-remount-rw` |
| 074 | Only slow: the limit was 1800 s | Passes in 4013 s |
| 757 | Only slow: the replay of the log with many discards under the debug kernel | Passes in 4456 s, with `SOAK_DURATION=3600` and 12 GB |
| 805 | A mistake of Linux 6.18's block layer | Fixed in mainline by `fe967191e585` |
| 225 | A mistake of the test | Known failure |

Tests which need more space ran again on large volumes. 048, 213, 256, 273,
312, 320, 460 and 590 pass. 103, 274 and 275 first failed because
[`check.py`](../../tests/tru64-image/check.py) used too much memory in the
guest, and pass with the new `check.py`. 620 needs 17 TB, and Tru64 volumes
end at 2 TB. 038 was not run. In a later run with 40 GB, 694 and 701 pass, and
781 and 793 need a zoned device. 747 fails: it deletes files at random, and
`quota.group` is one of them, which cannot be deleted. It is a known failure.

31 quota tests were not run since the guest had no kernel config file. With it
13 are still not run and 18 fail: 082, 219,
230, 231, 232, 233, 234, 235, 280, 380, 381, 382, 566, 587, 600, 601, 681 and
682. All 18 fail since quota limits are not enforced on Tru64 volumes yet.
They, 225 and 805 are in the list of known failures,
`tests/xfstests-known-tru64.txt`, so a new
failure stands out.

Why the 436 tests did not run in the first run:

| Needs | Tests | What it means for us |
|---|---|---|
| Reflink or dedupe | 197 | Not planned or not possible in the version 4 format |
| Encryption | 28 | The same |
| exchangerange and related calls | 20 | The same |
| fsverity | 13 | The same |
| Atomic writes | 10 | The same |
| A mark for unwritten space (009, 092, 094, 677, 679, 796, 797, 801) | 8 | The same |
| DAX (413, 462, 470, 605, 606, 607, 608) | 7 | The same |
| External log (487, 766) | 2 | The same |
| fsmap (365, 746) | 2 | The same |
| Casefold (556, 783) | 2 | The same |
| ACLs, `trusted.*` and `security.*` attributes | 22 | Decided to stay unsupported for now |
| `chattr` flags | 12 | Missing in the module, next |
| NFS export (426, 467, 477, 756, 777) | 5 | Missing in the module, next |
| FITRIM (251, 260, 288, 500, 537) | 5 | Written, branch not merged |
| `O_TMPFILE` (004, 389, 509, 531) | 4 | Written, branch not merged |
| `RENAME_WHITEOUT` (078, 585, 626, 700) | 4 | Written, branch not merged |
| Collapse or insert range | 22 | Refused on purpose |
| The guest's kernel config file | 31 | Test setup; see the quota tests above |
| A larger volume | 17 | Test setup; see the large volumes above |
| A kernel option or guest setting (570, 616, 617, 678, 703, 804) | 6 | Test setup |
| A test program that was not built (010, 772) | 2 | Test setup |
| Other single features, for example defragmenting or `fcntl` delegations | 17 | Not sorted into the classes above |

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

- The xfstests run on volumes in the Tru64 layout used code from before it was
  merged, and only the group quick.
- Removing and renaming files and giving fragments back are on main, with the
  VM tests [`tru64-names.sh`](../../tests/vm/tru64-names.sh),
  [`tru64-frags.sh`](../../tests/vm/tru64-frags.sh) and their crash tests. This
  file does not record a run of them with that code.
- No real Tru64 system has looked at anything that the project wrote. Nobody in
  the project has one.
- No aged volume from real use is available. The public volumes are small test
  volumes.
- The public volumes have no index files, property lists, symbolic links, device
  files or logs that need recovery.
