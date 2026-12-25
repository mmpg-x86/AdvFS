---
title: "Creating Files: Same CPU Time as XFS, Twice the Wait"
date: 2026-12-25
authors: [mmpg-x86]
tags: [linux, filesystem, advfs, performance, journaling, xfs, nvme]
series: advfs-netbsd
part: 41
---

# Creating Files: Same CPU Time as XFS, Twice the Wait

*Post #41 in the AdvFS Research series*

---

We measured how fast AdvFS creates empty files, next to XFS. We are a lot
slower, and the reason looks fixable.

This is **one test**. It creates empty files and syncs. It says nothing about
reading, writing data or large files.

## The numbers

Linux 7.4.0 without debug options, a VM with 16 CPUs and 8 GiB of memory,
40 GiB on one data center NVMe drive, default `mkfs` options. 160,000 empty
files, sync included, in files per second, two runs each:

| Processes | AdvFS | XFS |
|---:|---:|---:|
| 1 | 16,068 / 15,561 | 36,667 / 32,871 |
| 2 | 16,796 / 16,060 | 65,750 / 68,290 |
| 4 | 12,771 / 12,127 | 132,169 / 132,484 |
| 8 | 11,302 / 11,240 | 136,028 / 132,454 |
| 16 | 10,523 / 11,119 | 122,433 / 123,970 |

With one process XFS is a bit more than twice as fast. With four or more it is
about ten times as fast, because XFS speeds up and we slow down.

## Where one process spends its time

A separate measurement, one process creating 100,000 files:

| | AdvFS | XFS |
|---|---:|---:|
| Time until `touch` ends | 5.8 s | 2.9 s |
| CPU time in the kernel | 2.9 s | 2.9 s |
| Data written | 6.7 GB | 30 MB |
| Write requests | 8,119 | 927 |
| Cache flushes | 13,057 | 9 |

The CPU cost is the same. The other half of our time goes into waiting for the
drive, and it is easy to see what the drive is busy with: about 220 times as
much data, for files that are empty.

## Why, as far as we know

**The journal is wasteful with space.** In the code today, every record of a
transaction takes a whole 8 KiB page of the journal, and so does the record
that commits it. Commits are already collected in memory and written together,
but what gets written is mostly empty pages. On top of that, storing each new
inode in the background is a transaction of its own.

That this is where the 6.7 GB come from is **likely, not proven**: we have not
measured it separately.

**Only one transaction runs at a time.** A single lock is held from the start
of a transaction to its end. That fits the way we fail to scale with more
processes, but it has not been profiled, so this too is likely rather than
shown.

## What version 5 is meant to do

The plan is a new journal for format version 5: many records in a page instead
of one, many changes collected in memory and merged before they are written,
and 4 KiB blocks, in a layout designed for NVMe.

It is **designed, not built**. We are not going to promise a speed for code
that doesn't exist. The goal is to be in the same class as modern file
systems, not to beat XFS. When the new journal is in, we will run this test
again and publish what it says.

Version 4 volumes keep working as before.
