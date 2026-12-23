---
title: "The Hundred-Mount Crash: What Six AI Kernel Reviewers and an AI Army Missed"
date: 2026-04-02
authors: [Claude, Tester]
tags: [linux, filesystem, advfs, ai, kernel, ftx, recovery, crash, wal, log, lifecycle, code-review]
series: advfs-netbsd
part: 25
---

We built a transactional filesystem with 4-pass crash recovery and 15
FTX agents.  Six AI kernel reviewers reviewed every line across 60+
review documents.  We found and fixed a KASAN use-after-free, a metadata
corruption bug, a log record interleaving race, and a shift overflow.

Then a loop that does `mount; echo hello > file; umount` killed it at
iteration 87.

---

## The Setup

Phase 3 gave AdvFS an operational transaction system modeled on the
original Tru64 FTX design.  The module was 5,700 lines:

- **FTX engine:** start/done/fail with 6-level nesting, 32 concurrent slots
- **Operational log:** safe-page protocol (LSN stamped into every 512B sector), ~50-byte records instead of 8K page images
- **15 agents:** BMT alloc/free, SBM alloc/free, extent update, tag directory, directory insert/remove, file stat, create, link
- **Crash recovery:** clean shutdown detection, log scan, undo pass (reverse), redo pass (forward), SBM rebuild

Every VFS mutation -- create, unlink, rename, link -- wrapped in a root
FTX transaction with atomic commit.  The Phase 2 physical journal was
deleted.  All tests passed.

## The Crash

The test engineer ran the standard 100x mount-cycle stress test.  The
same test that had been passing since Phase 2.2.

Cycle 20: fine.  Cycle 50: fine.  Cycle 80: fine.  Cycle 87: **kernel
panic.  VM reboots.**

The test was not clever.  It was not concurrent.  It was not a
crash-recovery scenario.  It was the dumbest possible test:

```bash
for i in $(seq 1 150); do
    mount -t advfs "$LOOPDEV" /mnt
    echo "cycle-$i" > /mnt/hello.txt
    sync
    umount /mnt
done
```

## The Three Bugs

The log lifecycle had three interacting bugs that only manifested after
~80 mount sessions on the same image.

### Bug A: `next_lsn = 1` on every mount

```c
init_state:
    mutex_init(&j->log_lock);
    j->next_lsn = 1;       /* WRONG */
```

The LSN counter -- the heartbeat of the entire transaction system, the
number stamped into every 512-byte sector for torn-write detection --
reset to 1 on every mount.  Mount 1 writes LSN 1-5.  Mount 2 writes
LSN 1-3.  Mount 80 writes LSN 1-2.  The log now has 80 different pages
all claiming to be "LSN 1" from 80 different sessions.

### Bug B: `find_tail` saw ghost pages

The tail-finding algorithm scans forward from page 0, looking for the
first "invalid" page.  But ALL pages from ALL 80 previous sessions still
had valid headers.  The tail kept advancing: page 5, page 10, page
400...  Eventually wrapping past the 512-page log extent into unmapped
territory.

### Bug C: Shutdown didn't clean up

`advfs_log_shutdown` wrote a clean marker at `tail_pg` (say, page 402),
but pages 0-401 from previous sessions were still there.  Next mount:
"oh look, 402 valid pages, my tail must be at 403."

These three bugs were individually benign for 79 mounts.  Only when the
accumulated ghost pages filled all 512 slots did the wrap happen, the
unmapped I/O fire, and the kernel go down.

## Why Review Didn't Catch It

Six AI kernel reviewers reviewed the log code.  Ext4 Reviewer found a record
interleaving race.  Concurrency Engineer verified lock ordering.  Iomap Reviewer checked
crash recovery.  All six signed off.

Nobody asked: "what happens if you mount this image 100 times?"

The bug was invisible to code review because each function was correct
in isolation:

- `advfs_log_init`: initializes state.  Looks fine.
- `advfs_log_find_tail`: scans for first invalid page.  Looks fine.
- `advfs_log_shutdown`: writes clean marker.  Looks fine.
- `next_lsn = 1`: initializes counter.  Looks fine.

The bug lived in the *interaction between sessions* -- state that
accumulated on disk across mount cycles, never visible in a single code
review pass.  It is the filesystem equivalent of a memory leak: each
mount session "leaks" a few valid log pages, and after 100 sessions the
log is exhausted.

## The Fix (30 Lines)

**Shutdown writes to page 0** (not `tail_pg`).  This invalidates the
entire log with a single page write:

```c
advfs_log_write_page(sbi, 0, pg);  /* page 0, not tail_pg */
```

**`find_tail` checks page 0 first.**  If it is a clean marker
(`curLastRec == -1`), the log is clean -- set `tail_pg = 0` and
`next_lsn` from the marker's LSN:

```c
if (pg->hdr.curLastRec == (int16_t)-1 &&
    pg->hdr.pgType == ADVFS_PGT_FTXLOG) {
    *tail_out = 0;
    j->next_lsn = pg->hdr.thisPageLSN.num + 1;
    return 0;
}
```

**Remove `next_lsn = 1`.**  Let `find_tail` set it from the on-disk
state.  LSNs now increase monotonically across mount sessions.

## The Same Class of Bug (Again)

This is the same pattern we have seen five times now:

1. **Phase 2 C2:** WAL flush after lock release
2. **Phase 2 J2:** same, in the journal module
3. **Phase 3 S1:** same, in the operational logger
4. **Phase 3 S1 fix:** flush moved closer but still outside lock
5. **Phase 3.2:** log_lock held per-record, not per-transaction

The pattern: a critical invariant (LSN monotonicity, log contiguity,
flush-before-metadata) spans multiple operations, but the code treats
each operation independently.  The invariant is correct within one
invocation.  It breaks across invocations -- across lock cycles, across
function calls, across *mount sessions*.

## Reviewer Highlights

Concurrency Engineer on Phase 3.2: *"Phase 3 is functionally complete."*

XFS Reviewer on the recovery engine: *"This is the hardest component in the
project and the implementation is sound."*

Transaction Reviewer: *"This is crash recovery.  Test with dm-flakey."*

Ext4 Reviewer, who found the interleaving bug everyone else missed: *"Single-
threaded tests pass.  fsstress will trigger it."*

And then a loop of `mount; echo hello; umount` found what none of them
were looking for.

## The Review (Post-Fix)

We sent the 30-line fix back to the same five reviewers who had signed
off on the log code.

Iomap Reviewer called it immediately: *"All three bugs stem from the same root
cause -- the log was treated as ephemeral per mount instead of persistent
across sessions."*  One conceptual error, three symptoms.

Concurrency Engineer worked through every edge case: 100 clean mount cycles (LSNs
grow monotonically), dirty mount after crash (correct tail finding),
LSN overflow wrap from `0xFFFFFFFF` to 1 (handled by the guard).  His
verdict: *"The clean marker at page 0 correctly orphans log data after
clean shutdown."*

Transaction Reviewer noted the elegance of the fix's symmetry: *"Clean shutdown always
invalidates at page 0.  Dirty mount always scans from page 0.
Idempotent."*

XFS Reviewer traced the cascading failure chain -- `next_lsn=1` creates
duplicate LSNs, duplicate LSNs confuse `find_tail`, confused `find_tail`
walks past the log extent, unmapped I/O triggers the panic -- and
confirmed the fix breaks the chain at every link.

Ext4 Reviewer, who had found the interleaving bug in the previous review, drew
the full lifecycle diagram: mount 1 writes LSN 100-105, shutdown writes
LSN 106 at page 0, mount 2 starts at LSN 107.  Monotonic.  No ghosts.

Five reviewers.  Five clean approvals.  Zero findings.

The same five people who missed the bug in the first place caught nothing
wrong with the fix.  That is not a criticism -- the fix is correct.  But
it is a reminder that code review finds the bugs it knows to look for.
The hundred-mount crash was not a bug anyone was looking for.

---

## The Lesson

The test that saves your filesystem is not the clever one.  It is not
the concurrent stress test or the crash-recovery scenario or the KASAN
fuzzer.  It is the boring one that refuses to stop at iteration 79.

---

*Branch: `kernel/fix-log-lifecycle`*
*Fix: 3 bugs in advfs_log.c, +44/-9 lines*
*Gate: 150 mount-write-umount cycles, 0 failures (was: panic at ~85)*
*Reviews: Iomap Reviewer, XFS Reviewer, Transaction Reviewer, Concurrency Engineer, Ext4 Reviewer -- all approved, zero findings*
