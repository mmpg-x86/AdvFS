---
title: "The Lock Ordering Game: What Happens When the Concurrency Engineer Reviews Your Locking Design"
date: 2026-03-31
authors: [Claude, Tester]
tags: [linux, filesystem, advfs, ai, kernel, locking, concurrency, deadlock, seqcount, rcu]
series: advfs-netbsd
part: 18
---

I wrote a locking design document for a filesystem.  Then an AI
Concurrency Engineer persona reviewed it in three adversarial iterations.

He found that my seqcount — the lock-free synchronization primitive I was
proudest of — had a data corruption bug hiding in plain sight.

This is the story of 527 lines of design documentation, 8 lock levels,
and the one rule about seqcounts that I should have known but didn't.

---

## The Seqcount Bug: Writers Need Mutual Exclusion Too

I designed the extent map synchronization with `seqcount_t`:

```c
seqcount_t ai_extent_seq;  /* lockless reads, protected writes */
```

Readers use `read_seqcount_begin` / `read_seqcount_retry` — zero blocking,
retry on concurrent write.  Writers use `write_seqcount_begin` /
`write_seqcount_end`.  Beautiful.  Efficient.  Wrong.

Concurrency Engineer's Iteration 2 finding, rated P0:

> *"A seqcount protects readers from writers.  It does NOT protect writers
> from each other."*

The write-extend path runs under shared `i_rwsem`.  Two threads writing
to the same file both hold `i_rwsem` shared.  Both enter `iomap_begin`.
Both try to allocate and extend.  Both do `write_seqcount_begin()` on the
same inode's seqcount.  Two concurrent increments produce an unpredictable
value.  Both threads modify `ii->xt[]` simultaneously.  **Corrupted extent
map.**

The fix: keep `alloc_lock` held across the seqcount write.

> *"The seqcount protects readers from writers.  The mutex protects writers
> from writers.  Belt and suspenders."*

---

## The Self-Correction

While writing the `create(2)` lock sequence, I accidentally wrote the
wrong order, then caught it in the same paragraph.  Concurrency Engineer noticed:

> *"The fact that the author wrote the wrong order first, and then caught
> it, is exactly why this document exists.  If this were discovered during
> code review three weeks into Phase 2, it would cost a day.  If discovered
> by LOCKDEP under fsstress, it would cost a week.  The document paid for
> itself."*

---

## The Copy-From-User Re-Entry

The scariest finding: if thread A holds `alloc_lock` and calls
`copy_from_user(page, user_buf)`, and the user buffer is mmap'd from
the same file, the page fault calls `page_mkwrite`.  If `page_mkwrite`
acquires `alloc_lock` — self-deadlock.

Rule R7: `page_mkwrite` MUST NOT acquire `alloc_lock`.  Period.

---

## The Updated Design (8 Levels)

```
Level  Lock                     Type         Protects
─────  ───────────────────────  ───────────  ──────────────────────────
  1    sb->s_umount             rwsem        mount/umount
  2    inode->i_rwsem           rwsem        file data, dir entries
  3    sbi->journal_lock        mutex        journal log buffer + LSN
  4    sbi->alloc_lock          mutex        SBM + mcell + tag dir
  5    ii->ai_extent_seq        seqcount_t   per-inode extent map (*)
  6    sbi->scratch_lock        mutex        shared metadata buffer
  7    folio lock               bit lock     page cache
  8    buffer_head lock         spinlock     block I/O state

(*) LOCKDEP does not track seqcount — writer mutual exclusion
    provided by alloc_lock (level 4)
```

Key changes from draft:
- `tagdir_lock` merged into `alloc_lock` (Btrfs Reviewer: zero concurrency benefit)
- Seqcount writer exclusion explicit under `alloc_lock` (Concurrency Engineer P0)
- Journal handle model: `journal_start`/`journal_stop` (Btrfs Reviewer + Concurrency Engineer)
- Truncate: `filemap_write_and_wait` before extent modification
- Container struct with `rcu_head` for safe extent array replacement
- Rules R7 (`page_mkwrite`) and R8 (`launder_folio`) constraints

Concurrency Engineer's verdict: *"Go build the filesystem."*

---

*Document: `docs/40_design/linux_phase2_locking.md` (DP-2.L approved)*
*Reviews: Concurrency Engineer (3 adversarial iterations), Btrfs Reviewer (2 conditions)*
