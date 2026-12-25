# AdvFS roadmap

Agreed 2026-12-24. The March 2026 version of this file, with its phases and
design decision checkpoints, is in the git history of this file.

## Goal

People with old Tru64 volumes can open them on Linux and move to newer formats
when they choose, and AdvFS is good enough to submit upstream. Every step below
is a row of small pull requests: one topic each, about ten commits at most
(suggested), with its own tests, and main keeps working after each merge.

The direction is set by xfstests failures first, then features, then the
debugger and tools. Steps 1 and 3 to 6 are kernel work, one after another.
Step 2 is tools work and runs beside them. The exact order of the steps and the
split into pull requests are suggestions.

## Where we are

- On main: the Linux kernel module with journal, quotas, attributes, several
  volumes and defragmentation ([PR 1](https://github.com/mmpg-x86/AdvFS/pull/1)),
  the test scripts ([PR 4](https://github.com/mmpg-x86/AdvFS/pull/4)), read-only
  mount of real Tru64 volumes ([PR 5](https://github.com/mmpg-x86/AdvFS/pull/5)),
  in-memory log replay for them ([PR 6](https://github.com/mmpg-x86/AdvFS/pull/6)),
  and the fix for the journal numbers
  ([PR 12](https://github.com/mmpg-x86/AdvFS/pull/12), item 3.4). It uses
  format version 4. On xfstests, 464 pass, 10 fail and 326 do not apply.
- In open pull requests: the tools library
  ([PR 3](https://github.com/mmpg-x86/AdvFS/pull/3)), the new fsck
  ([PR 7](https://github.com/mmpg-x86/AdvFS/pull/7)), and a safer mkfs
  ([PR 8](https://github.com/mmpg-x86/AdvFS/pull/8), item 2.1).
- Written but not yet published: part of format version 5, more tools, and a
  reader for old vdump backups.
- Real Tru64 disks: all six test domains made on Tru64 5.1B can be read, and all
  12 recorded checksums match. The images are described in the
  [validation guide](../50_validation/tru64_images.md).

## Steps

### Step 0: Finish PR 1

The old fsck on main has repair switched off, so main has no unsafe repair tool
until 0.1 and 0.2 bring the new one. Those two are merged together.

| PR | What it brings | State |
|---|---|---|
| [PR 1](https://github.com/mmpg-x86/AdvFS/pull/1) | The kernel module | Merged |
| 0.1 ([PR 3](https://github.com/mmpg-x86/AdvFS/pull/3)) | Volume reader, journal and checker code that the tools share, with tests | Open |
| 0.2 ([PR 7](https://github.com/mmpg-x86/AdvFS/pull/7)) | Safe fsck: repair refuses mounted volumes and unreplayed journals, and never deletes the root folder | Open |

### Step 1: Open real Tru64 volumes

This is the reason AdvFS exists on Linux, so it comes first.

| PR | What it brings | Waits for / state |
|---|---|---|
| 1.1 ([PR 4](https://github.com/mmpg-x86/AdvFS/pull/4)) | Test programs on a local disk image, the new review rules, and their documentation | Merged |
| 1.2 ([PR 5](https://github.com/mmpg-x86/AdvFS/pull/5)) | Read-only mount: files, folders, links and property lists from Tru64 volumes of versions 3 and 4, tested on intact and damaged images | Merged |
| 1.3 ([PR 6](https://github.com/mmpg-x86/AdvFS/pull/6)) | Log replay for volumes that were not shut down cleanly. It happens in memory, the old disk is not changed | Merged |
| 1.4 | Format guide: the list of format versions, and how to copy files to a new volume | 1.2 |

Striping across disks, very large folders, property lists and logs of crashed
systems still need proof on real volumes. Volumes generated from HP's released
source fill the gap for now. Larger, aged volumes have to come from people who
still run Tru64. A public request can ask them for a copy without private data,
and the metadata-only image tool (2.7) lets them send one without file contents.

### Step 2: Solid debugger and tools

All of these wait for step 0.

| PR | What it brings | State |
|---|---|---|
| 2.1 mkfs | Volume labels and safety checks, such as refusing to format over an existing file system unless forced | Open ([PR 8](https://github.com/mmpg-x86/AdvFS/pull/8)) |
| 2.2 advfs-replay | Journal replay without mounting | Written |
| 2.3 advfsdb | The new debugger | Written |
| 2.4 Test tools | Filling test images, damage tests, and a comparison with the kernel module | Written |
| 2.5 vdump reader | Lists and extracts old Tru64 backups | In last review |
| 2.6 Rescue | Copies files out of damaged Tru64 volumes | Reads all test volumes, damage tests are next |
| 2.7 Metadata-only image | Lets owners of old volumes send a sample without file contents. Names, owners and sizes are still in it | Not started |

### Step 3: Close the serious review follow-ups

The review of PR 1 left a
[list of smaller findings](https://github.com/mmpg-x86/AdvFS/pull/1#issuecomment-8047732992).
Five small pull requests cover its main points for the kernel. 3.4 is merged as
[PR 12](https://github.com/mmpg-x86/AdvFS/pull/12). On version 4 the journal
numbers ran out after 32 TiB of journal writes, and recovery after a crash could
then replay old changes over newer ones. 3.5 comes from the review of PR 12 and
comes before 4.0. 3.1 comes before version 5, because those errors can lose data
unnoticed and the fix touches the same journal code. 3.2 and 3.3 can go in
between later steps.

| PR | What it brings | Waits for / state |
|---|---|---|
| 3.1 Silent errors | A lost log page or a failed metadata write stops the volume, and fsync reports a failed inode write | Step 0 |
| 3.2 Folders and names | Damaged folders are not taken for empty, and the name index has a memory limit | Step 0 |
| 3.3 Volumes | Fixes for removing a volume, and for remounting a new volume read-write | Step 0 |
| 3.4 Journal numbering | The journal's numbers restart in time, before they run out. No format change | Merged ([PR 12](https://github.com/mmpg-x86/AdvFS/pull/12)) |
| 3.5 Journals of older modules | Three rare cases in which the replay of a journal written by an older module could drop changes that were already saved | Next |

### Step 4: Format version 5

**Version 5 is planned.** Its design passed review on 2026-12-25, and nothing of
version 5 is merged yet. The exact position of every field is reviewed with the
pull request that first writes it. The module needs an estimated 45 to 50
commits before snapshots, and about 10 of them are written and have to be
adapted.

Until 4.7 is finished, version 5 is behind an mkfs option marked experimental,
and volumes made with that option may have to be formatted again. Changes to the
format come with a small tools pull request beside them.

Old images must keep working. The compatibility test in 4.0 comes before
version 5. Every format change has to pass it, and a failure blocks the merge:

- Version 4 images of this project, made before the change, are mounted and
  written with the new module, and their contents are checked. One of them has a
  journal that was not closed cleanly.
- Tru64 volumes of versions 3 and 4, generated for testing, are read and their
  contents checked. The real Tru64 images stay a local test, because they must
  not go into the repository.

| PR | What it brings | Waits for |
|---|---|---|
| 4.0 Compatibility test | Stored volumes of all old formats that every later step has to open correctly | 3.5 |
| 4.1 64-bit numbers in the module | Preparation for large volumes, no change on disk | 4.0, 3.1 |
| 4.2 One place in the code for each format | Old formats keep their own code, so version 5 cannot disturb them. Still only version 4 in it | 4.1 |
| 4.3a Volume header | An own identifier, the block size, a list of features and a layout revision. Code refuses what it does not know | 4.2, 2.1, 2.3, and tools that refuse version 5 |
| 4.3b Block headers | A checksum, a UUID and the own address in every metadata block, so damage and misplaced writes are found | 4.3a |
| 4.3c Larger cells and 64-bit file numbers | No limit of 2 billion files. New folder entries, which also store the file type | 4.3b |
| 4.3d 16-byte extents | Volumes and files up to 8 EiB | 4.3c |
| 4.4 New journal | 64-bit numbers, a checksum per page, and many records per page. File creation is about ten times slower than ext4 today, and this should make it faster | 4.3d |
| 4.5 New file record, unwritten space, long attribute values | Creation time, nanoseconds, project ids, real space reservation, values up to 64 KiB. Clears nine xfstests | 4.4 |
| 4.6 Tiny files and free space summary | Files up to 4 KiB are stored in their metadata. Mounting a very large volume reads far less | 4.5 |
| 4.7 Upgrade in fsck | Moves an unmounted version 4 volume of this project to version 5, one way, only on request. If interrupted before the last write, the old volume is unchanged. File systems with several volumes are refused at first and keep working as version 4 | 4.6 |
| 4.8 Default | mkfs makes version 5 unless asked for 4 | 4.7, full xfstests run, crash tests, speed check |

None of the four parts of 4.3 changes the version 4 code. Mounting never
converts a volume.

Decided 2026-12-24 for version 5: blocks stay at 8 KiB, tiny files are stored
directly in their metadata, and the block size is written into the volume header
so that another size can be added later without a new format.

### Step 5: Project quotas

One pull request: limits per project, for example per directory tree, in the
kernel module and fsck. It needs the project ids from 4.5.

### Step 6: Snapshots

The [design](clones.md) is written, the code is not started. A snapshot (a clone
in AdvFS terms) is a read-only image of a file system, meant for backups.

| PR | What it brings | Waits for |
|---|---|---|
| 6.1 Two roots | Mounting a second file set of the same volume | 4.3 |
| 6.2 fsck and advfsdb | Files that belong to both the original and the snapshot | 6.1 |
| 6.3 Create and delete | Making and removing a snapshot, with the command line tools | 6.2 |
| 6.4 Changed attributes and folders | The snapshot keeps the old names, owners and attributes | 6.3 |
| 6.5 Changed data | The snapshot keeps the old file contents | 6.4 |
| 6.6 Moving blocks | Defragmenting and removing volumes while a snapshot exists | 6.5 |

Until 6.5 is in, creating a snapshot stays switched off outside of tests,
because the snapshot would not be correct yet.

## Milestone: all xfstests pass

The milestone comes in step 4, with 4.5. From then on, a full run on main with
version 5 volumes should have no failures. An earlier build of version 5 passed
all 480 tests that apply, but its extent records are being replaced to allow
much larger volumes, so that part is tested again.

| After | Tests that still fail | What is cleared |
|---|---|---|
| Today | 10 (464 pass) | |
| 2.1 mkfs | 9 | generic/081. mkfs creates the journal, and the test script gets a one-line change |
| 4.1 to 4.4 | 9 | None |
| 4.5 New file record, unwritten space, long attribute values | 0 | generic/009, 092, 094, 677, 679, 796, 797 (unwritten space) and generic/020, 486 (long values) |
| Step 5 | 0 | Nothing, but about nine tests that are skipped today can run |

All numbers after today are expected, and a full run confirms each one. Nine of
the ten failures are limits of format version 4, so those tests pass only on
version 5 volumes. No pull request may add a failure.

## Version 5 limits compared with XFS

This describes the plan. Version 5 is meant to match or beat XFS on every limit
except the block size.

- Planned to match: volume and file size (8 EiB), attribute values, nanosecond
  times, creation time, checksums on all metadata, real UUIDs, journal size and
  numbering, and unwritten space.
- Already equal or better: file names, hard links, symbolic links, folder size,
  and up to 256 volumes in one file system.
- The expensive one: 64-bit file numbers instead of about 2 billion files. It is
  estimated at 8 to 10 commits in the module and part of the plan, because it
  cannot be added later without another format.
- Not matched: the block size stays at 8 KiB. A choice as in XFS would mean
  reworking nearly the whole module for a small gain.
- Reserved for later without a new format: snapshots, shared file copies
  (reflinks), an index on disk for large folders, and another block size.

Version 4 stores block numbers in 32 bits, which allows 32 TiB. Version 5 has
extents of 16 bytes, the size XFS uses. The price is that a badly fragmented
file needs about twice as much space for its extent map. A slowdown for normal
files is not expected, but not measured yet.

The upgrade builds all metadata anew in free space, and the contents of normal
files stay where they are. Single version 4 volumes between 16 and 32 TiB can be
upgraded too, but file systems with several volumes cannot at first.

For fast mounting, the free space summary (4.6) replaces reading the whole
bitmap: 32 KiB instead of 16 MiB for each TiB.

## Disk format versions

A version number alone does not say which format a volume has. Versions 3 and 4
of this project use the Tru64 structures but count disk blocks in 8 KB units,
where Tru64 counts in 512 bytes. The position of the identifier on disk tells
them apart.

| Format | Made by | Plan on Linux | Way to a newer format |
|---|---|---|---|
| Tru64 1 | Field test only | Not supported | None |
| Tru64 2 | AdvFS V1 and V2 | Not supported. Tru64 5 did not accept it either | None |
| Tru64 3 | AdvFS V3 and later (Digital UNIX 4) | Read-only in step 1 | Copy the files to a new volume, or read a vdump backup |
| Tru64 4 | AdvFS V5 and later (Tru64 5) | Read-only in step 1 | Same as Tru64 3 |
| HP 5 | HP-UX successor, never shipped | Not supported | None needed |
| Ours 3 and 4 | This project's mkfs, 4 is the default today | Read and write, stays supported | For version 4, fsck upgrade to version 5 (4.7) |
| Ours 5 (planned) | This project's mkfs, step 4 | Read and write | None planned |

Sources: the Tru64 version list is in HP's own source code,
[bs_ods.h](../../advfs-bsd/legacy-msfs/dist/msfs/bs_ods.h), which accepts only
versions 3 and 4. Those two are checked on images made on Tru64 5.1B. The
operating system names in brackets are this project's notes, not HP's header.
HP 5 is from the source of HP's unreleased second generation, in
[this copy](https://github.com/TheSledgeHammer/AdvFS) of the 2008 release.

## Explicitly later

None of this starts before steps 0 to 6 are done. The order is a suggestion,
except that fuzzing, security and performance come right after the tools.

- Fuzzing and security, as one effort: damaged and hostile volumes against the
  kernel module and the tools. The folder for fuzz tests in the repository is
  still empty.
- Performance: large reads and writes already match ext4 and XFS at about
  2 GB/s. File creation is the weak spot, so measure again after 4.4.
- Writing to real Tru64 volumes.
- Preparing for upstream: a patch series that others can review, documentation,
  and an answer to why Linux needs AdvFS. Access to old volumes is the strongest
  one.
- NetBSD kernel module. The tools and format code are shared, so work on Linux
  helps it too.

## Suggested choices

Work follows these unless they are changed.

- Old volumes come before version 5, because opening old disks is the purpose of
  AdvFS. The ten xfstests failures stay on main a little longer.
- Migrate by copying first, write to Tru64 volumes later. A mistake there would
  damage somebody's only copy, and there are only six small real volumes to test
  with. Until then, old volumes can be read but not changed.
- Version 5 records which features a volume uses. Snapshots arrive after version
  5, and an older version 5 module would overwrite the blocks they need without
  noticing.
- NetBSD waits until Linux is ready for upstream, because all current work is on
  Linux.

## Still valid from the old roadmap

The format code stays in a shared library so that NetBSD can use it, and
container workloads remain a test target.
