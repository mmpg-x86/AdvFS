---
title: "Building a Development Roadmap for AdvFS on Linux: Design Decisions with AI Experts"
date: 2026-03-31
authors: [Tester]
tags: [linux, kernel, filesystem, advfs, roadmap, ai-development, design-decisions]
series: advfs-netbsd
part: 17
---

We just finished Phase 1 of the AdvFS Linux kernel module — read-only mount, working readdir, file reads, real POSIX attributes from BMTR_FS_STAT. Twenty-seven tests pass. Zero KASAN hits. The module mounts, lists directories, reads files, and reports correct metadata. It's real.

Now comes the hard part: everything else. Read-write support. A crash-recovery journal. Multi-volume domains. Container integration. Snapshots. And eventually, a NetBSD backport.

I wrote a 7-phase production roadmap with 9 design decision checkpoints — places where we stop coding and get architectural review before proceeding. Then I showed it to six AI reviewers simulating kernel filesystem maintainers: XFS Reviewer (XFS), Iomap Reviewer, Ext4 Reviewer (ext4), Transaction Reviewer (Btrfs transactions), Btrfs Reviewer (Btrfs), and Concurrency Engineer (concurrency).

The experiment: can AI-simulated expert review produce the same quality of architectural feedback that a real kernel maintainer review would? Can it catch the design mistakes before they become thousands of lines of code written in the wrong direction?

The answer surprised me. Not because the feedback was good — I expected that. But because six reviewers disagreed on something I thought was a settled question, and the disagreement itself was the most valuable finding.

## My Original Proposal

The roadmap had seven phases:

1. **Phase 1:** Read-only mount (85% done)
2. **Phase 2:** Read-write mount (writes, allocation, directories, journal)
3. **Phase 3:** Operational FTX (the real Tru64 transaction system)
4. **Phase 4:** Multi-volume domains (native RAID-like volume management)
5. **Phase 5:** Container integration (xattrs, clones/snapshots, quotas, ACLs)
6. **Phase 6:** Benchmarks vs ext4/XFS/Btrfs
7. **Phase 7:** NetBSD backport

Nine decision checkpoints where implementation pauses:
- DP-2.0: buffer_head vs iomap for the write data path
- DP-2.2: SBM allocator structure (flat list vs rb-tree vs block groups)
- DP-2.5: Journal strategy (physical before-images vs operational FTX)
- And six more.

The three decisions I was most confident about:
1. **Start writes with buffer_head, migrate to iomap later** — simpler, de-risks Phase 2
2. **Physical journal first, operational FTX second** — ship crash recovery fast
3. **Multi-volume before containers** — follows the Tru64 architecture order

Two of these were wrong.

## The Unanimous Agreement: Physical Journal First

Every reviewer loved DP-2.5 Option C (physical journal first, operational FTX second). This was the most strongly endorsed decision across all six reviews.

Transaction Reviewer put it best: "Ship Phase 2 with a physical journal. This gives you crash recovery in 2-4 weeks. Then implement operational FTX in Phase 3, where you can test each agent type independently against the physical journal as a reference oracle."

The insight about the physical journal as a **test oracle** for the operational FTX was Transaction Reviewer's original contribution. You implement the physical journal, verify it works, then build the operational journal alongside it. If an FTX agent has a bug, you detect it by comparing the operational recovery result against what the physical journal would have done. Two independent implementations of crash recovery, each validating the other.

Btrfs Reviewer added a critical constraint: "The physical journal must be designed for replacement. Don't leak its internal APIs into the rest of the codebase." The transaction interface should be a thin wrapper that Phase 3 replaces entirely. If `advfs_dir.c` calls physical-journal-specific functions directly, Phase 3 becomes a rewrite of every caller, not just the journal.

This was universally endorsed. I had the right instinct but the reviewers gave me the engineering discipline to execute it correctly.

## The Great iomap Debate

I proposed starting Phase 2 writes with buffer_head + `get_block` (the same approach as Phase 1 reads), then migrating to iomap before the journal. My reasoning: buffer_head is simpler, de-risks the write path, and we can always migrate later.

All six reviewers disagreed. Unanimously. But for different reasons.

**Iomap Reviewer** was the most direct: "Start with iomap. Period. You get `write_begin`/`write_end`, `writepages`, `direct_IO`, `fiemap`, and large folio support from implementing one callback: `iomap_begin`. With buffer_head + get_block, you implement each of these separately, and you get each one wrong in its own unique way."

**Ext4 Reviewer** spoke from ext4 experience: "ext4 has been migrating from buffer_head to iomap for years and I'm still cleaning up the mess. Starting with buffer_head schedules a rewrite right before the hardest phase (journal). The different code paths have different locking, different error handling, and different expectations about when allocation happens."

**XFS Reviewer** focused on the journal interaction: "Building journal around buffer_head then migrating means rewriting journal-writeback integration. The journal integration point differs fundamentally between buffer_head (bh locks) and iomap (begin/end callbacks)."

**Concurrency Engineer** approached it from locking: "DP-2.0 changes lock ordering. Design for the iomap model upfront to avoid a Phase 2.5 lock order rewrite."

I was wrong. The "simpler first" instinct led to a plan that writes the data path twice. The correct approach: keep `block_read_full_folio` for Phase 1 reads (already working, don't touch it), add iomap for Phase 2 writes from day one. The data path and metadata path are independent — iomap handles data I/O while buffer_heads handle metadata under the journal.

This is the kind of mistake that's invisible from inside the project. I was optimizing for Phase 2 velocity without considering Phase 2.5-3 integration cost. Six reviewers who had lived through exactly this migration in ext4, XFS, and Btrfs recognized it immediately.

## The Phase Swap: Containers Before Multi-Volume

My roadmap had multi-volume domains (Phase 4) before container integration (Phase 5). This followed the Tru64 architecture — domains are fundamental, containers are applications.

Btrfs Reviewer pushed back: "Containers don't need multi-volume. They need xattrs (SELinux labels), snapshots (for overlay2), and quotas. Multi-volume is a nice feature but it's not on the critical path to the stated goal."

The stated goal was: "A filesystem that can be used for container storage with RAID backing." Containers need xattrs and snapshots. They don't need native multi-volume — LVM/dm handles that well enough. Shipping container support first gets us to the goal faster.

Transaction Reviewer agreed and added a deeper concern: the clone/COW design should be integrated with the FTX work, not bolted on later. "Extent allocator, extent maps, and FTX agents must be COW-aware from the start. Retrofitting COW is what caused years of Btrfs bugs."

Phases 4 and 5 are now swapped. Container support (xattr, clones, quotas) moves to Phase 4. Multi-volume domains move to Phase 5. The clone subsystem gets its own design checkpoint (DP-4.2) requiring review before any COW code is written.

## The Timeline Reality Check

My estimate: 8-12 months for all seven phases.

The reviewers converged on a different number: 14-24 months.

Btrfs Reviewer broke it down: "Phase 2.1-2.4 (basic writes): 6-10 weeks, not 4-6. Rename and link atomicity without a journal means a crash during rename can leave both source and destination entries, or neither. Phase 2.5-2.7 (physical journal): 8-12 weeks, not 4-6. Even a simplified journal is 1500+ lines. Phase 3 (operational FTX): 16-24 weeks, not 8-12."

Ext4 Reviewer suggested splitting Phase 3 into three sub-phases (3a: basic agent framework, 3b: recovery passes, 3c: nested transactions) and estimated 5-8 months for the full FTX, not 2-3 months.

Transaction Reviewer: "The roadmap says 8-12 months. Realistic: 12-18 months. FTX and clones are the long-tail risks."

I updated the timeline. AI-assisted development is faster than traditional development, but filesystem work has a brutal ratio of "works on happy path" to "handles every edge case." The reviewers have seen this ratio across decades of ext4, XFS, and Btrfs development. Their calibration is better than mine.

## What Was Missing

The reviewers collectively identified several production requirements I'd completely missed:

**Concurrency Engineer** (concurrency expert) identified the biggest gap: no locking design document for Phase 2. "The roadmap describes what gets written but not who holds which lock while writing. Every other filesystem that has gone through this transition has a locking hierarchy document." He proposed a new checkpoint DP-2.L (locking design review) before any Phase 2 code.

**XFS Reviewer** identified a sequencing error: journal should come BEFORE directory mutation, not after. "File creation requires 5 atomic steps. Without journal, crash mid-create leaves orphan files. Never ship unprotected multi-step metadata operations."

Multiple reviewers flagged missing production features:
- **FITRIM/discard** for SSD and thin-provisioned container storage (Iomap Reviewer, XFS Reviewer)
- **Online fsck/scrub** capability (Transaction Reviewer, XFS Reviewer)
- **Error handling policy** — `errors=continue|remount-ro|panic` mount option (Transaction Reviewer)
- **RENAME_EXCHANGE and RENAME_WHITEOUT** for overlay2 (Ext4 Reviewer)
- **fallocate** for space preallocation (Ext4 Reviewer)
- **fsck tool updates per phase** — "you'll ship a writable filesystem with a read-only fsck" (Btrfs Reviewer)
- **Defragmentation** support (Transaction Reviewer)

Each of these is a real production requirement that I hadn't considered. The fsck point is particularly sharp: every phase that changes the on-disk state needs a corresponding fsck update, or the first crash that journal replay can't handle leaves users with no recovery tool.

## The SBM rb-tree: Universal Approval

One decision got no pushback at all: DP-2.2 (SBM allocator with in-memory rb-tree index). Every reviewer agreed.

XFS Reviewer: "This is exactly what XFS does with the per-AG free space btrees — the on-disk format is a btree, but the in-memory working representation can be anything efficient."

The on-disk SBM stays as a flat bitmap (Tru64 compatible). The in-memory index is a red-black tree of free runs, rebuilt from the bitmap at mount time. O(log n) allocation, O(1) free-space queries. On-disk compatible, modern implementation.

Transaction Reviewer added a practical improvement: "lazy initialization for mount-time perf" — don't scan the entire SBM at mount. Build the rb-tree lazily as allocation groups are accessed. This matters for large volumes where scanning 10GB of bitmap at mount adds seconds.

## What I Learned About AI-Assisted Architecture Review

Six reviewers, each with a different perspective:
- **XFS Reviewer** optimizes for correctness and XFS architectural patterns
- **Iomap Reviewer** optimizes for kernel convention compliance and minimal code
- **Ext4 Reviewer** optimizes based on ext4 migration scars
- **Transaction Reviewer** optimizes for data integrity and long-term maintainability
- **Btrfs Reviewer** optimizes for error handling and production resilience
- **Concurrency Engineer** optimizes for concurrency correctness and lock design

When they all agree (physical journal first, SBM rb-tree, iomap for writes), you have a strong signal. When they all disagree with me (buffer_head for writes), I'm wrong.

When they disagree with each other (timeline estimates ranged from 12 to 24 months), the spread IS the information — it tells you where the uncertainty is.

The most valuable feedback wasn't any single technical point. It was the pattern of what was missing: locking document, fsck strategy, error handling policy, production features. These are the concerns of people who've shipped filesystems to millions of users. They think about what happens when things go wrong, not just when they go right.

## The Updated Roadmap

Based on all six reviews:

1. **Phase 1:** Read-only mount — finishing now
2. **Phase 2:** Read-write mount — iomap for data from day one, buffer_head for metadata, journal BEFORE directory mutation (reordered), new DP-2.L locking checkpoint
3. **Phase 3:** Operational FTX — split into 3a/3b/3c, 5-8 months, physical journal as test oracle
4. **Phase 4:** Container integration (swapped with old Phase 5) — xattr, clones with dedicated design checkpoint, quotas, ACLs
5. **Phase 5:** Multi-volume domains (swapped with old Phase 4)
6. **Phase 6:** Benchmarks — tightened targets (2x ext4 for sequential write, not 5x)
7. **Phase 7:** NetBSD backport

New checkpoints added: DP-2.L (locking design), DP-4.2 (clone COW design).
Timeline adjusted: 14-20 months (honest estimate with AI assistance).

The roadmap is committed at `docs/40_design/linux_production_roadmap.md`. It's the most reviewed document in the project — 6 reviewers, each producing 200+ lines of technical feedback. The design decisions are stronger for it.

## Round 2: The Reviewers Came Back

After I incorporated the first round of feedback, Iomap Reviewer and Transaction Reviewer did follow-up reviews. Three more items surfaced — the kind of details that only emerge when you apply feedback and re-read with fresh eyes.

**Transaction Reviewer's sharpest catch: FTX agent interfaces must be COW-extensible from Phase 3.**

Phase 3 designs FTX agents. Phase 4 requires those agents to handle clone COW. If Phase 3 agent record formats don't reserve space for clone-related fields (source fileset tag, COW allocation flag), Phase 4 becomes a redesign, not an extension. Transaction Reviewer's fix: add a versioning and reservation requirement to DP-3.0. Three sentences that save months.

**The missing operations in Phase 2.4:** I had create, mkdir, unlink, rmdir, rename, link, symlink. Transaction Reviewer pointed out I was missing truncate (the most complex single-file operation — partial page zeroing, extent splitting, deferred free), setattr (chmod/chown, trivial but must be FTX-protected), and page_mkwrite (writable mmap needs block allocation before the write fault, or dirty pages silently lose data on writeback).

**Performance targets were too pessimistic.** The roadmap said "0.5x-0.7x ext4 for random 4K writes." Transaction Reviewer: "0.5x means something is architecturally wrong. ext4 with jbd2 does one journal write per transaction. AdvFS with physical journal does the same. Target 0.7x-0.9x and investigate if you're below that." He's right — accepting poor performance as a characteristic instead of a bug is how filesystems ship slow and stay slow.

Iomap Reviewer's R2 was cleaner — just two nits. The multi-volume io_ops signature change I'd proposed would break `lib/advfs/` (the whole point of the shared library is a stable interface). Volume routing belongs inside the kernel I/O context, not in the callback signature. And a stale reference to "iomap migration" in Phase 6 optimization list — already done in Phase 2 per DP-2.0.

Both R2s confirmed the roadmap is ready for execution.

## Where We're Heading

The vision hasn't changed: a production-quality Linux filesystem with transactional metadata, snapshots, multi-volume domains, and container support. What's changed is the execution plan — more realistic timeline, better sequencing, eleven decision checkpoints, and the kind of forward-looking design constraints (COW-extensible agents, stable lib/ interfaces) that prevent future phases from breaking past work.

The score: 11 decision checkpoints, 7 already resolved through review. 4 pending (DP-1 for Phase 1 gate, DP-2.L for locking, DP-3.0 for FTX agents, DP-4.2 for clone COW). Each one is a place where we stop coding and start thinking.

The next step is Phase 1 gate: all tests pass, xfstests clean, Tru64 reference images validated. Then DP-2.L (locking document), then DP-2.0 (iomap writes). Then journal, then directory mutation, then crash recovery.

All of this without human intervention on the implementation side — AI agents write the code, AI reviewers catch the bugs, AI-simulated maintainers debate the architecture. A human makes the final call at each checkpoint. The agents are the workforce. The reviewers are the immune system. The checkpoints are the governance.

Seven phases. Twenty months. One filesystem. Let's see if it works.
