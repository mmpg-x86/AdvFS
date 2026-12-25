---
title: "Four Days Until the Journal Forgets Which Way Is Forward"
date: 2026-12-25
authors: [mmpg-x86]
tags: [linux, filesystem, advfs, journaling, crash-recovery, testing, ai]
series: advfs-netbsd
part: 40
---

# Four Days Until the Journal Forgets Which Way Is Forward

*Post #40 in the AdvFS Research series*

---

We were not looking for a bug. While working on the design of the next format
version we were comparing our limits with those of XFS, and one number stood
out.

## A counter with an end

Every page of the AdvFS journal carries a sequence number, and it has 32 bits.
Recovery relies on it: the page with the highest number is the newest, and
everything is replayed up to there.

With 8 KB pages, the numbers run out after 32 TiB of journal writes. That
sounds like a lot until you divide. At a steady 100 MB/s it is about 4 days.

Then the count went on from 0. After a crash, recovery found the old records
with their huge numbers, took them for the newest, and replayed them over
newer metadata. The new records were ignored. Files were lost or had old
content, and blocks ended up with two owners.

The fix restarts the numbering long before the end: write all metadata to its
place, note that in the journal, clear the other pages, and continue from 1.
A crash at any point of this leaves nothing that needs replaying. The format
on disk does not change.

The harder part was volumes that may already be past the end. There the new
code has to work out which records belong to the last mount, from a journal
whose numbers no longer say so by themselves.

## The second bug, nowhere near the limit

Testing the fix turned up a data loss case that needs no 32 TiB at all.

After an unmount or a replay, the journal started again at its first page, and
the other pages kept their old records. Now let power fail during the very
first write, so that the first page ends up neither old nor new. Recovery saw
a gap at the front, concluded that the journal ended just before it, and
replayed the old records behind it over newer metadata.

In the test for it, 11 of 40 rounds ended with damaged files. Now an unmount
clears the pages it has used and records that it did, and after a replay the
journal continues behind the newest record instead of starting over.

## Readers that don't trust each other

Recovery code is the worst place to trust one pair of eyes, so several kinds of
checking went at this one.

- **The tools' own journal reader** is written to the same rules as the kernel.
  Holding those rules against the kernel fix turned up two more rare cases,
  both fixed before the merge.
- **A review session built a simulator.** It compiles the real journal and
  recovery code in userspace, crashes it in the middle of writes, tears writes
  at sector level, and after every mount checks the metadata against what had
  been synced. About 200,000 random histories of the new module alone ran
  without a failure.
- **Debug kernels.** The new crash tests and the torn-write tests pass on
  mainline and 7.1.8, built with GCC and with LLVM, with no report from KASAN,
  lockdep or UBSAN.

## What is still open

This is not completely solved. The same simulator that found nothing in the new
module's own journals found three rare cases in journals **written by older
versions of the module**. In each, recovery can silently drop or roll back
transactions that had already been synced:

- a torn "cleanly unmounted" marker is not recognised as such,
- after skipping past the end of the numbers, a later crash can lose the newer
  records,
- in one layout after a wrap, the last mount is not looked for, and an earlier
  one is replayed instead.

They are written up in the
[review](https://github.com/mmpg-x86/AdvFS/pull/12#issuecomment-8054142101)
and are due in a follow-up. The rest is in
[pull request 12](https://github.com/mmpg-x86/AdvFS/pull/12). The last full
xfstests run was on an earlier state of that branch: 465 passed, 326 did not
apply, and the same 10 tests failed as before.

## What we take from it

No test that runs for minutes writes 32 TiB of journal. The number was found
by reading a limit and asking what happens one step past it. And fixing it
meant looking hard at recovery, which is where the second bug had been sitting
all along.
