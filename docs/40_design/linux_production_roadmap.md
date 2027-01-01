# AdvFS roadmap

See [the stability roadmap](stability.md) for compatibility checks by version and the order of validation.

Agreed 2026-12-24, rewritten 2026-12-27. Earlier versions of this file, with
the step tables, the version 5 plan and the design decision checkpoints of March
2026, are in the git history of this file.

Development was paused on 2026-12-27 and started again on 2026-12-30. This file
gives no target dates and makes no promises.

Related files:

| File | What it holds |
|---|---|
| [format_requirements.md](format_requirements.md) | What must hold for each format version |
| [tru64_layout.md](tru64_layout.md) | The Tru64 layout: what is known and guessed, and how writing is built |
| [format_v5.md](format_v5.md) | The design of format version 5 (paused) |
| [tru64_write_steps.md](tru64_write_steps.md) | How each change to a Tru64 volume goes to the disk, and the known limits |
| [tru64_repair_plan.md](tru64_repair_plan.md) | The steps in which `fsck_advfs` learns to repair Tru64 volumes |
| [results.md](../50_validation/results.md) | Test results by code and format |
| [clones.md](clones.md) | How clones work |
| [unwritten_space.md](unwritten_space.md) | Options for `fallocate()` without unwritten space |

## Goal

Real users first. People with volumes that Tru64 UNIX made can open them on
Linux, later write them, and keep using them. That AdvFS is good enough to
submit upstream is part of the goal. NetBSD follows later with the same format
and tools.

**Decided** by the maintainer on 2026-12-27:

- Versions 1 to 4 mean only the layouts that Tru64 wrote. The project has no
  variant of its own for any of them.
- There is one writable format, the real Tru64 layout, and mkfs makes it. The
  project's own version 4 is retired once xfstests run on a Tru64 layout volume.
- Version 5 is the project's own format and the backup option. It is paused.
- Version 1 stays: read-only, experimental, a guess, with a warning, until real
  images turn up. Versions 1 and 2 stay read-only.
- Real Tru64 volumes must always work and pass as many xfstests as possible,
  on Linux first and later on NetBSD.

The reason: advice from the Linux side was that a new layout without existing
users is a new file system. In 2026 Linux removed read-only drivers for old Unix
formats for lack of users and maintenance
([FreeVxFS and EFS](https://phoronix.com/news/Linux-File-System-Changes-7.3),
[BFS](https://phoronix.com/news/BFS-Removed-With-Linux-7.4)), and the removal of
[HPFS is proposed](https://phoronix.com/news/HPFS-For-Linux-Removal).

## Where we are

### On main

- The Linux kernel module reads and writes the project's own version 4, with a
  journal, quotas, attributes, several volumes and defragmentation.
- It mounts Tru64 domains read-only by default: versions 2, 3 and 4, and
  version 1 with the option `experimental`. A read-only mount replays the Tru64
  log in memory and does not change the disk. The module has its own cache for
  Tru64 metadata pages ([PR 55](https://github.com/mmpg-x86/AdvFS/pull/55)).
- `lib/advfs` can write records for the Tru64 log
  ([PR 59](https://github.com/mmpg-x86/AdvFS/pull/59)), and the module has a log
  writer that uses it ([PR 60](https://github.com/mmpg-x86/AdvFS/pull/60)).
- With the mount option `tru64_write`, which is for tests only, the module
  overwrites blocks that a file already has, and changes its times and mode, on
  Tru64 version 4 volumes
  ([PR 64](https://github.com/mmpg-x86/AdvFS/pull/64)). With the same option,
  files can grow and shrink, holes are filled, and owner and group change
  ([PR 73](https://github.com/mmpg-x86/AdvFS/pull/73)). Files, directories,
  links, symbolic links and device nodes can be made
  ([PR 78](https://github.com/mmpg-x86/AdvFS/pull/78)), removed
  ([PR 115](https://github.com/mmpg-x86/AdvFS/pull/115)) and renamed
  ([PR 117](https://github.com/mmpg-x86/AdvFS/pull/117)). There is direct I/O
  ([PR 126](https://github.com/mmpg-x86/AdvFS/pull/126)) and `fallocate`
  ([PR 127](https://github.com/mmpg-x86/AdvFS/pull/127)), without collapsing
  or inserting a range. See
  [the pieces](#the-eleven-pieces-of-writing) for the remaining limits.
- The tools in [docs/20_tools](../20_tools/README.md): `mkfs_advfs`,
  `fsck_advfs`, `advfsdb`, `advfs-replay`, `advfs-vrestore` and
  `advfs-migrate`. On Tru64 volumes `fsck_advfs -S` and `advfs-migrate` copy
  files out, `fsck_advfs -n` checks them
  ([PR 87](https://github.com/mmpg-x86/AdvFS/pull/87)), `advfsdb metadump` copies the metadata
  ([PR 61](https://github.com/mmpg-x86/AdvFS/pull/61)), and `mkfs_advfs -T`
  makes a new volume of version 4
  ([PR 63](https://github.com/mmpg-x86/AdvFS/pull/63)).
- HP's own tools as judges in the tests: the repair tool `fixfdmn`
  ([PR 53](https://github.com/mmpg-x86/AdvFS/pull/53)) and HP's log recovery
  code ([PR 58](https://github.com/mmpg-x86/AdvFS/pull/58)). The log records of
  the library are tested against that recovery
  ([PR 70](https://github.com/mmpg-x86/AdvFS/pull/70)).
- The project's own version 3 is gone
  ([PR 56](https://github.com/mmpg-x86/AdvFS/pull/56)).
- Without `-T`, `mkfs_advfs` still makes the project's own version 4, not the
  Tru64 layout.

### Not on main

| State | What |
|---|---|
| Not started | Repair of Tru64 volumes by `fsck_advfs` |
| Not started | Folders with an index, and all other later pieces |
| Paused | Format version 5, on branches outside main ([format_v5.md](format_v5.md)) |

## The order

**Proposal.**

| Part | What it is | State |
|---|---|---|
| A | Finish the work on the old formats on main | Largely on main, see [What was done before](#what-was-done-before) |
| B | mkfs and fsck for the real Tru64 version 4 layout | mkfs on main (`-T`, not the default). fsck checks (`-n`), does not repair |
| C | Writing to Tru64 volumes in the module | See the pieces below |
| D | xfstests on a Tru64 layout volume, with KASAN and power cuts. The project's own version 4 is retired | Begun: a [first run](../50_validation/results.md#xfstests-on-the-tru64-layout-2026-12-31) of group quick |
| E | Releases outside the kernel tree, a list of users, and an early question to the Linux file system mailing list | Not started |
| F | The patch series | Not started |

NetBSD comes later. Version 5 follows only if it is taken up again.

## The eleven pieces of writing

Part C, about 14,000 lines in total (an estimate). The order is 1, 2, 3, 4, 5,
6, 10, 7, 8, 9, 11. Details and safety conditions are in
[tru64_layout.md](tru64_layout.md#the-eleven-pieces).

| Piece | What it is | State |
|---|---|---|
| 1 | A list of what a real volume holds, and copies of real volumes read in every full test run | Not on main as a test |
| 2 | An own cache for metadata pages | On main (PR 55) |
| 3 | A log writer in Tru64's format, with a power cut simulator | On main (PR 59 and 60) |
| 4 | A writable mount behind an option: overwrite in place, times, owner, mode | On main (PR 64 and 73) |
| 5 | Space: bitmap, extents, a growing metadata table. New data, truncate, holes, quota usage | On main (PR 73) |
| 6 | Names: create, delete, rename, links, folders without an index | On main, without folders that have an index |
| 10 | Clones: copy a page before it is overwritten | Not started |
| 7 | Folders with an index | Not started |
| 8 | Property lists, making fragments, quota limits | Property lists are written, for `user.*`. The rest is not started |
| 9 | Several volumes and striped files | Not started |
| 11 | Version 3 | Not started |

The first xfstests run on a Tru64 layout can come after piece 6. Piece 10 comes
right after it, because several of the real version 4 test domains have a
clone fileset.

What writing on main does not do:

- It makes no new names in a directory with an index, and no new files in a
  directory with a property of the system (`DEC_...`), which can be an ACL.
- It does not write striped files, or files whose data Tru64 logs.
- It does not change the mode of a file that has such a property.
- It does not support ACLs, `trusted.*` or `security.*`.
- It does not enforce quota limits.

The other limits are
in [tru64_write_steps.md](tru64_write_steps.md#known-limits).

It refuses to write, with a message, among others: versions other than 4,
several volumes, clones, damaged filesets, a log with changes that only Tru64
can finish, and devices that cannot write blocks of 512 bytes. All real Tru64
test volumes are refused at the moment.

During replay writeback, `t64_vol_write_pinned()` takes a reference under
the XArray lock before testing the pin. The simulator checks that a failed
write keeps the pin and that a successful retry allows reclamation.

## When work resumes

**Proposal.** In this order:

1. Repeat replay writeback under KASAN and lockdep with cache pressure.
2. Add the automated cross test of the library's log records against HP's
   recovery. Done, on main (PR 70).
3. Finish using and freeing space (piece 5). Done, on main (PR 73).

4. Deleting and renaming files and giving fragments back (the rest of piece 6).
   Done.

Next come the features that xfstests need on the Tru64 layout.

## Tools for the Tru64 layout

| Step | What it is | State |
|---|---|---|
| 1 | HP's tools as judges | `fixfdmn` on main |
| 2 | Correct the generated test volumes | Corrections found so far are on main |
| 3 | HP's log recovery in user space | On main |
| 4 | `advfsdb metadump` for Tru64 volumes, names scrambled by default, no file contents | On main (PR 61) |
| 5 | `mkfs_advfs` for the Tru64 layout | On main (PR 63), with `-T` |
| 6 | `fsck_advfs -n` for the Tru64 layout | On main (PR 87) |
| 7 | `fsck_advfs -p` and `-y` | Not started |
| 8 | Fuzzing against HP's tool | Not started |
| 9 | Retire the project's own version 4 | Not started |

## What was done before

Steps of the plan before 2026-12-27.

| Step | What came of it |
|---|---|
| 0 Module, tools library, safe fsck | Merged ([PR 1](https://github.com/mmpg-x86/AdvFS/pull/1), [3](https://github.com/mmpg-x86/AdvFS/pull/3), [7](https://github.com/mmpg-x86/AdvFS/pull/7), [17](https://github.com/mmpg-x86/AdvFS/pull/17)) |
| 1 Open real Tru64 volumes | Merged ([PR 4](https://github.com/mmpg-x86/AdvFS/pull/4), [5](https://github.com/mmpg-x86/AdvFS/pull/5), [6](https://github.com/mmpg-x86/AdvFS/pull/6), [22](https://github.com/mmpg-x86/AdvFS/pull/22)) |
| 2 Debugger and tools | The tools listed above are on main, among them a safer mkfs ([PR 8](https://github.com/mmpg-x86/AdvFS/pull/8)). The metadata copy covers Tru64 volumes too since [PR 61](https://github.com/mmpg-x86/AdvFS/pull/61) |
| 3 Review follow-ups of [PR 1](https://github.com/mmpg-x86/AdvFS/pull/1#issuecomment-8047732992) | Journal numbering ([PR 12](https://github.com/mmpg-x86/AdvFS/pull/12)) and old journals ([PR 15](https://github.com/mmpg-x86/AdvFS/pull/15)) merged. Silent errors: in part ([PR 19](https://github.com/mmpg-x86/AdvFS/pull/19)). Folders and names, and volumes: not verified as done |
| 4 Format version 5 | On main: the old-volume test ([PR 16](https://github.com/mmpg-x86/AdvFS/pull/16)), tools that refuse version 5 ([PR 18](https://github.com/mmpg-x86/AdvFS/pull/18)), the journal simulator ([PR 20](https://github.com/mmpg-x86/AdvFS/pull/20)), 64-bit block numbers, block size taken from the volume, and KUnit tests. The format itself was built on branches, then paused |
| 5 Project quotas | Paused with version 5 |
| 6 Snapshots | A design only, paused. Clones of Tru64 volumes are piece 10 |

## Rules that stay

- Old images keep working with every later module. The test
  [`tests/vm/old-volumes.sh`](../../tests/vm/old-volumes.sh) checks it, see its
  [description](../../tests/old-volumes/README.md). No volume is converted by
  mounting it.
- Real Tru64 images stay local tests. Nothing from them goes into the
  repository.
- The format code stays in a shared library, so that NetBSD can use it.
- Container workloads stay a test target.
- Every step is a row of small pull requests, one topic each, with its own
  tests.

## Later

**Proposal**, unless marked.

- Fuzzing and security as one effort, with the old volumes as corpus. Each run
  compares images byte by byte: a read-only mount changes nothing, and a write
  only the blocks it should. (**Decided**, 2026-12-25.)
- Performance, measured against ext4 and XFS. Creating files is the weak spot
  of main, see [results.md](../50_validation/results.md).
- **Decided:** NetBSD gets a kernel module after Linux has all its features,
  with the same format and tools. A test checks that each system can use a
  volume that the other one wrote, also after a crash.

## What Linux asks of a new file system

As described in
[Adding new filesystems](https://docs.kernel.org/next/filesystems/adding-new-filesystems.html)
and in [this article on LWN](https://lwn.net/Articles/1074557/):

- users, and a reason why FUSE is not enough,
- current interfaces, such as iomap and folios,
- a mkfs tool, and preferably an fsck tool,
- a summary of fstests results,
- at least one maintainer, and better two,
- releases outside the kernel tree first.

**Proposal**, the project's conclusion: reading alone will not carry a
submission. Safe writing, tools, tests, named users and maintainers might. Ask
the Linux file system list early.

## Format versions

The requirements for each are in
[format_requirements.md](format_requirements.md).

| Format | Made by | On main today | Plan |
|---|---|---|---|
| Tru64 1 | Field test only | Read-only, option `experimental`, a guess | Stays so |
| Tru64 2 | AdvFS V1.0 and V2.0 | Read-only | Stays read-only |
| Tru64 3 | AdvFS V3.0 | Read-only | Writing comes last (piece 11) |
| Tru64 4 | AdvFS V5.0 (Tru64 5) | Read-only. With `tru64_write`, writes, makes, removes and renames files. Made by `mkfs_advfs -T` | Read, write and make |
| The project's own 4 | `mkfs_advfs` without `-T` | Read and write | Retired |
| Version 5 | Branches only | Refused | Paused |
