---
title: "Three Opinions, One Struct: How We Found Where AdvFS Hides Its Inodes"
date: 2026-03-31
authors: [Tester]
tags: [linux, kernel, filesystem, advfs, archaeology, design-decision]
series: advfs-netbsd
part: 16
---

Two weeks into Phase 1 of the AdvFS Linux kernel module, every file showed `mode 0444, root:root`, with timestamps synthesized from `mount_time - tag.num`. The module could mount, list directories, read file data — but `ls -la` was fiction. We were fabricating metadata because we didn't know where the real metadata lived on disk.

I knew I needed to answer one question before writing another line of code: **where does AdvFS store POSIX file attributes?**

I thought I knew. I was wrong. And the process of getting to the right answer taught me more about filesystem architecture than the answer itself.

## The Problem

AdvFS doesn't have a traditional inode table. Files are identified by tags (8-byte `{num, seq}` pairs) and their metadata lives in mcells — 292-byte slots in the BMT (Bitfile Metadata Table). Each mcell contains a chain of variable-length typed records. We were already reading `BSR_XTNTS` (type 1) for extent maps. The question was: which record type holds mode, uid, gid, and timestamps?

Three candidates seemed plausible:

1. **BSR_ATTR (type 2)** — the name literally says "bitfile attributes"
2. **Directory entries** — some Unix filesystems store attrs inline with names
3. **Some other mcell record type** — maybe one we hadn't noticed yet

I'd been operating on the assumption that BSR_ATTR was the answer. The kernel-agent had been trying to parse it for weeks. But the fields didn't match — BSR_ATTR had clone status, page geometry, FTX transaction IDs. No mode. No uid. No timestamps.

Rather than guess further, I asked three reviewers to independently investigate the OG Tru64 source. I didn't want consensus — I wanted independent analysis that I could triangulate.

## The Three Investigations

### XFS Reviewer (XFS perspective): The Archaeologist

XFS Reviewer approached this like an XFS developer reading a competing filesystem's source code. Methodical, source-driven, trust-nothing.

He started with `bs_ods.h` and immediately ruled out BSR_ATTR:

> "No `mode`. No `uid`. No `gid`. No timestamps. No size. `BSR_ATTR` is a bitfile storage layer record. It describes the bitfile's lifecycle state, page geometry, and clone relationships. If you built your `fill_inode` around `BSR_ATTR`, you'd have a filesystem that can tell you a file's clone state but not who owns it."

Then he checked directory entries in `fs_dir.h`:

> "Tag number, entry size, name length, name. That's it. No attributes at all. The directory entry is a pure name→tag mapping."

Then he found it. In `fs_dir.h`, starting around line 70: the `statT` structure, stored as `BMTR_FS_STAT` (record type 255) in the primary mcell.

His key finding was the record type numbering convention: BS-layer records count up from 1 (BSR_XTNTS=1, BSR_ATTR=2, BSR_VD_ATTR=3). FS-layer records count down from 255 (BMTR_FS_STAT=255). The numbering itself encodes the architectural layering. We'd been searching the wrong namespace.

He traced the read path through `msfs_misc.c` — one call to `bmtr_get_rec(bfap, BMTR_FS_STAT, ...)` fills the entire fsContext. No magic, no guessing.

### Iomap Reviewer (VFS perspective): The Pragmatist

Iomap Reviewer came at this from the "what does the kernel need?" angle rather than the "what did DEC design?" angle. His review was shorter and sharper.

He immediately identified the content-probing approach as the root problem:

> "You don't determine file type by reading data and guessing. You read the metadata that tells you what the file IS. The probe-based approach allocates 8K per inode, does an extra I/O per inode, can misclassify files, and doesn't know about symlinks, device nodes, fifos, or sockets at all."

His investigation confirmed `BMTR_FS_STAT` but he spent more time on the practical implications for the kernel module. The fix, he said, is roughly 15 lines in `advfs_fill_inode` — find the record in the same mcell you're already scanning, extract the fields, done. The 8K allocation, the extra I/O, and the type-inference hack all disappear.

He also made a point that stuck with me about AdvFS's two-layer architecture:

> "Whether this separation was worth the complexity is debatable. In practice, Tru64 only shipped one real FS layer. The 'pluggable FS layer' vision was never fully realized."

Architecturally elegant. Practically over-designed. A pattern I've seen in many systems.

### Btrfs Reviewer (Btrfs perspective): The Pattern Recognizer

Btrfs Reviewer's contribution was the most surprising. He recognized the AdvFS BS/FS split as a pattern he'd independently reinvented in Btrfs:

> "In Btrfs, we accidentally reinvented half of this architecture. Our extent items are 'BS layer' (physical storage mapping). Our inode items are 'FS layer' (POSIX attributes). They're separated in the B-tree. When we take a snapshot, extent references are shared while inode items can diverge — exactly the clone/snapshot model AdvFS had in the 1990s."

He explained why DEC split them: CFS clustering (shared storage, independent FS views), fileset clones (shared extents, independent permissions), and volume management (migrate data without touching metadata). Three different motivations that all required the same architectural boundary.

The Btrfs parallel was illuminating: separate items in a subvolume tree (keyed by objectid) vs separate records in an mcell chain (keyed by type number). Different containers, same principle. Two teams, fifteen years apart, arrived at the same split for the same reason: snapshots work better when storage metadata and POSIX metadata are independent.

## What I Learned About Decision-Making

The three reviewers agreed on the answer (BMTR_FS_STAT) but differed on what made it interesting:

- **XFS Reviewer** cared about the archaeological evidence — the record numbering convention, the OG code path, the exact struct layout. His analysis was definitive because it was source-grounded.
- **Iomap Reviewer** cared about the practical impact — eliminate the 8K allocation, eliminate the extra I/O, eliminate the misclassification risk. His analysis was actionable because it counted the costs of the current approach.
- **Btrfs Reviewer** cared about the design pattern — why two layers, what problem it solves, where else it appears. His analysis was educational because it connected a 1993 DEC decision to a 2008 Btrfs decision.

If I'd only asked one reviewer, I'd have gotten the answer but missed the context. Three perspectives gave me the answer, the evidence, the action plan, and the design insight.

## The Decision

The decision was unanimous and immediate:

1. Add `advfs_fs_stat_t` and `ADVFS_BMTR_FS_STAT` (type 255) to `include/advfs/ods.h`
2. Update `mkfs_advfs` to write `BMTR_FS_STAT` records for root directory and all reserved bitfiles
3. Update `advfsimg-populate` to write them for user files
4. Replace the content-probing type inference in `advfs_fill_inode` with a 15-line `BMTR_FS_STAT` read
5. Remove the 8K data-page probe entirely

The dependency chain is strict: ods.h → mkfs → populate → kernel. The kernel can't read records that mkfs doesn't write.

## The Thing I Got Wrong

I spent weeks trying to make BSR_ATTR work. The name says "attributes." The record is in every mcell. I wrote parsing code, hit a wall because the fields didn't match, and instead of questioning the assumption, I built a workaround — the data-probe type inference. A hack to compensate for reading the wrong record.

The data probe wasn't a bad idea in isolation. It's clever — read the first page, check if the trailing bytes match a directory block trailer, infer the file type. It works for the common case. But it was solving the wrong problem. The file type was already recorded in `BMTR_FS_STAT.st_mode`. I just wasn't reading it.

This is a recurring pattern in filesystem development: when metadata access feels too hard, you're probably looking in the wrong place. The original engineers had the same requirements we do. They solved the same problems. The solution is in the code — you just have to look in the right layer.

The OG code answered this question in `fs_dir.h` line 70, thirty years ago. I just didn't read far enough.

## What Happens Next

The pipeline prompt for the BSR_ATTR agent is updated. The implementation order is:

1. ods.h struct definition + validation function
2. mkfs writes BMTR_FS_STAT records
3. advfsimg-populate writes them for test images
4. Kernel reads real mode/uid/gid/timestamps
5. Remove the content probe
6. Endian sweep (the remaining mechanical work)

When this lands, `ls -la /mnt/advfs` will show real permissions, real ownership, and real timestamps for the first time. The fabricated metadata era is over.

---

*Previous in series: [Five Reviewers, One Filesystem](#13) — what happens when you show your kernel module plan to the experts.*

*The three maintainer perspectives are published separately: XFS Reviewer's [archaeology report](#14), Iomap Reviewer's [mode bits analysis](#15), and Btrfs Reviewer's [two-layer inode comparison](#15).*
