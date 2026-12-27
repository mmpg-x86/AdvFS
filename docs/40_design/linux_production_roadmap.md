# AdvFS roadmap

Agreed 2026-12-24, last updated 2026-12-25. The March 2026 version of this file,
with its phases and design decision checkpoints, is in the git history of this
file.

## New focus since 2026-12-27: the formats old users have

Real Tru64 volumes come first. The plan below from "Step 4: Format version 5"
on is paused. Where the text below differs from this section, this section
holds. The requirements for each format version are in
[format_requirements.md](format_requirements.md).

The new order:

| Part | What it is |
|---|---|
| A | Finish the work on the old formats on main |
| B | mkfs and fsck for the real Tru64 version 4 layout |
| C | Writing to Tru64 volumes in the module |
| D | xfstests on a Tru64 layout volume, with KASAN and power cuts. The project's own version 4 is retired |
| E | Releases outside the kernel tree, a list of users, and an early question to the Linux file system mailing list |
| F | The patch series |

NetBSD comes later. Version 5 follows only if it is taken up again.

Part C has these pieces, about 14,000 lines in total (an estimate):

1. An own metadata cache.
2. A log writer in Tru64's log format.
3. A writable mount behind an option, with overwrite in place.
4. Space allocation.
5. Names, with quota usage. The first xfstests run comes after this piece.
6. Clones, right after that.
7. Indexed folders.
8. Property lists, fragments and quota limits.
9. Several volumes and striped files.
10. Version 3.

What the Linux kernel asks of a new file system today is described in
[Adding new filesystems](https://docs.kernel.org/next/filesystems/adding-new-filesystems.html)
and in [this article on LWN](https://lwn.net/Articles/1074557/):

- users, and a reason why FUSE is not enough,
- current interfaces, such as iomap and folios,
- a mkfs tool, and preferably an fsck tool,
- a summary of fstests results,
- at least one maintainer, and better two,
- releases outside the kernel tree first.

## Goal

People with old Tru64 volumes can open them on Linux, move to newer formats
when they choose, and AdvFS is good enough to submit upstream. The same file
system then comes to NetBSD later, to give it a stable, modern one: same format,
same tools, and a volume can move between both systems. Since 2026-12-27 the
formats that old users have come first, see the section above. Every step below
is a row of small pull requests: one topic each, about ten commits at most
(suggested), with its own tests, and main keeps working after each merge.

The direction is set by xfstests failures first, then features, then the
debugger and tools. Steps 1 and 3 to 6 are kernel work, one after another.
Step 2 is tools work and runs beside them. The exact order of the steps and the
split into pull requests are suggestions.

## Where we are

- On main: the Linux kernel module with journal, quotas, attributes, several
  volumes and defragmentation ([PR 1](https://github.com/mmpg-x86/AdvFS/pull/1)),
  the test scripts ([PR 4](https://github.com/mmpg-x86/AdvFS/pull/4)), and
  read-only mounting of real Tru64 volumes
  ([PR 5](https://github.com/mmpg-x86/AdvFS/pull/5)), also after a crash
  ([PR 6](https://github.com/mmpg-x86/AdvFS/pull/6)). Volumes of this project
  use format version 4. On xfstests, 464 pass, 10 fail and 326 do not apply.
- Also on main: the tools library
  ([PR 3](https://github.com/mmpg-x86/AdvFS/pull/3)), the new fsck
  ([PR 7](https://github.com/mmpg-x86/AdvFS/pull/7)), a safer mkfs
  ([PR 8](https://github.com/mmpg-x86/AdvFS/pull/8)), the fix for the journal
  numbers ([PR 12](https://github.com/mmpg-x86/AdvFS/pull/12)), the version 5
  steps of this roadmap ([PR 13](https://github.com/mmpg-x86/AdvFS/pull/13)),
  journals of older modules
  ([PR 15](https://github.com/mmpg-x86/AdvFS/pull/15)), the compatibility test
  with old volumes ([PR 16](https://github.com/mmpg-x86/AdvFS/pull/16)) and
  three more fsck cases ([PR 17](https://github.com/mmpg-x86/AdvFS/pull/17)).
- Merged on 2026-12-25: tools that refuse version 5 volumes until they
  understand them ([PR 18](https://github.com/mmpg-x86/AdvFS/pull/18)), and
  failed writes in the background that are now noticed
  ([PR 19](https://github.com/mmpg-x86/AdvFS/pull/19)).
- Reviewed and ready to merge, not merged yet: the crash simulator for the
  journal ([PR 20](https://github.com/mmpg-x86/AdvFS/pull/20)) and read-only
  Tru64 versions 2 and 1 ([PR 22](https://github.com/mmpg-x86/AdvFS/pull/22)).
- Written but not yet published: parts of format version 5, more tools, and a
  reader for old vdump backups.
- Version 5: the first design passed its review. It was then reworked for 4 KiB
  blocks, a B+tree, a merged log and NVMe drives, and that layout passed its
  review on 2026-12-25 (step 4).
- Real Tru64 disks: all six test domains made on Tru64 5.1B can be read, and all
  12 recorded checksums match. The images are described in the
  [validation guide](../50_validation/tru64_images.md).

## Steps

### Step 0: Finish PR 1

This step is done: PR 1, the tools library and the new fsck are merged.
[PR 17](https://github.com/mmpg-x86/AdvFS/pull/17) followed with three cases
that the review of the new fsck left open, and is merged too.

| PR | What it brings | State |
|---|---|---|
| [PR 1](https://github.com/mmpg-x86/AdvFS/pull/1) | The kernel module | Merged |
| 0.1 Tools library | Volume reader, journal and checker code that the tools share, with tests | Merged ([PR 3](https://github.com/mmpg-x86/AdvFS/pull/3)) |
| 0.2 Safe fsck | Repair refuses mounted volumes and unreplayed journals, and never deletes the root folder | Merged ([PR 7](https://github.com/mmpg-x86/AdvFS/pull/7)) |

### Step 1: Open real Tru64 volumes

This is the reason AdvFS exists on Linux, so it comes first. 1.1, 1.2 and 1.3
are merged, so main can mount real Tru64 volumes read-only, also after a crash.
The format guide and the older Tru64 versions 2 and 1 are left.

| PR | What it brings | Waits for / state |
|---|---|---|
| 1.1 ([PR 4](https://github.com/mmpg-x86/AdvFS/pull/4)) | Test programs on a local disk image, the new review rules, and their documentation | Merged |
| 1.2 ([PR 5](https://github.com/mmpg-x86/AdvFS/pull/5)) | Read-only mount: files, folders, links and property lists from Tru64 volumes of versions 3 and 4, tested on intact and damaged images | Merged |
| 1.3 ([PR 6](https://github.com/mmpg-x86/AdvFS/pull/6)) | Log replay for volumes that were not shut down cleanly. It happens in memory, the old disk is not changed | Merged |
| 1.4 | Format guide: the list of format versions, and how to copy files to a new volume | 1.2 |
| 1.5 Tru64 versions 2 and 1 | Read-only mount of volumes from AdvFS V1 and V2, without changing them. Version 1 is experimental: read like version 2 as a guess, only with a mount option and with a warning in the kernel log, otherwise refused. The tests need generated volumes, because there are no real ones | [PR 22](https://github.com/mmpg-x86/AdvFS/pull/22), reviewed and ready to merge |

Striping across disks, very large folders, property lists and logs of crashed
systems still need proof on real volumes. Where the real volumes come from:

- There are some already: eight small disk images made on Tru64 5.1B, published
  with the open-source [advfs-fuse](https://github.com/aspann/advfs-fuse)
  driver. They hold six test domains and are used for local tests only.
- For the cases still unproven, volumes generated from HP's released source fill
  the gap for now. Larger, aged volumes have to come from people who still run
  Tru64. A public request can ask them for a copy without private data, and the
  metadata-only image tool (2.7) lets them send one without file contents.

### Step 2: Solid debugger and tools

All of these waited for step 0, which is done.

| PR | What it brings | State |
|---|---|---|
| 2.1 mkfs | Volume labels and safety checks, such as refusing to format over an existing file system unless forced | Merged ([PR 8](https://github.com/mmpg-x86/AdvFS/pull/8)) |
| 2.2 advfs-replay | Journal replay without mounting | Written |
| 2.3 advfsdb | The new debugger | Written |
| 2.4 Test tools | Filling test images, damage tests, and a comparison with the kernel module | Written |
| 2.5 vdump reader | Lists and extracts old Tru64 backups | In last review |
| 2.6 Rescue | Copies files out of damaged Tru64 volumes | Reads all test volumes, damage tests are next |
| 2.7 Metadata-only image | Lets owners of old volumes send a sample without file contents. Names, owners and sizes are still in it | Not started |
| 2.8 Migration tool | Copies everything from an old volume to a new one and then compares both. The old volume is only read. Version 5 is the target as soon as mkfs makes such volumes | Not started |

### Step 3: Close the serious review follow-ups

The review of PR 1 left a
[list of smaller findings](https://github.com/mmpg-x86/AdvFS/pull/1#issuecomment-8047732992).
Five small pull requests cover its main points for the kernel. 3.4 came first:
on version 4, once the journal numbers ran out after 32 TiB of journal writes, a
crash could make recovery replay old changes over newer ones and lose data. That
was reproduced, and the fix is merged. 3.5, for cases found in its review, is
merged too. 3.1 comes before version 5, because those errors can lose data
unnoticed and the fix touches the same journal code. Part of it is merged. 3.2
and 3.3 can go in between later steps.

| PR | What it brings | Waits for / state |
|---|---|---|
| 3.1 Silent errors | A lost log page or a failed metadata write stops the volume, and fsync reports a failed inode write | Partly merged: failed background writes ([PR 19](https://github.com/mmpg-x86/AdvFS/pull/19)) |
| 3.2 Folders and names | Damaged folders are not taken for empty, and the name index has a memory limit | Step 0 |
| 3.3 Volumes | Fixes for removing a volume, and for remounting a new volume read-write | Step 0 |
| 3.4 Journal numbering | The journal's numbers restart in time, before they run out. No format change | Merged ([PR 12](https://github.com/mmpg-x86/AdvFS/pull/12)) |
| 3.5 Journals of older modules | Three rare cases in which the replay of a journal written by an older module could drop changes that were already saved | Merged ([PR 15](https://github.com/mmpg-x86/AdvFS/pull/15)) |

### Step 4: Format version 5 (paused)

This clears nine of the ten remaining xfstests failures. The tenth goes with
2.1. **The version 5 layout passed its review on 2026-12-25, so the format
work begins with step 4.3a once the steps it waits for are in.** The exact position of every field is reviewed with the pull request
that first writes it. The module needs an estimated 65 to 80 commits before
quotas and snapshots, up from 45 to 50 before the block size, the tree and the
log changed. About 10 of them are written and have to be adapted.

Until 4.7 is finished, version 5 is behind an mkfs option marked experimental,
and volumes made with that option may have to be formatted again. Changes to the
format come with a small tools pull request beside them.

#### Directions

Four decisions made after the first design passed its review change it, and the
steps below are aligned with them:

- Designed for NVMe. Version 5 is built for NVMe drives. Hard disks keep
  working, with version 4 or with version 5, but they no longer steer the
  design.
- 4 KiB blocks, with 16 and 64 KiB as options. The old formats keep 8 KiB.
- A B+tree changed in place for badly fragmented files, later also for a folder
  index and shared blocks. The free space bitmap stays.
- A merged log: changes are packed and merged in memory before they are written.

What "designed for NVMe" changes. Only the column for the format has to be
settled before the layout is fixed:

| Topic | In the format, before the layout is fixed | Code only, can come later |
|---|---|---|
| Many writers at once | Free space counts are kept per area, not in one block that every writer changes | Parallel transactions and several log segments in flight (4.4). Allocation per area or per processor |
| Writes that fit the drive | The volume header records the drive's alignment. Log pages are 4 KiB and segments are aligned to the drive's physical sector | Small log writes with FUA where it is cheaper than a flush. Discard of freed space |
| Atomic writes of the drive | Nothing. Safety never depends on them | Use them as an option where a drive offers them |
| Rules from hard disks | None in the format | Placement rules that only save seeks are dropped. What counts instead is the cost of small random writes and how often the same data is written |

Decided on 2026-12-24 for version 5:

- Blocks are 4 KiB, with 16 and 64 KiB as options. This replaces the earlier
  choice of 8 KiB. Tru64 volumes and version 4 of this project keep 8 KiB.
- Tiny files are stored directly in their metadata, so they need no data block.
- The block size is written into the volume header. mkfs offers 4, 16 and
  64 KiB, and all three also mount on machines with 4 KiB memory pages (not
  tested yet for 16 and 64). Version 5 has no 8 KiB blocks: the upgrade of a
  version 4 volume converts it to 4 KiB. That can still be changed.

#### Compatibility rules

Old images must keep working. The compatibility test in 4.0 comes before
version 5. Every format change has to pass it, and a failure blocks the merge:

- Version 4 images of this project, made before the change, are mounted and
  written with the new module, and their contents are checked. One of them has a
  journal that was not closed cleanly.
- Tru64 volumes of versions 3 and 4, generated for testing, are read and their
  contents checked. The real Tru64 images stay a local test, because they must
  not go into the repository.

The version 5 design also has to say, for every change on disk, how version 4
and Tru64 volumes are still read. No volume is converted by mounting it, only by
the upgrade in 4.7 and only on request.

#### Steps of version 5

| PR | What it brings | Waits for |
|---|---|---|
| 4.0 Compatibility test | Stored volumes of all old formats that every later step has to open correctly | Merged ([PR 16](https://github.com/mmpg-x86/AdvFS/pull/16)) |
| 4.1 64-bit numbers in the module | Preparation for large volumes, no change on disk | 4.0, 3.1 |
| 4.2 One place in the code for each format | Old formats keep their own code, so version 5 cannot disturb them. The block size comes from the volume and is no longer fixed at 8 KiB in the code. Still only version 4 in it | 4.1 |
| KUnit tests, beside 4.1 and 4.2 | The kernel's own unit tests for AdvFS code that needs no disk. A small first pull request sets them up and tests the calculations with block numbers and block sizes. From then on every version 5 step brings KUnit tests for its functions of that kind | Nothing |
| 4.3a Volume header | An own identifier, the block size (4, 16 or 64 KiB), the alignment of the drive, a list of features and a layout revision. Code refuses what it does not know | 4.2, 2.1, 2.3, and tools that refuse version 5 |
| 4.3b Block headers | A checksum, a UUID and the own address in every metadata block, so damage and misplaced writes are found. Until the new journal is in, a power cut can leave a wrong checksum on a trial volume, and mkfs says so | 4.3a |
| 4.4 New journal | A merged log, in four small pull requests: sealed segments with checksums, two anchors and recovery; merging of changes in memory; carrying hot blocks forward; parallel transactions. File creation is about ten times slower than ext4 today, and this should make it faster. Writing trees is switched on after it. The log is tried in the crash simulator before any kernel code. It brings the rule that the first change to a block logs the whole block, which makes checksums safe after a power cut | 4.3b |
| 4.3c Larger cells and 64-bit file numbers | No limit of 2 billion files. New folder entries, which also store the file type. The size of a cell is chosen so that a 4 KiB block is used completely | 4.4 |
| 4.3d 16-byte extents and tree format | Volumes and files up to 8 EiB. The format of the B+tree for badly fragmented files is fixed here. Until 4.3e a file still has at most about 320,000 pieces | 4.3c |
| 4.3e B+tree for fragmented files | Files with very many pieces get a tree instead of a chain of records, and the limit of about 320,000 pieces goes away. Estimated at 6 to 8 commits | 4.3d and 4.4 |
| 4.5 New file record, unwritten space, long attribute values | Creation time, nanoseconds, project ids, real space reservation, and values up to 64 KiB. Clears nine xfstests | 4.3d |
| 4.6 Tiny files and free space summary | Small files are stored in their metadata; the limit depends on the block size. Mounting a very large volume reads far less. The free space bitmap stays and gets a summary in several levels, with free counts per area so that several writers can allocate at once | 4.5 |
| 4.7 Upgrade in fsck | Moves an unmounted version 4 volume of this project to version 5, one way, only on request. Version 4 has 8 KiB blocks. The upgrade turns each into two 4 KiB blocks, so file contents stay where they are. If it is interrupted before the last write, the old volume is unchanged. It refuses a volume with an unclean journal or with errors in the full check. File systems with several volumes are refused at first and keep working as version 4. fsck restores the volume header from its backup copy only with -y, and only if the metadata it points to checks out | 4.6 |
| 4.8 Default | mkfs makes version 5 unless asked for 4 | 4.7, 4.3e, full xfstests run, crash tests, and a speed check on the NVMe test drives that also counts bytes written and flushes per file |

The steps keep their numbers, so earlier references stay valid, but the order
changed on 2026-12-25: the new journal (4.4) now comes right after the block
headers (4.3b), because checksums are only safe after a power cut with its rule
that the first change logs the whole block. The tree is its own step, 4.3e. Each
step is one or two small pull requests, and none of the parts of 4.3 changes the
version 4 code.

#### Design and progress

The designs for the storage structures and for the merged log have been
reviewed. The exact fields were drafted in two layout chapters, one for the log
and one for trees and free space. Both are now part of the one version 5 design,
which is the valid text (not in the repository yet). The review of the whole
layout found one blocker and nine serious points. All ten are fixed in the
design, and the layout passed its review on 2026-12-25.

Settled values: cells of 496 bytes, tiny files up to half a block and at most
4 KiB, at most 64 different blocks per transaction, a journal of 1/2048 of the
volume between 64 MiB and 1 GiB (smaller on volumes under 8 GiB), and one
journal per file system on its first volume.

In work since 2026-12-25: 4.1 and 4.2, the 64-bit block numbers and the block
size taken from the volume. Neither depends on the layout. Next come the trial
of the new journal in the crash simulator (the simulator itself is PR 20, ready
to merge) and 4.3a.

#### Why creating files is slow today

Measured on 2026-12-25 with 100,000 empty files:

| Measurement | AdvFS, version 4 | XFS |
|---|---|---|
| Written to the drive, one process | 6.7 GB | 30 MB |
| Flushes, one process | 13,057 | 9 |
| Processor time, one process | 2.9 s | 2.9 s |
| Files per second, one process | about 16,000 | about 35,000 |
| Files per second, 16 processes | about 11,000 | about 123,000 |

The processor time is equal, so the difference is in what is written. That is
about 67 KB of journal for each empty file. The likely reasons, not proven one
by one: a whole 8 KiB journal page for every record, a transaction of its own
for each file record stored in the background, and the single lock for
transactions. The merged log (4.4) addresses the first two. The lock is the last
part of 4.4, and it is why AdvFS gets slower with more processes while XFS gets
faster. The speed check in 4.8 repeats these numbers on version 5.

#### Tests

Three kinds of tests go with each step. KUnit tests run inside the kernel in
seconds and check single functions, such as the packing of an extent entry or
the checksum of a block. The crash simulator runs the journal code outside the
kernel and cuts the power at every write. xfstests and the compatibility test
check the whole file system on real and stored volumes. Other file systems in
Linux, such as ext4, have KUnit tests too, which should help when the code goes
upstream.

### Step 5: Project quotas (paused)

One pull request: limits per project, for example per directory tree, in the
kernel module and fsck. It needs the project ids from 4.5.

### Step 6: Snapshots (paused)

The [design](clones.md) is written, the code is not started. A snapshot (a clone
in AdvFS terms) is a read-only image of a file system, meant for backups. The
design has to be checked against the new version 5 layout: blocks that a file
and its snapshot share get a mark in the extent entry and counters in the shared
B+tree, and both are reserved in 4.3d.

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

## Milestone: all xfstests pass (paused)

The milestone comes in step 4, with 4.5. From then on, a full run on main with
version 5 volumes should have no failures. An earlier build of version 5 passed
all 480 tests that apply, but its extent records are being replaced to allow
much larger volumes, so that part is tested again.

| After | Tests that still fail | What is cleared |
|---|---|---|
| Today | 10 (464 pass) | |
| 2.1 mkfs | 9 | generic/081. mkfs creates the journal, and the test script gets a one-line change |
| 4.1 to 4.4 | 9 | None |
| 4.5 Unwritten space and long attribute values | 0 | generic/009, 092, 094, 677, 679, 796, 797 (unwritten space) and generic/020, 486 (long values) |
| Step 5 | 0 | Nothing, but about nine tests that are skipped today can run |

All numbers after today are expected, and a full run confirms each one. Nine of
the ten failures are limits of format version 4, so those tests pass only on
version 5 volumes. No pull request may add a failure.

## Version 5 limits compared with XFS (paused)

This describes the plan. Version 5 is meant to match modern file systems, with
XFS as the measure. Limits that come only from the old format are not carried
over. That includes the 8 KiB block of the Alpha machines: version 5 uses 4 KiB
blocks, with 16 and 64 KiB as options. All limits, with their causes and the XFS
values, are in the version 5 design (not in the repository yet).

- Planned to match: volume and file size (8 EiB), attribute values, nanosecond
  times, creation time, checksums on all metadata, real UUIDs, journal size and
  numbering, and unwritten space.
- Already equal or better: file names, hard links, symbolic links, and up to
  256 volumes in one file system.
- Two old limits turned up in the design review and go away with the B+tree: a
  folder stops at about 2 million names, and a file at about 320,000 pieces.
- The expensive one: 64-bit file numbers instead of about 2 billion files. It is
  estimated at 8 to 10 commits in the module and recommended, because it cannot
  be added later without another format.
- Block size: 4 KiB as the standard, 16 and 64 KiB as options. The old formats
  keep 8 KiB, so the shared code takes the size from the volume.
- Reserved for later, without a new format: snapshots, shared file copies
  (reflinks), an index on disk for large folders, and free space trees.

Version 5 has no 16 TiB limit any more. A volume and a file can be up to 8 EiB,
as with XFS on Linux, and a file system can span several volumes. Version 4
stores block numbers in 32 bits, which allows 32 TiB, and the first plan for
version 5 took one of those bits to mark unwritten space. The new extent entries
have 16 bytes, the size XFS uses.

- Upgrades: fsck builds all metadata anew in free space and leaves the contents
  of normal files where they are. Version 4 volumes between 16 and 32 TiB can be
  upgraded too. File systems with several volumes cannot at first.
- The price: a badly fragmented file needs more space for its extent map. A
  slowdown for normal files is not expected, but not measured yet.
- Mounting large volumes: a small summary of the free space (4.6) replaces
  reading the whole bitmap, which is 32 MiB for each TiB with 4 KiB blocks.

## Disk format versions

A version number alone does not say which format a volume has. Versions 3 and 4
of this project use the Tru64 structures but count disk blocks in 8 KB units,
where Tru64 counts in 512 bytes. The position of the identifier on disk tells
them apart.

| Format | Made by | Plan on Linux | Way to a newer format |
|---|---|---|---|
| Tru64 1 | Field test only | Experimental, read-only, with a mount option. The layout is a guess, because HP's source and documents don't describe it | None |
| Tru64 2 | AdvFS V1 and V2 | Read-only. Tru64 5 changed it to version 3 when it opened the volume | Same as Tru64 3 |
| Tru64 3 | AdvFS V3 and later (Digital UNIX 4) | Read-only now, read and write later | Migration tool (2.8) to a new volume, or read a vdump backup |
| Tru64 4 | AdvFS V5 and later (Tru64 5) | Read-only now, read and write later | Same as Tru64 3 |
| HP 5 | HP-UX successor, never shipped | Not supported | None needed |
| Ours 3 and 4 | This project's mkfs makes 4 today | Read and write, to be retired once xfstests run on the Tru64 layout | Copy to a new volume. The fsck upgrade to version 5 (4.7) is paused |
| Ours 5 (paused) | This project's mkfs, step 4 | Backup option, on branches outside main | None planned |

Where this comes from:

- Tru64 1 to 4: the version list in HP's own source code,
  [bs_ods.h](../../advfs-bsd/legacy-msfs/dist/msfs/bs_ods.h#L56-L77), released
  under the GPL. New volumes could only be made as 3 or 4, but the mount code
  still accepted 2.
- Checked on real volumes: versions 3 and 4, with images made on Tru64 5.1B.
- The operating system names in brackets are this project's notes, not HP's
  header.
- HP 5: the source of HP's unreleased second generation, in
  [this copy](https://github.com/TheSledgeHammer/AdvFS) of the 2008 release.
- Ours: this project's code, and the first version 5 proposal (not in the
  repository). Its 16 TiB limit is replaced by the plan above.

## Explicitly later

None of this starts before steps 0 to 6 are done. The order is a suggestion,
except that fuzzing, security and performance come right after the tools.

- Fuzzing and security, as one effort: damaged and hostile volumes against the
  kernel module and the tools. The folder for fuzz tests in the repository is
  still empty. The corpus starts with the stored old volumes in the repository
  and, on the test machine only, the real Tru64 images. Each run also compares
  the image byte by byte before and after: a read-only mount must change
  nothing, and a write only the blocks it should.
- Performance, as its own line of work, measured on the NVMe test drives against
  ext4 and XFS. Large reads and writes already match them at about 2 GB/s. File
  creation is the weak spot, so measure again after 4.4. This work also does the
  NVMe items that need no format change: allocation by several writers at once,
  small log writes with FUA, discard, atomic writes as an option, and fast
  mounting of very large volumes.
- Writing to real Tru64 volumes. A firm goal for versions 3 and 4: old volumes
  should be fully usable on Linux, and stay readable for Tru64. It needs its own
  code for the Tru64 journal, free space, folders and small file ends, and a
  checker for that format. At first it is only on with a mount option. Before it
  is offered, fuzzing and the byte comparison above have to pass on Tru64
  volumes.
- Preparing for upstream: a patch series that others can review, documentation,
  and an answer to why Linux needs AdvFS. Access to old volumes is the strongest
  one.
- NetBSD kernel module: the same file system as on Linux, once the Linux module
  has all its features. The tools and format code are shared, and a test checks
  that each system can use a volume the other one wrote, also after a crash.

## Suggested choices

Work follows these unless they are changed. Those marked as agreed are decided.

- Agreed: old volumes come before version 5, because opening old disks is the
  purpose of AdvFS and that code is closer to done. The ten xfstests failures
  stay on main a little longer.
- Agreed: migrate by copying first, write to Tru64 volumes later. A mistake
  there would damage somebody's only copy, and there are only six small real
  volumes to test with. Until then, old volumes can be read but not changed.
- Suggested: version 5 records which features a volume uses. Snapshots arrive
  after version 5, and a module from the first finished version 5 release would
  overwrite the blocks they need without noticing. With such a record it refuses
  the volume instead, and features like this need no new version number.
- Agreed: NetBSD waits until Linux is ready for upstream, because all current
  work is on Linux. NetBSD then follows, based on the full-featured Linux
  module.

## Still valid from the old roadmap

The format code stays in a shared library so that NetBSD can use it, and
container workloads remain a test target.
[PR 9](https://github.com/mmpg-x86/AdvFS/pull/9) brought the roadmap, the README
and two guides up to date, and
[PR 10](https://github.com/mmpg-x86/AdvFS/pull/10) updated CLAUDE.md.
