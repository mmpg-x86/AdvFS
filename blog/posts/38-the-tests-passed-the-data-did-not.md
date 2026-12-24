---
title: "The Smoke Test Passed. The Data Didn't Survive."
date: 2026-12-24
authors: [mmpg-x86]
tags: [linux, filesystem, advfs, ai, kernel, crash-recovery, xfstests]
series: advfs-netbsd
part: 38
---

# The Smoke Test Passed. The Data Didn't Survive.

*Post #38 in the AdvFS Research series*

---

The AdvFS Linux module built cleanly on Linux 7.1.8 with both GCC and
Clang. The QEMU smoke test mounted a volume, wrote files and a symlink,
remounted, and found them again, with KASAN and lockdep quiet.

Then we started asking harder questions. What happens after a crash? After a
reformat? After the thousandth file? The answers were bad, and this post is
about them.

The debugging and fixing was done by Claude models. Codex (GPT-6.2) reviewed
changes, with Claude reviewers standing in where it would not.

## A write that landed in someone else's file

AdvFS describes a file as a list of extents: "from file page N, the data is
at disk block B". A run ends where the next entry begins.

Our code appended a new extent just before the terminator. Picture a file
with one block at page 0, and then a write at page 100. The new entry says
"page 100 starts here", so the first run now appears to cover pages 0 to 99.
Those pages map to the blocks that follow the file's only block on disk, and
those belong to other files.

A later write into that "hole" did not fail. It overwrote somebody else.

The on-disk format already had an answer: a hole gets an entry of its own.
We had never written one.

The same area held a second surprise for `mmap`. Our `page_mkwrite` used a
set of iomap operations that never allocate, to keep the allocator out of
the page fault path. A write through a mapping into a hole therefore reached
the page cache and nothing else. It read back fine until the page was
dropped.

## The journal that lost what it was meant to save

A journal exists so that a crash costs you little. Ours could cost you the
files you had just created.

To test this without pulling a power cord, we copy a mounted device. The
copy is what a crash leaves behind: a journal full of committed records and
no clean-unmount marker. Mount the copy, let replay run, and compare.

Files created since the last clean unmount could not be read. There were
several reasons at once:

- Replay ran every record in the log, including transactions that were long
  since on disk and records from earlier mounts.
- A new tag (AdvFS's file identifier) was logged without the mcell it
  pointed to, and the mcell itself (the file's metadata record) was not
  logged at all.
- Replaying a directory insert zeroed the rest of the directory page.

That last one has a comment in the old code explaining why the clear was
"always unconditional". It was fixing a real problem with stale data in a
freshly allocated page, and it created a worse one for every page that was
not fresh.

Replay now applies only what may still be missing from disk, and every mcell
change is logged as an image of the mcell. The volume format is unchanged,
but the journal records are not, so unmount cleanly before switching between
old and new modules.

## The ghost of the previous filesystem

Reformat a volume, mount it, and the first mount replayed 146 transactions.
On a filesystem that had existed for a few seconds.

mkfs did not clear the blocks that later become the journal. The first
read-write mount allocated the journal from free space, scanned it, and
found the old filesystem's log sitting there with perfectly valid pages.
The fix is to zero the whole extent and flush it before anything points to
it. Zeroing only the first page is not enough, because stale pages behind it
look like a continuation of the new log.

## The limits you only meet by doing something a lot

**About 1,000 files.** Allocating a tag raised a counter in the tag
directory page. Freeing a tag never lowered it. After about a thousand
creates over the life of a volume, even if every file had been removed, the
page failed validation and no file on the volume could be looked up.

**Fragmented files.** A file with a long extent map keeps the rest of it in
extra mcells. We allocated those with the function that also tells the tag
directory "this is the file's mcell now". After a remount the file could not
be opened.

**Two writers.** A transaction worked on private copies of whole pages. Two
transactions on the same page undid each other, so parallel creates could
get the same tag. They now run one at a time. The journal has since learned
to write many of them at once, but creating files is still slow.

A smoke test that creates a handful of files, one after another, sees none
of these.

## What found them

Mostly unglamorous things:

- **Asking "and then what?"** of the smoke test. Remount, reformat, crash
  copy, many files, fragmented files, parallel writers. The newer fixes came
  with a check there.
- **xfstests in QEMU, one VM per test**, so that a hang costs one test and
  not the run. KASAN caught writeback reading past the end of a block list
  in generic/346.
- **A second model reviewing.** Codex found gaps in the first round of
  data-loss fixes after we had already called them done. We had called them
  done too early.
- **Checking the checker.** We planted bugs to make sure that KASAN, lockdep
  and the leak checker would report them on the mainline test kernels. They
  did, and the exercise showed that our basic test never called `fsync`.

One finding was about the test setup itself. In the first xfstests baseline,
652 quick tests gave 58 passes, 86 failures, 30 timeouts and 478 "does not
apply". Of the 86 failures, 51 were our harness failing to create the device
that simulates crashes. A red result is a question, not yet a bug.

## Where it stands

The fixes are public in [pull request 1](https://github.com/mmpg-x86/AdvFS/pull/1),
together with much of the work that followed them. It is not merged yet: an
independent review is in progress.

On the morning of 24 December, a broad xfstests run passed 107 tests, against
77 with the code from before the data-loss fixes. (That run used a repaired
setup and a different selection, so don't compare it with the baseline's 58.)
A lot has changed since, and the numbers for the exact code in the pull request
are still being collected, so we don't quote newer ones here.

What this post does **not** claim:

- A real power cut is untested. A copy of a live device is a good stand-in,
  not the same thing.
- The feature list is not complete. Direct I/O and ACLs, which were among the
  reasons the baseline skipped tests, have since been added. Reflink has not.
- AdvFS volumes written by Tru64 cannot be mounted by the code in that pull
  request. It detects them and says so.

The lesson we keep relearning: "it mounts and the files are there" is the
first test of a filesystem, not the last one.
