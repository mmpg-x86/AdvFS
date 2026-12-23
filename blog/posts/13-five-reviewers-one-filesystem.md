---
title: "Five Reviewers, One Filesystem: What Happens When You Show Your Kernel Module Plan to the AI Experts"
date: 2026-03-29
authors: [Tester]
tags: [linux, kernel, filesystem, advfs, code-review, vfs]
series: advfs-netbsd
part: 13
---

I spent two weeks writing what I thought was a thorough implementation plan for an AdvFS Linux kernel module. On-disk format headers, shared libraries, a phased approach from read-only to read-write to journal replay. Test pyramid with six layers. Safety checklist. Risk register. The works.

Then I showed it to five AI reviewer personas, each playing a filesystem developer. They found things I'd never have caught on my own, confirmed instincts I wasn't sure about, and disagreed with each other on questions I thought had obvious answers.

This is the story of that review cycle — what I got right, what I got wrong, and the three arguments that changed how I think about filesystem development.

## The Plan, In Brief

The backstory: AdvFS is a filesystem from DEC's Tru64 UNIX that we've been porting to modern systems. We already have the on-disk format headers extracted (`include/advfs/ods.h`, ~1060 lines), a shared parsing library (`lib/advfs/`, ~285 lines), userspace tools (mkfs, fsck, a debugger called advfsdb), and a test suite. Stage 11 is the Linux kernel module.

The architectural bet I was most proud of: `lib/advfs/` compiles into both userspace tools and the kernel module. Same BMT walking code, same extent resolution, same validation. If `advfsdb` can read an image correctly, the kernel module should too — and if they disagree, the bug is in the VFS glue, not the parsing.

The plan split implementation into three phases: read-only mount first (Phase 1), read-write second (Phase 2), journal replay third (Phase 3). Clear gate criteria at each phase. I defined roles, laid out the code organization, wrote a detailed Step 1.0 through 1.7 for Phase 1, and flagged open questions for the maintainers.

I felt good about it. Then the reviews came back.

## The Thing Everyone Agreed On: BUG_ON Must Die

I had this line in my `advfs_compat.h`:

```c
#define ADVFS_ASSERT(x) BUG_ON(!(x))
```

It seemed reasonable — an assertion should stop execution when it fails. In userspace that's `assert()`, which kills the process. `BUG_ON` is the kernel equivalent, right?

Wrong. Five reviewers, five variations of the same message: *no*.

Iomap Reviewer was the most direct: "Absolutely not. `BUG_ON` is a hard panic — it takes the machine down. You should almost never use `BUG_ON` in filesystem code. A filesystem should never crash the kernel. Period."

Ext4 Reviewer's version was more measured but equally firm: "In ext4, we went through a painful multi-year process to remove BUG_ON calls and replace them with proper error handling. Don't start with them."

Btrfs Reviewer gave me the most useful distinction: assertions against on-disk data aren't assertions at all — they're validation checks. The data is untrusted. A corrupt disk image should produce `-EUCLEAN`, not a kernel panic. He suggested splitting the macro in two:

```c
/* Internal logic errors (programmer bugs): */
#define ADVFS_ASSERT(x) WARN_ON_ONCE(!(x))

/* On-disk validation (untrusted data): */
#define ADVFS_CHECK(x, err, fmt, ...) do { \
    if (unlikely(!(x))) { \
        pr_err("advfs: " fmt "\n", ##__VA_ARGS__); \
        return (err); \
    } \
} while (0)
```

This reframing changed how I think about the lib/ code. Every `ADVFS_ASSERT` in the shared library needs an audit: is this checking internal logic (programmer bug) or on-disk data (untrusted input)? The two have fundamentally different failure modes and recovery strategies. In userspace, both crash the tool, so nobody cares. In kernel, the distinction is life or death for the machine.

I should have known this. I've read about it. But when you're writing code in the abstract, the "right" answer feels academic. When five AI kernel reviewers tell you this exact mistake takes down production systems, it becomes visceral.

## The Great Block Size Debate

This one genuinely surprised me. I had set `sb_set_blocksize(sb, PAGE_SIZE)` — 4096 bytes on x86_64 — because that's what most filesystems do. AdvFS native page size is 8192 bytes. So I had conversion helpers everywhere: `advfs_to_linux_blk()`, shift-by-one arithmetic, half-page handling in `read_folio`.

Iomap Reviewer said: just set the block size to 8192.

```c
sb_set_blocksize(sb, ADVFS_PGSZ);  /* 8192 */
```

One `sb_bread` call = one AdvFS page. No conversion. No off-by-one bugs. No split reads. The VFS handles mismatched `sb->s_blocksize` vs `PAGE_SIZE` fine — ext4 does it on ARM64 with 64K pages.

Ext4 Reviewer agreed. XFS Reviewer was more cautious — he said 4096 is defensible but you need to be extremely careful with `i_blocks` accounting.

I'd been so focused on "the kernel page is 4K, so my block must be 4K" that I never questioned the assumption. The `advfs_to_linux_blk()` helper I was proud of — the one I wrote tests for, the one I put in the risk register — was solving a problem I'd created by making the wrong choice at the top.

This is the kind of thing that's hard to see from inside your own design. The conversion code wasn't wrong. The tests weren't wrong. The risk assessment wasn't wrong. The entire framing was wrong, and I needed someone outside the project to say "why not just... not have this problem?"

We're going with 8192.

## The read_folio War: Three Approaches, Strong Opinions

My original `read_folio` did this:
1. `kmalloc` an 8K scratch buffer
2. Call `lib/advfs` to resolve the extent (logical block → physical block)
3. `sb_bread` the physical block
4. `memcpy` from the buffer_head into the folio
5. `brelse` the buffer_head
6. `kfree` the scratch buffer

Five reviewers, three different recommendations for what I should do instead.

**XFS Reviewer** said: use `block_read_full_folio()` with a `get_block` callback. This is how ext2 and minix do it. You provide a function that maps logical block to physical block, and the VFS handles everything else — buffer lifecycle, folio state, error handling, large folios. My 50-line hand-rolled `read_folio` becomes:

```c
static int advfs_read_folio(struct file *file, struct folio *folio)
{
    return block_read_full_folio(folio, advfs_get_block);
}
```

**Ext4 Reviewer and Btrfs Reviewer** went further: use `iomap` from day one. It's the modern replacement for `buffer_head`-based I/O. It handles read, readahead, write, mmap, direct I/O, and fiemap all in one framework. The upfront cost is higher, but Phase 2 (writes) comes nearly free.

**Iomap Reviewer** was somewhere in between: `block_read_full_folio` is acceptable for Phase 1, but the `sb_bread` + memcpy approach is "functional but suboptimal" and "will show up as a performance bottleneck under any real workload."

**Transaction Reviewer** added a different angle entirely: "You don't have a readahead callback. Without one, the VFS calls `read_folio` one page at a time. For sequential reads, that's 10-50x slower than it needs to be. Implement `readahead` in Phase 1 — it's five lines."

He was right. I'd completely overlooked `readahead`. Five lines:

```c
static void advfs_readahead(struct readahead_control *rac)
{
    mpage_readahead(rac, advfs_get_block);
}
```

The decision we landed on: `block_read_full_folio` + `get_block` for Phase 1, iomap migration for Phase 2. This gives us a working gate faster while keeping a clean upgrade path. And the `readahead` callback from day one, because there's no excuse for a 10-50x regression you can fix in five lines.

But the deeper lesson was about the `kmalloc` in the hot path. XFS Reviewer flagged it: `read_folio` can be called from memory reclaim context. If the kernel is trying to free memory by paging out your pages, and your `read_folio` calls `kmalloc(GFP_KERNEL)` to proceed, you deadlock. The allocation must use `GFP_NOFS`, or better, a pre-allocated mempool.

I knew about `GFP_NOFS` in the abstract. I'd read about it in kernel docs. I still wrote `kmalloc(GFP_KERNEL)` in my plan because it's what you write when you're not thinking about reclaim context. This is why review matters — not for the things you don't know, but for the things you know and forget to apply.

## The Endianness Feud

This was the most heated disagreement between reviewers.

I had `ADVFS_R32(x)` — a project-specific macro that reads a 32-bit little-endian on-disk field. In kernel context it maps to `le32_to_cpu()`. In userspace it maps to `__builtin_bswap32` (or identity on LE platforms). Clean abstraction, works everywhere.

Iomap Reviewer NAK'd it outright: "The kernel has a well-established, battle-tested, annotated endianness framework. Use it. Your custom macros hide the annotation from sparse, which defeats the entire purpose of having static endianness checking. This is non-negotiable for any upstream submission."

He wants on-disk struct fields to use `__le32`, `__le64` in kernel context, and all reads to use `le32_to_cpu()` directly.

XFS Reviewer and Ext4 Reviewer were more moderate: keep the `ADVFS_R32` API at call sites, but map it to `le32_to_cpu` and annotate the struct fields with `__le32` under `ADVFS_KERNEL`.

We went with the hybrid: annotated types in the structs (so sparse works), project macros at call sites (so the codebase stays uniform). Both camps get what they actually care about. The fields are type-safe in the kernel, and developers don't have to write `le32_to_cpu(page->header.pageId)` fifty times in lib/ code.

```c
#ifdef ADVFS_KERNEL
  typedef __le32 advfs_le32_t;
#else
  typedef uint32_t advfs_le32_t;
#endif
```

The interesting thing here isn't the technical choice — it's the values conflict. Iomap Reviewer cares about upstream review conventions: any kernel developer should be able to read the code and recognize the endianness patterns instantly. I care about codebase uniformity: lib/ code shared between userspace and kernel should look the same everywhere. Both are valid. The hybrid gives us both at the cost of a few extra typedefs.

## The Missing Locking Document

Btrfs Reviewer's review hit different from the others. While XFS Reviewer, Iomap Reviewer, and Ext4 Reviewer focused on specific code issues, Btrfs Reviewer zoomed out and asked: "Where's your locking model?"

My plan mentioned locking twice. Once in the safety checklist ("mount lock before node lock, never reversed") and once in a constraint ("Only hold mutex/rwsem around lib/ calls, never spinlock"). That's it.

Btrfs Reviewer's response: "That's not a locking model. That's a prayer."

He wanted a document that answers: What locks exist? What does each protect? What's the ordering? Which operations take which locks? Where can you sleep?

For Phase 1 read-only, the locking is trivial — the VFS inode lock handles almost everything. But Btrfs Reviewer's point was about Phase 2: "The moment you get to writes, you need extent locks, BMT locks, SBM locks, FTX transaction locks. Design the hierarchy NOW. Retrofitting lock ordering into a filesystem that already works is how you get ABBA deadlocks that only show up under fsstress at 3am."

He's right, and I knew he was right while reading it. I'd been thinking of Phase 1 as self-contained — get RO working, worry about RW later. But the locking hierarchy is one of those things where the Phase 1 decisions constrain Phase 2. If I take a lock in `read_folio` that I'll later need to nest inside a transaction lock, I've created a future deadlock that won't show up until Phase 2 stress testing.

The locking document is written now. It's short for Phase 1, but it stubs out where Phase 2 locks will go, so we don't accidentally create ordering violations.

## The FTX Journal Reality Check

Transaction Reviewer and Btrfs Reviewer both flagged the same thing: Phase 3 of my plan was three steps for a full journal implementation.

```
3.0 — advfs_journal.c — in-kernel log replay
3.1 — dirty mount detection + auto-replay
3.2 — xfstests crash tests
```

Transaction Reviewer: "Three steps. For a journal implementation. This makes me nervous."

This persona reviews from the Btrfs transaction-design angle. Its specific concern: FTX isn't jbd2. It's a nested transaction model with redo/undo records, sub-transactions, and agent-specific recovery routines. The Tru64 source for FTX recovery alone is thousands of lines.

Both reviewers said the same thing: Phase 3 needs its own planning round, as thorough as Phase 1 got. We need to decide before Phase 2 coding starts which FTX record types we support, whether we do redo-only or full redo/undo, how nested transactions work, and how FTX interacts with Linux VFS writeback.

I was treating the journal as a follow-on feature. They're treating it as the core of the filesystem. They're right — FTX is what makes AdvFS crash-consistent. Without it, Phase 2 (writes) is just "ext2 with extra steps." The journal isn't a feature; it's the whole point.

## The Things I Got Right

Not everything was criticism. Every reviewer independently praised the shared `lib/advfs/` architecture and the cross-validation against advfsdb.

XFS Reviewer: "Having the same code parse on-disk structures in userspace and kernel, with cross-validation between them, is the gold standard. XFS has libxfs for this exact reason."

Transaction Reviewer: "This is the right architecture. Btrfs doesn't have this (btrfs-progs reimplements too much) and it's a constant source of bugs."

Btrfs Reviewer: "The lib/ reuse strategy is the best part of this plan by far."

The phased approach (RO first, RW second, journal third) got universal approval. So did the test pyramid, the safety checklist, and the gate criteria.

Transaction Reviewer added something that I'll carry forward: "The fact that you already know `advfs_bmt_page_t` can't live on the kernel stack shows you've done your homework. Most new projects learn this from a stack overflow panic."

## What I Learned

The biggest takeaway isn't any single technical fix. It's that filesystem development is a domain where the failure modes are non-obvious and the experts' knowledge is accumulated scar tissue.

I *knew* about `GFP_NOFS`. I *knew* about `BUG_ON` being dangerous. I *knew* about the block size mismatch risk. But knowing something and applying it consistently across a plan are different skills. Review catches the gaps between knowledge and practice.

The second takeaway: experts disagree on real questions. The endianness approach, the `read_folio` strategy, the block size — these aren't questions with objectively correct answers. They're engineering trade-offs where reasonable people weigh the factors differently based on their experience. Iomap Reviewer has upstream-submission instincts. Ext4 Reviewer has ext4 battle scars. Transaction Reviewer has Btrfs-scale performance intuitions. Btrfs Reviewer has error-path paranoia from years of crash debugging.

The right approach isn't to pick one reviewer and follow them. It's to understand what each one is optimizing for and find the solution that satisfies the constraints they all care about.

## What's Next

Phase 1 coding starts once the environment setup is complete (the Debian VM with KASAN, LOCKDEP, and a debug kernel — that's a whole other blog post). The immediate priorities:

1. `advfs_compat.h` with the fixed `ADVFS_ASSERT` / `ADVFS_CHECK` split
2. Annotated endianness types in `ods.h`
3. `fill_super` with `sb_set_blocksize(sb, 8192)` and `fs_context` API
4. `iget5_locked` with generation check
5. `block_read_full_folio` + `get_block` for the data path
6. Extent map caching in `advfs_inode_info`
7. `readahead`, `statfs`, `show_options`, `s_export_ops` stubs

When Phase 1 passes xfstests P0, we'll start the Phase 2/3 planning cycle — with the FTX journal getting its own dedicated design document, as Transaction Reviewer and Btrfs Reviewer demanded.

The plan went from "I think this is ready" to "now I know what I don't know." That's what review is for.
