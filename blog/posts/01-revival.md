---
title: "Reviving a Dead Filesystem Port with AI: AdvFS on NetBSD"
date: 2026-03-07
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, ai, kernel]
series: advfs-netbsd
part: 1
---

Seven years ago, Kamil and I started porting AdvFS to NetBSD.

AdvFS — the Advanced File System from DEC's Tru64 Unix — is not your typical BSD filesystem. It was built around a storage model that still feels ahead of its time: a *domain* that spans multiple physical volumes, *filesets* that are independent directory trees within that domain, a transactional metadata system called FTX, and a file addressing scheme based on 64-bit tags rather than raw inode numbers. DEC had a team of engineers working on it for years. The HP-UX port extended it further.

We got further than most people would expect from two people working evenings and weekends. The reference code we produced is still sitting at `github.com/advfs-netbsd/src` on the `advfs-2` branch: VFS hooks wired up, partial vnode ops, the CFS (cluster filesystem) dependencies stripped out, `localmount` partially working. It was real progress. Then it stopped.

## Why It Stopped

Filesystem development is brutally unforgiving work. The on-disk format is 40-year-old DEC engineering with sparse documentation — the best reference is the source code itself, which spans hundreds of files and was written for Tru64's kernel APIs, not NetBSD's. Every struct you get wrong silently corrupts data. Every locking mistake panics the machine. The transaction system (FTX) is its own mini-database engine that you have to understand completely before you can implement crash recovery correctly.

Two people, spare time, no budget. The context-switching cost alone was brutal — come back after two weeks away from the codebase and you've forgotten which mcell fields are zero-indexed. We made the pragmatic call that most hobby kernel projects eventually make.

## The Experiment

Earlier this year I decided to try something: use Claude (Anthropic's Opus 4.6 model) as a development partner to continue the work. Not as a replacement for engineering judgment — I'm still the one deciding the architecture, reviewing every struct size, approving every design decision. But as a tireless execution partner that can read 40-year-old DEC source code, extract on-disk struct definitions, write C99-compatible validators, run tests, and commit working code without ever getting tired or losing context in the same way I do.

The question I wanted to answer: *can AI-assisted development make a serious kernel filesystem port tractable for a small team?*

Three weeks in, the answer is a cautious yes — with important caveats.

## What Claude Actually Does Well

The first milestone in any filesystem port is getting the on-disk structures right. Before you write a line of kernel code, you need a header file that faithfully represents what's actually on disk. For AdvFS this means extracting from `bs_ods.h` — a 2000-line header written for Tru64 — and translating it into clean, NetBSD-portable C99 with correct sizes, endianness, and field offsets.

This is exactly the kind of work that's tedious and error-prone for humans but well-suited to an AI: read the source, extract the struct, verify the sizes against the comments, write a static assert, write a validator function, write a test. Claude can do a complete struct extraction cycle — source to validated, tested header — in about 10 minutes. I review the output and either approve it or send it back with corrections.

In the first three sessions we extracted 18 on-disk structures with compile-time size assertions and runtime validators:

```
advfs_mcell_id_t       4 bytes   packed page:27|cell:5 BMT address
advfs_tag_t            8 bytes   {num, seq} file identifier pair
advfs_domain_id_t      8 bytes   {tv_sec, tv_usec} legacy domain ID
advfs_lsn_t            4 bytes   log sequence number
advfs_mcell_rec_t      4 bytes   {bCnt:16, type:8, version:8} record header
advfs_mcell_t        292 bytes   24-byte header + 268 bytes of typed records
advfs_bmt_page_t    8192 bytes   16-byte header + 28 mcells (exactly 8192)
advfs_vol_attr_t      36 bytes   per-volume identity (RBMT cell 0)
advfs_domain_attr_t   20 bytes   permanent domain attributes
advfs_domain_mattr_t  48 bytes   mutable domain attributes (seqNum-wins)
advfs_extent_t         8 bytes   {bfPage, vdBlk} one contiguous run
advfs_del_link_t       8 bytes   deferred-delete doubly-linked list entry
advfs_del_rst_t       18 bytes   deletion restart checkpoint
advfs_prim_xt_t       20 bytes   2-entry primary extent array
advfs_extent_rec_t    74 bytes   primary extent map record (BSR_XTNTS)
advfs_uuid_t          16 bytes   RFC 4122 UUID (new; no OG equivalent)
advfs_domain_root_t   64 bytes   on-disk domain anchor (new; no OG equivalent)
advfs_vol_member_t    32 bytes   per-volume membership table entry
```

Every size is verified by `ADVFS_STATIC_ASSERT` at compile time — a C99-compatible typedef trick (`typedef char sa_name[((cond) ? 1 : -1)]`) that produces a "size of array is negative" error if the condition is false. No `_Static_assert`, no C11 required.

Two of the 18 — `advfs_uuid_t` and `advfs_domain_root_t` — have no original equivalent. They're new structures we designed for the NetBSD port. The rest are extracted directly from `bs_ods.h` and `bs_public.h`, translated to NetBSD-style naming, and annotated with field-level offset comments.

### The Fake Superblock Discovery

While reading `bs_init.c`, Claude flagged something important in how the original mkfs initialises the fake superblock at block 16:

```c
/* from bs_init.c in the OG source */
bzero(superBlk, ADVFS_PGSZ);
superBlk[MSFS_MAGIC_OFFSET / sizeof(uint32_t)] = MSFS_MAGIC;
```

That's the complete write: zero all 8192 bytes, then put `0x11081953` at byte offset 1372. Nothing else. Bytes 0–1371 are **guaranteed zeros** on every authentic Tru64/HP-UX AdvFS image.

That guarantee let us design `advfs_domain_root_t` at byte 0 of the fake superblock page. On new images we write it with a CRC32C integrity check. On legacy Tru64 images bytes 0–3 are zero, so the validator returns `ADVFS_E_LEGACY_IMAGE` and mount falls back to BMT discovery at block 32. Two code paths, no new magic location, no format flag — the bzero is the signal.

### The Endianness Confirmation

The HP-UX documentation and several secondary sources describe the format as big-endian. Our initial `ods_endian.h` assumed this. It's wrong.

Tru64 ran on Alpha, which is little-endian. To verify whether the on-disk format matched, Claude ran:

```sh
grep -r 'bswap\|htobe\|be16toh\|be32toh\|be64toh\|ntohl\|ntohs\|htonl\|htons' \
    src/sys/external/gpl2/msfs/dist/msfs/
```

Zero results for anything applied to on-disk struct fields. The source loads fields directly into `uint32_t` variables and uses them. We changed `ADVFS_R32(x)` from `be32toh(x)` to `le32toh(x)`. On NetBSD/amd64 this is a no-op, but the definition is now correct and portable.

## What It Cannot Do

Claude cannot tell you if your design is correct. It can extract `advfs_vol_member_t` from `bsVdParamsT` faithfully, but it cannot know whether a 32-byte membership struct is the right abstraction for the NetBSD port — that's an architectural judgment that requires knowing how the kernel module will use it.

It also cannot replace someone who has read the FFS paper, understands NetBSD's VFS locking rules, or has debugged a kernel panic from a corrupt mcell chain at 2am. The judgment about *which* structs to extract, in what order, with what abstractions — that's still human work.

What it changes is the *ratio*. I spend my time on the 20% that requires deep judgment. Claude handles the 80% that requires careful, tedious execution.

There's also a failure mode worth naming: Claude can be confidently wrong. The big-endian assumption in the initial `ods_endian.h` came from Claude reading documentation rather than source code. The fix only happened because I asked it to verify against actual C. Every output needs a verification step — it's a fast first pass, not ground truth.

## The Series

This is the first post in a series documenting the port as it progresses. Coming up:

- **Post 2**: The AdvFS on-disk format in detail — the fake superblock trick, BMT structure, domain/fileset/tag/extent chain, and what we learned from the source
- **Post 3**: Building the toolchain — `mkfs_advfs`, `advfsdb` (an interactive filesystem debugger), `fsck_advfs`, and `advfs_replay`
- **Post 4**: The NetBSD kernel module — VFS mapping, vnode lifecycle, the FTX transaction system, and first mount

The code is at the repo linked below. `include/advfs/ods.h` is the current deliverable — 18 structs, validators for all of them, tested. The next milestone is `mkfs_advfs` producing a valid mountable image.

If you worked on AdvFS, Tru64, or know the internals — I'd genuinely welcome input. Some of the design decisions we're making now will be hard to change once the kernel module is written.

---

*Tools used: Claude Opus 4.6 via claude-cli (local), NetBSD 10.1 amd64 under QEMU, Debian host. All agent sessions run locally — no cloud execution of kernel code.*
