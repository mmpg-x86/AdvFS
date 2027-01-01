# Tru64 volumes: what is known, what is a guess, and how writing is built

This file covers the on-disk layouts that Tru64 UNIX wrote, versions 1 to 4.
The requirements are in [format_requirements.md](format_requirements.md), the
order of the work is in the [roadmap](linux_production_roadmap.md), the steps
of each change in [tru64_write_steps.md](tru64_write_steps.md), and the test
numbers are in [results.md](../50_validation/results.md).

What this file calls "on main" is merged.

## Where the layout comes from

- HP released the source of AdvFS in 2008 under the GPL version 2. The layout is
  in `bs_ods.h`, `bs_public.h` and `fs_dir.h`.
- The 2019 NetBSD port, with HP's headers, is in
  [`advfs-bsd/legacy-msfs/`](../../advfs-bsd/legacy-msfs/).
- What differs on Tru64 volumes is in
  [`include/advfs/ods_tru64.h`](../../include/advfs/ods_tru64.h). The rest is
  shared with [`include/advfs/ods.h`](../../include/advfs/ods.h).
- A block number counts 512 bytes. A page is 16 blocks (8 KiB). The magic
  number 0x11081953 is at byte 9564 of a volume. There is no superblock of the
  kind that the project's own format has.

## What is proven, and by what

### By HP's source

- The layouts of versions 3 and 4.
- Version 2, from the code that reads it and raises it: the number, and the
  heads of the groups of fragments.
- The format of the log and the rules of its recovery.
- The fields of the quota files. HP's backup sources name them, and the counts
  agree with the public volumes.
- Times are nanoseconds on disk, although the field names say microseconds.

### By HP's tools as judges

`fixfdmn` and three files of HP's kernel are built for Linux from HP's release.
HP's source is not copied into the repository, see
[tests/hp-tools](../../tests/hp-tools/README.md). The numbers are as reported by
the project's test runs.

- `fixfdmn` completes with exit status 0 on copies of all six public Tru64 5.1B
  domains (versions 3 and 4) and on all twelve generated version 4 domains.
- In the two public domains with a single volume it wants to "correct" a file
  that is good: a hole of eight pages and a last piece in a fragment. A repair
  by it would empty the file. So it is used to judge, never to repair.
- It found a real mistake in the generated version 3 volumes (the metadata
  table was not on a page boundary). With aligned places 14 of 16 pass.
- It accepts versions 3 and 4 only, so it refuses version 2.
- With one changed byte in a good volume, 120 tries on each of three volumes,
  it reports 43, 65 and 59 percent. So its "no" is evidence, and its "yes"
  alone is not a proof.
- HP's recovery code replays logs that the test generator wrote, and every byte
  is compared. This test is on main. It also compares what the replay of the
  tools sees.
- HP's recovery code also replays records that the writer in `lib/advfs` makes,
  for versions 3 and 4, and every byte is compared. In some of them pages are
  missing or torn, and then none of the record may be applied. The test is
  [`test-log-writer.py`](../../tests/hp-tools/test-log-writer.py), a part of
  `make check` in `tests/hp-tools`.
- HP's recovery code accepted and replayed the logs that the module wrote on
  generated version 4 volumes. The test is
  [`tests/vm/tru64-write.sh`](../../tests/vm/tru64-write.sh), see
  [results.md](../50_validation/results.md#writing-by-the-module).

### By the public volumes

Eight volume files, six domains, made on Tru64 UNIX 5.1B for the tests of
[advfs-fuse](https://github.com/aspann/advfs-fuse): versions 3 and 4, a single
volume, a fileset with a clone, and a domain of two volumes, 64 MB each.
The module reads them and the recorded file checksums match. They are used
locally only. See the [validation guide](../50_validation/tru64_images.md).

## What is a guess

| Item | Why it is not proven |
|---|---|
| Version 1 | HP's header only says field test. It is read like version 2 |
| Index files, property lists, striped files | Built after HP's source only. The public volumes have none. `fixfdmn` checks the first two |
| A log that needs recovery | Generated after HP's source |
| How ACLs map between Linux and Tru64 | How Tru64 stores an ACL is not known. [Not supported](#acls-and-other-namespaces) for now |
| Whether a real Tru64 mounts what the project writes | Nobody in the project has a Tru64 system or licence |
| Aged volumes from real use | None is available |

People with Tru64 systems are being asked for help. They were asked not to send
images until the metadata-only copy works for Tru64 volumes. That copy,
`advfsdb metadump`, is on main now.

## Limits of the layout

| Limit | Value |
|---|---|
| Volume size | Up to 2 TiB |
| Times | 32-bit seconds, which end in January 2038 |
| Attribute, name and value together | Up to 1,548 bytes |
| Unwritten space | None, see [the options](unwritten_space.md). Seven xfstests ask for it: generic/009, 092, 094, 677, 679, 796 and 797 |
| Large attribute values | generic/020 and generic/486 ask for 64 KiB. The [xfstests patch](../../tests/xfstests-advfs.patch) tells them the largest value of AdvFS |

## ACLs and other namespaces

**Decided (2026-12-31):** ACLs that are set on Linux are not supported on this
layout for now. Tru64 would keep them under names that it does not know, but
would not enforce them. The group bits of the mode hold the mask of an ACL
then, so a group could get more rights on Tru64 than on Linux.

`trusted.*` and `security.*` are treated the same way until there is another
decision. Setting an ACL or a name of these two namespaces gets `EOPNOTSUPP`
("Operation not supported"). Only `user.*` is supported, see
[how](tru64_write_steps.md#extended-attributes).

Tru64's own ACLs are in the `DEC_ACL...` properties. How they are stored is not
in the public source. So a file with one keeps its mode (`chmod` is refused),
and a directory with one gets no new files.

Rejected for now was to store them as properties with the names
`system.posix_acl_...`, `trusted....` and `security....`, so that standard
tools and the ACL tests of xfstests work. These names would have to be kept out
of `user.*`, where a property `security.x` is `user.security.x` today.

## The project's own version 4 against Tru64 version 4

Without `-T`, `mkfs_advfs` makes a layout of the project's own that carries the
Tru64 magic number and the number 4.

| Item | Own version 4 | Tru64 version 4 |
|---|---|---|
| Block numbers count | 8 KiB | 512 bytes |
| Volume header | Own, at byte 131,072, with checksum and domain UUID | Magic at byte 9564, no superblock of its own |
| File attributes | Own record, 96 bytes, 64-bit times | Tru64's, 32-bit times |
| End of a small file | A page of its own | A fragment in the fragment file |
| Log records and checksums | Own | HP's log |
| Large folders | No index on disk | Index file |
| Extended attributes | In property lists, one set of mcells for each entry | Property lists |
| Quota files | As Linux makes them | Tru64's |
| Storage bitmap | Check value not kept current | Tru64's |

**Decided:** this layout is retired once xfstests run on a Tru64 layout volume.
Until then it stays as the test bed, and nothing new is built on it.

## The log

Tru64 has about 150 kinds of changes in its log. Its recovery redoes every kind
the same way, by copying bytes into a page, and undoes only changes that did not
end (from HP's `ftx_recovery.c` and `ms_logger.c`).

So the module writes one complete record for each change. Tru64 then never has
to undo one of its changes.

**Proposal**, three rules:

1. A change of the RBMT gets a record of its own.
2. The part of the log that is still needed stays below half of the log. Tru64
   stops with "log half full". The usual log has 512 pages (4 MiB).
3. A volume whose Tru64 log has unfinished changes is mounted read-only.

How a record looks is in [`ods_tru64.h`](../../include/advfs/ods_tru64.h), and
the writer is [`lib/advfs/advfs_t64_log.c`](../../lib/advfs/advfs_t64_log.c).

## The eleven pieces

**Proposal.** About 14,000 lines in total (an estimate). The order is 1, 2, 3,
4, 5, 6, 10, 7, 8, 9, 11.

| Piece | What it is | State |
|---|---|---|
| 1 | A list of what a real volume holds, and copies of real volumes read in every full test run | Not on main as a test |
| 2 | An own cache for metadata pages, no buffer heads. The reader moves to it | On main |
| 3 | A log writer in Tru64's format, with a power cut simulator | On main |
| 4 | Writable mount behind an option (`tru64_write`): overwrite data in place, times, owner, mode | On main (PR 64 and 73) |
| 5 | Space: bitmap, extents, growing metadata table. New data, truncate, holes. Quota usage is kept here | On main (PR 73) |
| 6 | Names: create, delete, rename, links, folders without an index. Giving a fragment back | On main, without folders that have an index |
| 10 | Clones: copy a page before it is overwritten | [Design](tru64_clones.md), not started |
| 7 | Folders with an index | Not started |
| 8 | Writing property lists, making fragments, quota limits | Writing property lists is done, for `user.*`. The rest is not started |
| 9 | Several volumes, striped files | Not started |
| 11 | Version 3: 1 KiB units, no RBMT, other extent records | Not started |

Piece 4 is on main: it overwrites blocks that a file already has, and changes
its times, mode, owner and group, on version 4 volumes. All real Tru64 test
volumes are refused for writing at the moment. The details are in the
[roadmap](linux_production_roadmap.md#the-eleven-pieces-of-writing).

Piece 5, on main since PR 73, adds new data for growing files and holes,
truncate, the usage in the quota files, a growing BMT, extents over many
mcells, and the free space in `statfs`. See
[tru64_write_steps.md](tru64_write_steps.md).

Piece 6 adds new files, directories, hard links, symbolic links and device
nodes, and a growing tag directory (PR 78), and removing files, renaming them
and giving fragments back.

During replay writeback, `t64_vol_write_pinned()` takes a reference under
the XArray lock before testing the pin. The simulator checks that a failed
write keeps the pin and that a successful retry allows reclamation.

### Safety conditions

**Proposal.**

- Domains with clone filesets, several volumes or striped files, and version 3,
  are explicitly read-only, with a message, until their piece exists.
- A file with a fragment gets a block for it before it grows.
- Only drives with a logical sector of 512 bytes are written. A physical sector
  of 4 KiB is fine.
- The log is proven against HP's recovery code in user space.
- Nothing of the project's own is stored on the volume. So the module checks the
  Tru64 structures itself when it mounts for writing.
- The number of a device file has 12 bits for the major number and below them 20
  bits for the minor one. HP's source says so in the comment above
  `bs_bfset_get_dev()` (`bs/bs_domain.c:6552`). If the upper 16 bits are 0 it is
  an old number, with 8 bits for each, or one with major number 0
  (`fs/fs_create.c:415`). So major number 0 with a minor number above 255 is
  refused. The public volumes have no device file.
- Tests write only to copies, and compare bytes.

The module also refuses to write a domain whose bitmap
does not count pages of 8 KiB, has a wrong XOR word, or does not have the blocks
of the reserved files, tag directories and frag files as used, and one with a
quota file that it cannot keep. The full list is in
[tru64_write_steps.md](tru64_write_steps.md#what-is-checked-before-a-domain-is-written-to).

### What the module relies on when it uses and frees space

This is what the code on main reads and writes for that. It was built
after HP's source and is tested on generated volumes only.

| Structure | What the module relies on |
|---|---|
| Storage bitmap | One bit for each page of 8 KiB. A page of the bitmap has a number, then the XOR of all its data words, then 2,046 words for 65,472 bits. The XOR word is checked at mount and kept current |
| Free mcells, BMT | A list of free mcells in each page, with their count in the page header. A list of the pages that have free ones, which starts in the record `BSR_MCELL_FREE_LIST` (7) of page 0 |
| Free mcells, RBMT | Only in its last page |
| New BMT pages | The page number has 27 bits of `id_version`, the version is above it. The extent is in the RBMT. The recovery finds the pages of the BMT with it, so it is in its place before a record changes a new page |
| Extents | `BSR_XTNTS` has 2 entries (one extent and the end). Records `BSR_XTRA_XTNTS` in a chain have up to 32 (31 extents). The last entry only has the end, and the next record starts there. `mcellCnt` in `BSR_XTNTS` counts the records |
| Quota files | An entry for each id at id * 48 bytes, with large limits. Blocks in units of 512 bytes, with fragments, and the number of files. An entry can cross a page, a field does not. They are kept if `quotaStatus` of the fileset says so, for users and for groups |
| Space after a crash | A file can have blocks behind its end |

### What the module relies on when it makes files and names

This is what the code on main reads and writes for that, in addition to
the table above. It was built after HP's source and is tested on generated
volumes only.

| Structure | What the module relies on |
|---|---|
| Tags | 1,022 in each page of a tag directory. Page 0 has, in place of its first entry, the head of the list of pages with free tags and the number of initialized pages. Each such page has a list of its free entries. A sequence number of 0x7fff or more is not used |
| Directory entry | Tag number (4 bytes), size (2), name length (2), name, 1 to 4 zeros, the whole tag (8 bytes). No entry crosses a border of 512 bytes. A free one has the tag number 0 |
| End of a directory page | 12 bytes: the offset of the last entry, a 0, a 1. The size of the last entry includes these bytes, so it reaches the end of the page |
| New directory page | 16 free entries of 512 bytes |
| Use of a free entry | What the name does not need stays a free entry if it has at least 20 bytes |
| New mcells | `BSR_ATTR`, `BSR_XTNTS` and the stat data fill the first one. `BSR_INHERIT` (16) or the target of a symbolic link (`BMTR_FS_DATA`, 254) is in a second one |
| Index of a directory | A directory has one if it has the record `BMTR_DIR_INDEX` (249). Tru64 gives a directory of more than one page an index, but can also use one without |

### What the module relies on when it deletes files and gives fragments back

It was built after HP's source.

| Structure | What the module relies on |
|---|---|
| Deferred delete list | Doubly linked. The head is in the record `BSR_DEF_DEL_MCELL_LIST` (14) of the first mcell of the BMT, the links are in `BSR_XTNTS` of each file. 0 is the end |
| Header of a group of the frag file | A group is 16 pages: 128 slots of 1 KB, and the first one is the header. It has its own page number, the size of its fragments, the number of free ones and the version, which must be 1. A group with `lastFreeFrag` 1 is damaged and left alone |
| `freeList` of a group | 128 numbers of 2 bytes at offset 48. Number 0 is the first free slot, and the number of a free slot is the next one. `freeFrags` says how many there are |
| Lists of groups | In the record `BSR_BFS_ATTR` of the fileset, at offset 152: 8 pairs of the first and the last page, one pair for each size in KB. `0xffffffff` is none. Each header has the next group of its list. A group gets to the end of its list when its first fragment becomes free. Pair 0 is HP's list of free groups, which the module does not change |

## The tools plan

**Proposal.**

| Step | What it is | State |
|---|---|---|
| 1 | HP's tools as judges | `fixfdmn` on main |
| 2 | Correct the generated test volumes | Corrections found so far are on main |
| 3 | HP's log recovery in user space | On main |
| 4 | `advfsdb metadump` for Tru64 volumes: names scrambled by default, no file contents | On main |
| 5 | `mkfs_advfs` for the Tru64 layout: version 4, one volume, a log of at least 512 pages, one fileset with the flag "no fragments" (0x0002) | On main, with `-T` |
| 6 | `fsck_advfs -n` for the Tru64 layout | On main |
| 7 | `fsck_advfs -p` and `-y`, in [steps of their own](tru64_repair_plan.md) | Steps 1 (write the log) and 2 (safe repairs) in review, the other steps not started |
| 8 | Fuzzing against HP's tool | Not started |
| 9 | Retire the project's own version 4 | Not started |

## When a volume of ours counts as a Tru64 volume

**Proposal.** All of these:

1. `fixfdmn` reports nothing.
2. HP's recovery accepts its log and replays it.
3. The reserved areas equal those of the public volumes field by field, except
   ids, dates and sizes.
4. `fsck_advfs` and the module agree.

None of them replaces a real Tru64 system that mounts the volume.
