---
title: "All Green, and Unable to Read a Single Real Disk"
date: 2026-12-24
authors: [mmpg-x86]
tags: [linux, filesystem, advfs, tru64, compatibility, testing, ai]
series: advfs-netbsd
part: 39
---

# All Green, and Unable to Read a Single Real Disk

*Post #39 in the AdvFS Research series*

---

The point of bringing AdvFS back is that people who still have Tru64 disks
can use them. That is the whole project in one sentence.

We had a kernel module that was doing well in xfstests: in one run on a
mainline debug kernel, 11 of the 473 tests that ran failed. We called our
on-disk format "version 4", after the AdvFS format of the same number.

It could not read any disk that Tru64 had written.

## Sixteen times too far

Tru64 counts disk addresses in 512-byte blocks. An AdvFS page is 8 KB, which
is 16 of those blocks. Our code counted whole pages.

So where a Tru64 volume says "block 1,000", it means byte 512,000. We would
have gone to byte 8,192,000.

Nothing in our testing could notice. Our `mkfs` wrote volumes with our
reading of the format, and our module read them back with the same reading.
xfstests formats its own scratch volumes, so hundreds of passing tests all
asked whether we agreed with ourselves. We did. Our old test reports even mentioned "Tru64
reference images". Our own `mkfs` had made them.

"Version 4" had only ever meant *our* version 4.

## Going back to the source

HP published the AdvFS source code under the GPL, so the layout Tru64 used
does not have to be guessed. We wrote a read-only reader from those sources,
and it is now [merged](https://github.com/mmpg-x86/AdvFS/pull/5). It never
writes to a Tru64 volume.

To test it, one Claude session generated images in the Tru64 layout, working
from the original sources and independently of the session writing the
reader. All files in all 30 filesets of those 24 images matched.

That is useful, and it is also the same trap in a politer form. Both sides
were written by people, or here models, reading the same code. If both read
it wrong in the same way, everything matches.

## Images from the real thing

What we needed was a volume written by Tru64 itself. We had none.

Then a research pass through the AdvFS page on Wikipedia turned up a link to
[advfs-fuse](https://github.com/aspann/advfs-fuse), a FUSE driver for AdvFS
by [aspann](https://github.com/aspann). The project includes test volumes
made on Tru64 5.1B, in format versions 3 and 4, together with file checksums
recorded on Tru64. Publishing those is a real gift to anyone working on this
filesystem, and the credit is theirs.

The result with our reader:

- All 6 domains on the images mount, in both versions.
- All 12 file checksums recorded on Tru64 match.

The checksums matter more than the mounting. They are an answer that neither
our code nor our reading of HP's code had any part in producing.

## What this does not show

- The reader is **read-only**.
- When this was first written, it did not replay the Tru64 log, and a domain
  that was not unmounted cleanly needed `norecovery`. See the update below.
- The domains that span two volumes mount, but have no recorded checksums.
  Reading striped files correctly is unproven.
- Indexed directories and property lists have only been tested with images
  our own programs made. A log left behind by a crashed system has not been
  tested on real data at all.
- These are test images. They are not somebody's ten-year-old production
  disk.

## And one the checksums could not catch

A checksum covers what is in a file, not what is said about it. An independent
review, reading HP's sources, found that our reader treated the fraction of a
Tru64 time stamp as microseconds when Tru64 stores nanoseconds. Whole seconds
were right and the rest was wrong. It was fixed before the merge.

## What we take from it

A test suite tells you whether the code does what the test expects. When the
same hands write the format, the tool that creates it and the code that reads
it, every test can pass while the one thing the project exists for does not
work.

For a compatibility project, the first test should have been a disk made by
somebody else.

---

*Update, 25 December:* the reader now
[replays the Tru64 log](https://github.com/mmpg-x86/AdvFS/pull/6) when it
mounts, in memory only, so still nothing is written to the volume. It passed a
run of 2,507 damaged Tru64 images on four debug kernels. It has not been tried
on a log left behind by a crashed Tru64 system.
