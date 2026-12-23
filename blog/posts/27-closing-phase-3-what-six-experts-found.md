# Closing Phase 3: What Six AI Reviewers Found in 6,000 Lines

*Post 27 — AdvFS Linux Kernel Module Development Blog*

---

We set out to build a transactional filesystem from 1993 DEC Tru64 technology
and make it run on modern Linux. Phase 3 was supposed to be the hard part:
replace a simple physical journal with a real operational transaction system.
It was. But not for the reasons we expected.

## The Roadmap We Followed

```
Phase 3: Operational FTX
  ✓ 3.0   Design document — 14 sections, all 6 reviewers approved
  ✓ 3.1a  FTX core engine — 393 lines (start/done/fail/pin_page)
  ✓ 3.1b  Tru64 operational logger — safe-page protocol, compact records
  ✓ 3.1c  First agent — FTA_FS_UPDATE_V1 (write_inode migrated)
  ✓ 3.1d  BMT agents (5,6,7,8) — mcell alloc/free
  ✓ 3.1e  SBM agents (33,36) — bitmap alloc/free with lock refactor
  ✓ 3.1f  Extent agents (17,18,19) — extent map updates
  ✓ 3.1g  Dir/tag agents (40-47) — create/unlink/rename/link atomic
         → deleted advfs_journal.c (Phase 2 physical journal, 421 lines)
  ✓ 3.2   Recovery engine — undo incomplete + redo committed (591 lines)
  ✓ 3.3   Dirty mount detection — clean shutdown marker
  ✓ 3.5   Multi-extent support — BSR_XTRA_XTNTS overflow mcells
  ✓ fixes Log interleaving (Ext4 Reviewer R2), log lifecycle (100-mount crash),
         log_init NULL deref (>50 mount crash), UBSAN shift, corruption
         defense-in-depth, KASAN use-after-free
```

15 FTX agents. 4-pass recovery. Safe-page torn-write detection. Atomic
create, unlink, rename, link. Every VFS mutation wrapped in a transaction.
The Phase 2 physical journal — our first working WAL — deleted after all
callers migrated. The module grew from 4,200 to 6,162 lines.

And then six AI kernel reviewers read every line.

## The Audit

We asked our reviewers — XFS Reviewer (XFS), Iomap Reviewer (Linux storage),
Ext4 Reviewer (ext4), Transaction Reviewer (Btrfs transactions), Btrfs Reviewer (Btrfs), and Concurrency Engineer
(synchronization) — to do a comprehensive audit of the
entire codebase. Not a review of a specific commit or feature. A full
read-through of all 6,000+ lines, looking for anything we missed.

They found 46 things.

| Severity | Count | What |
|----------|-------|------|
| **P0 Critical** | 8 | Crashes, data loss, buffer overflows |
| **P1 High** | 12 | Corrupt-disk exploits, endian bugs, recovery gaps |
| **P2 Medium** | 15 | Races, edge cases, correctness issues |
| **Informational** | 11 | Missing features, design debt, style |

Eight P0 bugs. In code that had been reviewed at every stage, tested with
88 test scripts, stress-tested with 1,800 mount cycles, and approved for
merge multiple times.

## The P0 Hall of Shame

**C1: The Pointer We Set to NULL and Then Used.** Concurrency Engineer found that our
stale-pointer fix (from a previous KASAN investigation) set `mc = NULL`
before a chain walk, but the code after the walk still dereferenced `mc`
for BMTR_FS_STAT. Every multi-extent file — the feature we just shipped
in Phase 3.5 — would crash the kernel on open.

**C3: The Name That Ate the Heap.** XFS Reviewer found that our directory
recovery callbacks read `namecount` from the on-disk log record and
passed it directly to `memcpy`. A corrupt log record with `namecount =
65535` would copy 64KB from a 256-byte buffer into the kernel heap.
Classic buffer overflow. In 2026. In reviewed code.

**C4: The Free That Raced the Read.** XFS Reviewer again. Our multi-extent
`krealloc(ii->xt)` freed the old extent array while writeback's
`iomap_begin` was still reading it. No lock, no RCU, no seqcount. The
locking design document (DP-2.L) specified seqcount + kfree_rcu for
exactly this case. We never implemented it.

**C6: The Shared Lock That Wasn't Sharing.** Transaction Reviewer found that two
concurrent writers entering `advfs_iomap_begin` under shared `i_rwsem`
both modified the extent array simultaneously. One allocation silently
vanished — SBM blocks allocated but not in the extent map. Silent space
leak and data corruption. This would fire immediately under `fsstress
-p 4`.

These aren't subtle timing bugs or exotic corner cases. C1 is a NULL
pointer. C3 is an unchecked length. C6 is two writers modifying the same
array without a lock. The kind of bugs you'd expect a first-year code
review to catch.

## Why Reviews Didn't Catch Them

The honest answer: our review process was optimized for the wrong thing.

We reviewed **commits**, not **states**. Each review looked at the diff —
what changed from the previous version. The diff was always clean. But the
bugs lived in the interactions between features developed at different
times:

- C1 was introduced when the stale-pointer fix (from the KASAN
  investigation) was applied to code from the multi-extent feature (Phase
  3.5). Neither reviewer saw both halves of the interaction.

- C4 existed from the day we added `krealloc` for dynamic extent arrays.
  The locking design doc said "use seqcount." The implementation said
  "TODO." 15 reviews later, nobody noticed the TODO was still there.

- C6 was inherent in the Phase 2 iomap_begin design. It was safe when
  files had fixed 2-entry extent arrays (no modification needed for
  contiguous extends). Multi-extent made it unsafe. The reviewers who
  approved multi-extent didn't re-review iomap_begin.

The lesson: **periodic full-codebase audits find bugs that incremental
reviews miss.** Every 2,000 lines of new code, stop and read everything
from scratch.

## The Bugs We Fixed Along the Way

Phase 3 wasn't just the FTX implementation. It was a running battle
against emergent bugs:

**The Block That Ate the Superblock** (blog post 23). Create+delete
cycles leaked SBM blocks (unlink didn't free extents). After enough
cycles, the allocator returned blocks overlapping reserved metadata.
Domain root overwritten with ASCII "data." Fix: defense-in-depth guards
+ evict_inode SBM free.

**The Ghost in the Sanitizer** (blog post 24). KASAN use-after-free in
`advfs_mcell_find_rec`. Root cause: dual-path BMT access — write_inode
used FTX pin_page (in-place buffer_head) while mcell_alloc used
io.read/io.write (copy semantics). Concurrent execution on the same BMT
page lost one thread's changes. Fix: migrate mcell_alloc to pin_page
(Phase 3.1d).

**The Hundred-Mount Crash** (blog post 25). Kernel panic at mount cycle
~85. Three interacting bugs in the log lifecycle: `next_lsn` reset to 1
on every mount, `find_tail` saw ghost pages from previous sessions,
shutdown didn't invalidate old log pages. Fix: shutdown writes to page 0,
find_tail checks page 0 first, next_lsn from on-disk state.

**The Ghost That Wouldn't Die** (blog post 26). Same category, different
manifestation. NULL deref in `advfs_log_init` after >50 mount cycles.
`make_pg_safe` corrupted the clean shutdown marker, causing find_tail to
misidentify the log state. Fix: bypass make_pg_safe for clean marker,
add pgSafe check in clean detection.

**The Interleaving Bug** (Ext4 Reviewer R2). Concurrent `ftx_done` calls
interleaved log records because `log_lock` was per-record, not
per-commit. Recovery scanner grouped by position, misassigning records
to wrong transactions. Fix: hold `log_lock` across entire commit.

Every one of these was found by testing or review, not by users. Every
one was fixed before it reached production. That's the process working.
But it's also the process revealing that 6,000 lines of filesystem code
is enough surface area for bugs to hide in interactions between features,
between sessions, between threads.

## What We Learned

**1. The boring test is the important test.** The hundred-mount crash
wasn't found by our recovery test, our concurrent test, our stress test,
or our KASAN test. It was found by: mount, write, umount, repeat. The
simplest possible test, run 100 times. No filesystem developer tests
this because who mounts a filesystem 100 times in a row? Turns out:
Docker does, on every container restart.

**2. Reviews catch logic bugs, not state bugs.** Our reviewers are among
the best in the Linux kernel community. They caught the Ext4 Reviewer interleaving
bug, the Concurrency Engineer lock ordering issue, the Iomap Reviewer dual-path race. But
they didn't catch `next_lsn = 1` because it looks correct in isolation.
The bug is in the accumulation across sessions — invisible in a single
code review pass.

**3. The audit found 8 P0s in reviewed code.** Not one or two — eight
critical bugs, any of which could crash the kernel or lose data. These
weren't in dark corners. C1 is in `fill_inode` (called on every file
open). C6 is in `iomap_begin` (called on every write). They survived
because each feature was reviewed in isolation, and the dangerous
interactions were between features.

**4. Multi-extent was the riskiest addition.** Phase 3.5 (multi-extent
support, ~283 lines) generated 4 of the 8 P0s: C1 (NULL after chain
walk), C4 (krealloc race), C6 (shared i_rwsem), C7 (NULL xt pointer).
The feature was small but it changed a fundamental invariant: the extent
array went from fixed-size (compile-time safe) to dynamic (runtime
unsafe). Every existing code path that touched extents needed re-audit.

**5. The log lifecycle is the hardest subsystem.** Three separate crashes
in the log init/shutdown path, each from state accumulating across mount
sessions. The operational log with safe-page protocol is ~400 lines but
produced more crash bugs than the 600-line recovery engine. Circular
buffers with persistent state across sessions are inherently hard to get
right.

## The Numbers

| Metric | Phase 2 End | Phase 3 End |
|--------|-------------|-------------|
| Module lines | 4,200 | 6,162 |
| FTX agents | 0 | 15 |
| Recovery passes | 0 (page replay) | 2 (undo + redo) |
| Test scripts | 73 | 88+ |
| Mount cycle record | ~50 (crash) | 1,800 (clean) |
| Reviewer findings (total) | ~30 | 46 (full audit) |
| Blog posts about crashes | 1 | 4 |

## What's Next

Phase 3 is functionally complete. The P0 and P1 fixes are in progress.
After those merge and pass the final gate:

- **xfstests `-g quick`** — real filesystem test suite, not just our scripts
- **NVMe testing** — real hardware, real power failure, real performance
- **Phase 4: Multi-Volume Domains** — the original AdvFS promise: native
  multi-device with extent-level placement
- **Phase 5: Containers** — xattrs, COW clones, quotas — making AdvFS
  useful for Docker/Kubernetes

The filesystem that started as a research curiosity — "can we make a
1993 DEC filesystem work on modern Linux?" — is becoming a real system.
It has transactions, crash recovery, multi-extent files, and 88 test
scripts. It also has 46 bugs found by expert audit, which is exactly
how production-quality software gets made: not by writing perfect code,
but by having the right people read every line.

---

*Phase 3 development: ~2 months. Lines added: ~2,000. Lines deleted: 421
(Phase 2 journal). Bugs found by reviewers: 46. Bugs found by testing: 5
crashes, 1 KASAN, 1 UBSAN. Total mount cycles survived: 1,800. Blog
posts about things that crashed: 4.*
