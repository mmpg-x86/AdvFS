# Requirements for the format versions

## The principle

**Decided** by the maintainer on 2026-12-27: real users come first.

- Versions 1 to 4 mean only the layouts that Tru64 UNIX itself wrote.
- The project has no variant of its own for any of them. This holds for mkfs,
  the module, the tools and the tests.
- Real Tru64 volumes must always work. They must pass as many xfstests as
  possible, on Linux first and later on NetBSD.
- Version 5 is the project's own format and the backup option. It lives on
  branches outside main.

The reason: for the Linux kernel community, a new layout without existing users
is a new file system. The case for AdvFS is the people who still have Tru64
volumes.

The layout in detail, with what is proven and what is a guess, is in
[tru64_layout.md](tru64_layout.md). Test numbers are in
[results.md](../50_validation/results.md).

Main does not meet this principle yet. See
[The project's own version 4 on main today](#the-projects-own-version-4-on-main-today).

## How to read this file

| Mark | Meaning |
|---|---|
| **Decided** | Decided by the maintainer |
| **Proposal** | Proposed by the project's planning, and open to change |

Every requirement and plan has one of these marks. The parts "What works today"
and "Limits of the layout" are not marked, because they state facts. "Not
verified" means that the repository does not confirm a statement.

## Where the layouts come from

- HP released the source of AdvFS in 2008 under the GPL version 2. The layout is
  in its `bs_ods.h`, `bs_public.h` and `fs_dir.h`.
- The 2019 NetBSD port, with HP's headers, is in
  [`advfs-bsd/legacy-msfs/`](../../advfs-bsd/legacy-msfs/).
- What is different on Tru64 volumes is in
  [`include/advfs/ods_tru64.h`](../../include/advfs/ods_tru64.h). The rest is
  shared with [`include/advfs/ods.h`](../../include/advfs/ods.h).
- A block number counts 512 bytes. A page is 16 blocks (8 KiB).
- The magic number 0x11081953 is at byte 1372 of block 16.
- Times are nanoseconds on disk, although the field names say microseconds.
- HP used the number 5 for a format of its own that never shipped. It is in
  [this copy](https://github.com/TheSledgeHammer/AdvFS) of the 2008 release, and
  it is not supported.

The versions, after the comment in HP's
[`bs_ods.h`](../../advfs-bsd/legacy-msfs/dist/msfs/bs_ods.h):

| Version | Used by | What was new |
|---|---|---|
| 1 | Field test only | |
| 2 | AdvFS V1.0 and V2.0 | |
| 3 | AdvFS V3.0 | New layout of the fragment file |
| 4 | AdvFS V5.0 | Larger quotas |

The same header starts more features with version 4: the RBMT (a metadata table
of its own for the reserved files), permanent holes, indexed directories and
numbered property lists.

HP's code makes new domains only as version 3 or 4. At mount it still takes
version 2.

## Version 1

### Format

The layout is not known. HP's source has only the number. The module reads it
like version 2, which is a guess.

### What the module and tools must do

| Task | Requirement |
|---|---|
| Read | **Decided:** stays. Read-only, experimental, behind a mount option, with a warning in the kernel log |
| Write | **Decided:** no |
| Make | **Decided:** no |
| Check and repair | **Decided:** never repaired |
| Rescue and migrate | **Proposal:** nothing planned until real images turn up |

**Decided:** it stays this way until real images turn up. Then the guess is
checked against them.

### What must never happen

- **Decided:** version 1 is never written, never made by mkfs and never
  repaired.

### How it is proven

- **Proposal:** the guess counts as unproven until real images exist.
- Today there is only a generated volume. The test
  [`tests/vm/old-volumes.sh`](../../tests/vm/old-volumes.sh) changes the version
  number of a generated version 2 volume. It shows that the mount option works.
  It does not show that the guess is right.

### What works today

- On main, the module mounts version 1 read-only with the mount option
  `experimental`. It refuses the volume without it. It logs a warning.
- The userspace tools do not support version 1.

### Limits of the layout

Unknown.

## Version 2

### Format

The layout is that of version 3, but for the heads of the fragment groups.
Tru64 opens such a volume as version 3. At mount it changes the number in page 0
of the BMT to 3. The other pages keep the 2.

### What the module and tools must do

| Task | Requirement |
|---|---|
| Read | **Decided:** yes, read-only |
| Write | **Proposal:** not planned |
| Make | **Proposal:** not planned |
| Check and repair | **Proposal:** check only, no repair |
| Rescue and migrate | **Proposal:** yes |

### What must never happen

- **Decided:** the version number on disk is never changed.
- **Decided:** the volume is not written.

### How it is proven

- **Proposal:** generated volumes, until a real image is found.
- Today there are generated volumes only. No real image is known.

### What works today

- On main, the module mounts it read-only.
- `advfsdb` shows it, without writing, and `advfsdb metadump` copies its
  metadata.
- `fsck_advfs -n` checks it.
- `fsck_advfs -S` copies its files out, and `advfs-migrate` copies them to a new
  volume. See [fsck_advfs.md](../20_tools/fsck_advfs.md#volumes-of-tru64-unix)
  and [advfs-migrate.md](../20_tools/advfs-migrate.md).

### Limits of the layout

The limits of version 3 apply.

## Rules common to versions 3 and 4

These two are the main line.

### What the module and tools must do

| Task | Requirement |
|---|---|
| Read | **Decided:** yes |
| Write | **Decided:** yes, built in pieces, see below |
| Make | **Decided:** mkfs makes the real Tru64 version 4 layout. **Proposal:** version 4 only, not 3 |
| Check (fsck) | **Proposal:** yes, for both |
| Rescue (copy files out of a damaged volume) | **Proposal:** yes, for both |
| Migrate (copy an old volume's files to a new one) | **Proposal:** yes, for both |

**Proposal:** writing is built in eleven pieces. Their order and state are in
the [roadmap](linux_production_roadmap.md#the-eleven-pieces-of-writing).

### What must never happen

- **Decided:** no mark or field of the project's own is put on the volume.
- **Proposal:** a volume that is not fully understood is not written. It is
  mounted read-only, with a message that says why. Until the matching piece
  exists, this covers:
  - a fileset that is a clone or has one,
  - several volumes and striped files,
  - version 3,
  - a Tru64 log with changes that did not end,
  - a drive with a logical sector above 512 bytes,
  - damage that is found at mount.
- **Proposal:** the version number on disk is never changed.
- **Proposal:** tests never write to the original real test images. They write
  to copies only.

### The log

**Proposal:** Tru64's own recovery must accept the log that the module writes.

- One complete record for each change.
- A separate record for changes of the RBMT.
- The part of the log that is still needed stays below half of the log.

`lib/advfs` on main can write such records, and the module on main writes them
to a volume when it is mounted with `tru64_write`.

### How it is proven

**Proposal:** all of these are required before the write option loses the word
"experimental". The module on main writes to Tru64 volumes only in part, and
only for tests. So far two of them have been applied to such writes, on
generated volumes, by
[`tests/vm/tru64-write.sh`](../../tests/vm/tru64-write.sh): the byte comparison,
and HP's log recovery code. See
[results.md](../50_validation/results.md#writing-by-the-module). HP's `fixfdmn`
also runs in the tests, on generated volumes and on new volumes of
`mkfs_advfs -T`.

| Proof | What it shows |
|---|---|
| Byte comparison of the image before and after every write test | Only the bytes that may change did change |
| HP's own tools and recovery code from the 2008 release, built to run on an image in user space | An independent judge of what was written |
| An independent read-only FUSE reader of AdvFS reads what was written, and file checksums are compared | A second reader agrees |
| Field by field comparison of mkfs output with public volumes made on Tru64 UNIX 5.1B | mkfs writes what Tru64 writes |
| Power cut simulation and fuzzing of mounted volumes | Crashes and damage are handled |
| xfstests on a Tru64 layout volume | The file system behaves as Linux expects |
| A person with a running Tru64 mounts a volume that the module wrote | The best proof of all |

The public Tru64 volumes are used locally only. Nothing from them is in the
repository.

Nobody in the project has a Tru64 system or a Tru64 licence.

## Version 3

### Format

HP's layout of AdvFS V3.0, see
[Where the layouts come from](#where-the-layouts-come-from). There is no RBMT.

### What the module and tools must do

The [common rules](#rules-common-to-versions-3-and-4) apply.

- **Proposal:** writing to version 3 comes last.
- **Proposal:** mkfs does not make version 3.

### What must never happen

The [common rules](#rules-common-to-versions-3-and-4) apply.

### How it is proven

The [common proofs](#how-it-is-proven-2) apply.

### What works today

- On main, the module mounts it read-only, with a cache of its own for the
  metadata. It replays the Tru64 log in memory, and does not change the disk.
  Replay has not been tested on a real volume that needs it. It refuses to
  write this version.
- The module reads clones, domains of several volumes, striped files, property
  lists and fragments. Striped files, property lists, index files, symbolic
  links and device nodes have not been tested on a real volume.
- `fsck_advfs -n` checks the volume and `-S` copies files out. `-p` and `-y`
  [write its log](../20_tools/fsck_advfs.md#writing-the-log--p-and--y) and make
  [safe repairs](../20_tools/fsck_advfs.md#safe-repairs), for a domain of one
  volume without clones. `-y` also
  [repairs names](../20_tools/fsck_advfs.md#repairs-of-names). Other damage is
  not repaired yet, see the [plan](tru64_repair_plan.md).
  `advfs-replay` only shows its log.
- `advfsdb` shows the volume and does not write to it. It refuses `log`,
  `export`, `frag`, `repair`, `poke` and `--rw`.
- `advfs-migrate` copies the files to a new volume.
- `fsck_advfs -S` and `advfs-migrate` apply the Tru64 log in memory, and do not
  change the disk. `advfsdb metadump` copies what is on the disk, and says if
  the log has more.
- mkfs does not make this layout.
- The module read the public Tru64 5.1B test domains, and the recorded checksums
  matched. `fsck_advfs -S` read them too. These runs are not part of the
  automated tests. See the
  [validation guide](../50_validation/tru64_images.md).

### Limits of the layout

| Limit | Value |
|---|---|
| Volume size | Up to 2 TiB (32-bit block numbers, blocks of 512 bytes) |
| Times | 32-bit seconds, which end in January 2038, and nanoseconds |
| Property list entry (name and value together) | Up to 1,548 bytes in HP's code |
| Unwritten space | The extent map cannot mark space as unwritten. Some xfstests cannot pass and will be counted as not supported |
| Allocation unit | 1 KiB |
| RBMT | None |

## Version 4

### Format

HP's layout of AdvFS V5.0, used by Tru64 UNIX 5. See
[Where the layouts come from](#where-the-layouts-come-from).

### What the module and tools must do

The [common rules](#rules-common-to-versions-3-and-4) apply.

- **Decided:** this is the layout that mkfs makes.

### What must never happen

The [common rules](#rules-common-to-versions-3-and-4) apply.

### How it is proven

The [common proofs](#how-it-is-proven-2) apply.

### What works today

As for [version 3](#version-3), with these differences:

- Tru64 can leave changes in the log after a clean unmount too. The module
  replays the log for every version 4 volume, unless mounted with `norecovery`.
  `fsck_advfs -S` and `advfs-migrate` do so too, but not if the domain was
  unmounted and the end of its log is damaged.
- `mkfs_advfs -T` makes this layout: one volume, one fileset, and a log of at
  least 512 pages. It is not the default. See
  [mkfs_advfs.md](../20_tools/mkfs_advfs.md#volumes-in-the-layout-of-tru64-unix).
- With the mount option `tru64_write`, which is for tests only, the module
  overwrites blocks that a file already has, and changes its times and mode.
- It also lets files grow and shrink, fills holes and changes owner and group
  (on main since PR 73). See [tru64_write_steps.md](tru64_write_steps.md).
- It also makes files, directories, links, symbolic links and device nodes (on
  main since PR 78), and removes and renames them.
- It does `O_DIRECT` reads and writes. Some cases still go through the page
  cache, see [Direct I/O](tru64_write_steps.md#direct-io).
- It does `fallocate`: reserving space, `ZERO_RANGE` and `PUNCH_HOLE`, but not
  collapsing or inserting a range. Zeros are written for all that is reserved,
  see [Reserved space and holes](tru64_write_steps.md#reserved-space-and-holes).
- It refuses to write, with a message, among others: several volumes, clones,
  damaged filesets, a log with changes that only Tru64 can finish, and devices
  that cannot write blocks of 512 bytes. All real Tru64 test volumes are
  refused for writing at the moment.
- During replay writeback the module holds a reference to each buffer it
  inspects. A failed write leaves the replay pin in place.

### Limits of the layout

The limits of [version 3](#version-3) on volume size, times, property lists and
unwritten space apply. Version 4 has an RBMT.

## Version 5

### Format

**Decided:** the project's own format. It is the backup option. It is paused,
lives on branches outside main, and is not the mkfs default. The design is
summarised in [format_v5.md](format_v5.md).

Its goal was to match modern file systems: 4 KiB blocks with 16 and 64 KiB as
options, B+trees, checksums, 64-bit numbers and its own magic number.

### What the module and tools must do

These requirements stay if the work is taken up again.

| Task | Requirement |
|---|---|
| Read, write, make | **Proposal:** only when the work is taken up again |
| Default of mkfs | **Proposal:** never before old volumes are safe |
| Check and rescue | **Proposal:** needed before it is offered to users |
| Migrate | **Proposal:** an upgrade from an old volume only on explicit request, and with a way back |

### What must never happen

- **Proposal:** it is never mistaken for a Tru64 volume. It has its own magic
  number, `ADVFS_MAGIC_V5` in [`ods.h`](../../include/advfs/ods.h).
- **Proposal:** unknown feature marks are refused.
- **Proposal:** nothing of it is offered to the Linux kernel community.

### How it is proven

**Proposal:** to be set when the work is taken up again.

### What works today

- On main, nothing makes or mounts version 5.
- The module, `fsck_advfs`, `advfsdb` and `advfs-replay` know its magic number
  and refuse such a volume.

### Limits of the layout

Not verified on main. The limits of the design are in
[format_v5.md](format_v5.md#why-it-was-designed). The full design is not in the
repository.

## The project's own version 4 on main today

Without `-T`, `mkfs_advfs` on main makes a volume with the Tru64 magic number
and version 4, but with a layout of the project's own:

| Item | Own version 4 | Tru64 version 4 |
|---|---|---|
| Block numbers count | 8 KiB | 512 bytes |
| Volume header | Own, with UUID and checksum, in page 16 | Tru64's |
| File attributes | 96 bytes, 64-bit seconds | Tru64's, 32-bit seconds |
| Log records | Own | Tru64's |
| Fragment file | None | Used for the ends of small files |

As far as the project knows, only its own test volumes use this layout (not
verified). The project's own version 3, which mkfs never made, is gone: the
module and `fsck_advfs` no longer accept it.

- **Decided:** this layout is retired.
- **Decided:** until xfstests run on the Tru64 layout, it stays as the test bed.
  Nothing new is built on it.

## Open points

- No aged volume from real use is available. There are only small test volumes.
- How ACLs map between Linux and Tru64. They are
  [not supported](tru64_layout.md#acls-and-other-namespaces) for now.
- Device numbers: how Tru64 splits them is not confirmed by a real volume.
- Whether a real Tru64 mounts what the project writes.
