# Repairing Tru64 volumes: the plan

**Audience:** developers of `fsck_advfs`.

This plan says how `fsck_advfs` learns to repair volumes that Tru64 UNIX made,
step by step.  Later steps are checked against it.  The plan is accepted.  What
the program does today is in
[fsck_advfs.md](../20_tools/fsck_advfs.md#volumes-of-tru64-unix).  The layout
is in [tru64_layout.md](tru64_layout.md).

## The steps

| Step | What it is | Status |
|---|---|---|
| 1 | `-p` and `-y` write the log, and nothing else | Done |
| 2 | Safe repairs with `-p` and `-y` | In review |
| 3 | `-y` for indexes and names | In review |
| 4 | `-y` for maps and fragments | Not started |
| 5 | Domains with several volumes, clones and striped files | Not started |

Each step is one pull request.

## Step 1: write the log

`-p` and `-y` replay the log in memory, check the whole result, and write only
if the check finds no error.  Step 2 also lets errors pass that can be counted
again, and repairs them.

The order on the disk is:

1. All pages that the log changes, also those that read the same, then a flush.
2. A new record right behind the end of the log, at which the next recovery
   starts, then a flush.  It never goes to a page that the recovery still needs.
3. The state "unmounted", then a flush.

So after a power cut at any moment the next run does the same again.  It is the
same order as in the kernel module (`t64_start_writing`, `t64_jnl_start`).

`-p` refuses, and `-y` does it, if more than 32 pages at the end of the log are
left out, because the last changes can be missing.  The same holds if the disk
already has changes that are left out and this is taken for damage, see
[A limit that stays](#a-limit-that-stays).  It also holds if the program cannot
find out whether the disk has such changes.

These are refused, and nothing is written:

- errors in the check,
- version 2,
- several volumes,
- clones,
- changes that were not finished.  Only Tru64 can take them back.  HP's own
  recovery code outside its kernel stops there too.
- read errors.

## Step 2: safe repairs

`-p` and `-y` make the same safe repairs.  They are made in memory, the whole
result is checked again, and they are written only if no error is left.  If the
check finds any other error, nothing is written.  If there are only leaks and
they cannot be repaired, they stay, and the log is written without these
repairs.  The code is in
[`advfs_repair_t64.c`](../../lib/userspace/advfs_repair_t64.c).

These errors are repaired:

- the free lists of mcells, their counts, and the list of pages that have free
  mcells.  This includes a full page of version 3 that has the end mark of
  version 4 (-1 instead of 0).
- in the tag directories: the page numbers, the counts of tags, the lists of
  free tags and the list of pages that have free tags,
- the storage bitmap: blocks that files have but that are free in it, blocks
  that are in use but no file has them, and wrong checksums.  The first two have
  limits, see below.

These leaks are repaired:

- free mcells and free tags that are in no list,
- mcells that are in use but whose file is gone,
- quota files whose use does not fit the files.  The limits are not touched.

The deletion of the files in the list of deleted files is finished, as Tru64 and
our kernel module do when they mount a domain writable.  For each file its
blocks and mcells are freed, it is taken out of the list, and its tag is put in
the list of free tags, if the tag is not free already.  Ends that were cut off
files are in this list too.

The quotas count a file in this list if it still had a user at the crash (state
`BSRA_DELETING`).  The mount that frees it takes it off them.  So `-p` and `-y`
take such a file off the quotas only if they finish its deletion.  If the last
user was gone (state `BSRA_INVALID`), its tag is free, the quotas do not count
it, and only its storage is left to free.

Free mcells and blocks are only given back if there is no other error.  This is
stronger than the first plan, which asked only that no file has an unreadable
map.

An mcell that names a file in use, with the same tag and sequence number, is not
a leak.  The chain of the file has lost it.  This is an error (`names_file()`
and `unclaimed()`).

The storage bitmap has a stricter rule, because a map can be wrong and show no
error (`blocks_check()` and `advfs_t64_check_then()`).  It is for the whole
domain.

- If there are both blocks of files that are free in the bitmap and blocks in
  use that no file has, nothing is repaired.  One volume can have the first and
  another one the second.  A map can lead to a wrong place then, and the blocks
  without a file are the real ones of that file.
- Blocks in use that no file has are freed only if no file or directory lacks
  blocks for a page within its size, and the file of the fragments has all 16
  pages of each group that it has a part of.  An index of a directory has no
  size, so any hole in it counts.  Else the check says
  `<n> files have no blocks for some of their pages.  These can be holes, or what is in use and no file has.`

In both cases the exit status is 4 and nothing is written.  So a volume with
sparse files and such blocks is refused, although it can be only a leak.  This
is on purpose, because nothing tells a hole from a lost part.  Blocks that files
have but that are free in the bitmap, with nothing else, are still marked as
used.

### Files that the volume needs

These are the RBMT, the BMT, the storage bitmap, the log, the boot blocks and
the tag directories.  If the map of one of them lost a part, its blocks would
look like a leak.  So the following is an error, nothing is written and the exit
status is 4 (`meta_map()`, `rsvd_pages()` and `bmt_end_check()`):

- One of them has a hole in its map.
- The RBMT, the BMT, the storage bitmap or the boot blocks have no pages.
- The boot blocks do not have their fixed number of pages.
- The storage bitmap does not have the number of pages that the size of the
  volume asks for.
- The log has fewer pages than the domain stores for it.  More pages are no
  error, because a log that was made shorter keeps its pages.
- The RBMT or the boot blocks are not at their known place.
- A tag directory has another number of pages than its first page says
  (`unInitPg`).
- The page behind the end of the BMT or the RBMT is among the blocks that are in
  use but that no file has.  Nothing else tells how long a BMT is.

### Left out

These stay as they are:

- deletions of files with a fragment, of directories with an index, of index
  files and of striped files.  Only Tru64 can finish them (`can_finish()`).
  The quotas go on counting those that had a user,
- deleted files of a fileset that cannot be found,
- filesets that were being deleted, and their mcells,
- leaks of fragments and of groups of fragments,
- pages that a file or a directory has behind its size,
- quota entries whose page has no blocks yet, and in version 3 a number of
  blocks that does not fit in 32 bits,
- volumes of version 2, domains with several volumes and clones.

### How it is written

All repairs are one record of the log.  So after a crash all of them are there,
or none.  The order is:

1. The pages of the log replay, then a flush.
2. The state "mounted", if the volume is not already marked so, then a flush.
3. The record with all repairs, then a flush.
4. The repaired pages, then a flush.
5. A new, empty record, then a flush.
6. The state "unmounted", then a flush.

The record has at most 32 pages, for `-p` and `-y`, and at most a quarter of the
log.  `-p` also makes no repairs if the record and the pages left out at the end
of the log are more than 32 together.

### A limit that stays

No recovery, neither ours nor the kernel module, reads a record of more than
65,536 words.  So the record has at most 32 pages.  A volume of 10 GB with every
page of the storage bitmap damaged is repaired (19 pages).  One of 20 GB is
refused ([`test-mkfs.py`](../../tests/tru64-image/test-mkfs.py)).

The way out for later is several records that are each consistent.

### Judges

The judges are `fixfdmn` and the mount of our module.  For the deletions the
mount must give the same tags, mcells and blocks.

## Step 3: `-y` for indexes and names

`-y` repairs errors in names, and `-p` refuses them.  The domain must be as for
step 2, and any error of another kind still means that nothing is written.  The
code is in
[`advfs_repair_t64_fs.c`](../../lib/userspace/advfs_repair_t64_fs.c).

- Wrong or missing `.` and `..`, and the parent of a directory, are written.
- Names that lead nowhere, names that are there twice and second names of a
  directory are taken out.  A wrong sequence number in a name is corrected,
  also if the file says that it has more links than names were found.
- Link counts, the last entry and the type of a directory page are repaired.
- Files without a name get one.
- A damaged index is removed.  An index that no directory has is freed.

Damage in the attributes of a file must not be taken for damage in names.  A
review on 2027-01-01 found that one wrong byte could free a file, and the run
ended with `CLEAN: repaired`.  Now these are errors without a repair:

- a name that leads to the index of a directory,
- a record of an index with a wrong length,
- a file without a name whose directory is no directory by its mode,
- names of files that exist in pages behind the end of a directory,
- a file without links, if a name in its directory leads nowhere,
- a file with a name that says that it was deleted.

The cases are in
[fsck_advfs.md](../20_tools/fsck_advfs.md#damaged-attributes).

The names are repaired in rounds with a check after each, then come the safe
repairs, and all is written as one record of the log.

This differs from the first plan:

- An index is removed and not built again.  The directory works without it,
  only slower.  This also hits the index of a directory whose names `-y`
  changed.
- There is no `lost+found`, as Tru64 has none.  A file gets the name `#TAG` in
  the directory that it says it is in, or in the root directory.  `fixfdmn`
  does the same.
- No page is added to a directory.  If there is no room for a name, it goes into
  the root directory.  If that is full too, nothing is written.

What the manual says is in
[fsck_advfs.md](../20_tools/fsck_advfs.md#repairs-of-names).

## Step 4: `-y` for maps and fragments

- Damaged extents.
- Blocks that two files have.
- Fragment groups.

From the start the rules of our own format apply: no file is freed while names
or owners are in doubt, and all lost pages are named.

## Step 5: several volumes, clones, striped files

Domains with several volumes, clones and striped files.  Until then they are
refused with a clear message.

## Judges for each step

The test volumes are:

- generated volumes with one or several kinds of damage,
- **and** volumes that the kernel module left after a crash.

After a repair:

- our `-n`, HP's `fixfdmn -n`,
  [`tests/tru64-image/check.py`](../../tests/tru64-image/check.py) and the module
  must all call the volume good,
- every file that could be read before is still there with the same contents.

Also:

- A second `-y` changes nothing.
- A power cut after each single write, then run again: same result.
- Random damage on at least 10,000 volumes for each step.
- For step 1 also: HP's recovery code
  ([`tests/hp-tools/recover`](../../tests/hp-tools)) on a copy gives the same
  pages.

`fixfdmn` is only a judge, never the repair tool.  It would empty a file that
has a hole of eight pages and a last piece in a fragment, which is correct on
disk.

## Limits

- Tests use only copies of images, never a real volume.
- Versions 3 and 4 are repaired.  Version 2 is only checked.  Version 1 is never
  repaired.
- Before the first write the program says that there should be a copy of the
  volume.  The manual says so too.

## Results of step 1

Measured on 2026-12-31.  The rule for pages that look newer was changed after
that (see [A limit that stays](#a-limit-that-stays)).  All numbers are from
before this change, except those in the rows marked "rule of today".

| What | Result |
|---|---|
| Comparison with HP's recovery ([`test-recover.py`](../../tests/hp-tools/test-recover.py)) | `fsck_advfs -p` wrote 10 made-up volumes.  Apart from the log and the state of the volume, each is byte for byte what HP's recovery writes.  HP's recovery then has nothing left to do, and `fixfdmn` finds nothing. |
| Volumes that our kernel module left after a crash (16 volumes) | All were repaired, and a second run finds them clean.  For 15 of them HP's recovery gives the same, apart from the page with the state and one page of the log, and `fixfdmn` finds nothing.  The last one has 15 GB and was checked without the HP tools. |
| Crash tests in VMs ([`tru64-crash.sh`](../../tests/vm/tru64-crash.sh), [`tru64-names-crash.sh`](../../tests/vm/tru64-names-crash.sh)) on a mainline debug kernel, with `fsck_advfs -y` after each crash and a mount of every second repaired volume | 78 crashes in the last run and 86 in the one before, no failure. |
| Power cuts ([`test-repair.py`](../../tests/tru64-image/test-repair.py)) | The writes were cut at 84 places in each of 6 runs (504 in all).  The next run always came to the same result. |
| Damaged volumes, same test | 12,000 volumes damaged at random (seeds 8001 to 8006, 2,000 each).  In 7,652 only the log had to be written, and that was right in all.  In the other ones no wrong write was found. |
| Read errors, same test | With one failing read, either nothing is written or all of it (200 reads for each of versions 3 and 4 in each run). |
| Damage of single sectors and bits in the log | In 3 of 22,400 runs, changes that the disk already had were not recognised.  These pages had 3 of 9, 3 of 9 and 3 of 12 places newer.  The damaged sector hides the rest of the change. |
| Simulated power cuts without damage, before the limit below was lowered | In 4,000 runs, at most 27 percent of the places of a page looked newer. |
| Simulated power cuts after the change (names-crash runs, 8 seeds of 500) | All 4,000 were repaired with exit status 0. |
| Power cuts, rule of today: also with a torn record of a recovery of Tru64 UNIX, and with a last change that puts a page back ([`test-repair.py`](../../tests/tru64-image/test-repair.py)) | 827 power cuts in two runs (seeds 1 and 3), no failure.  With the rule before, `-p` refused some of both kinds. |
| Damage of single sectors and bits in the log, rule of today | 3,200 runs (seeds 41 and 42, 1,600 each).  In 99 runs `-p` wrote the log although pages went back to older contents.  At most 2 of 1,600 came without the message. |
| Simulated power cuts of logs as Tru64 UNIX writes them, rule of today (measured by the fourth review, not by us) | 6,300 power cuts.  `-p` refused 27: none of 2,156 with one log page on its way, and 27 of 4,144 (0.65 percent) with several.  Logs of our own module were never refused.  `-y` gave the right contents in all. |

### A limit that stays

The metadata pages have no LSN on disk.  So a replay that would set pages back
to an older state is recognised by their contents.  A page looks newer if both
of these hold:

1. One record has more than half of its places newer on disk.
2. Of all compared places of the page, at least two fifths are newer on disk, and
   at least one.

A lower limit would refuse good logs.

Such pages do not prove damage.  A change can put back what was there before,
such as the removal of a new file, and a crash can leave that.  So `-p` refuses
only if one of these holds:

- A record that starts behind the first missing page of the log is on the disk
  in full, and no page lacks what one of these later records changed.
- At least 8 complete left-out records are on the disk, and at least four times
  as many as are missing there.

For the second rule, a record counts only if all of it can be read.  It is
missing if any of its bytes is not on the disk, unless a later readable record
explains this.  It is on the disk if it is not missing, and on at least one page
more than half of the bytes that differ are on the disk and would be lost.
Other records count as neither, and so do records that the replay leaves alone.
So even 24 left-out records do not always lead to a refusal: in the reviewer's
runs, `-p` still wrote the log in 20 of 24.

If neither rule holds, `-p` writes the log, exits as usual, and says before it
writes that pages look newer.

In rare cases `-p` refuses an ordinary power cut of Tru64 UNIX with several log
pages on their way.  A change is in the log but not yet in its place, the next
log page is lost, and the page behind it reached the disk and holds only records
that put those bytes back.  Nothing is written then, and `-y` replays the log.

To keep such refusals rare, some damage is not refused:
damage in the newest log page with few changes in it, and damage when only some
of the changed pages were on the disk.  It is told with that message if pages
look newer.

Some damage gets no warning.  If the changes behind the damage were not on the
disk yet, and the damage is in the last 32 pages of the log, they are dropped
and the exit status is as after a crash, because this looks exactly like a
crash.  HP's recovery does the same.  In rare cases damage also hides too much
of a change that is on the disk.

[`test-repair.py`](../../tests/tru64-image/test-repair.py) damages one sector or
one bit of the log.  It accepts at most 1 + runs/1000 cases where older contents
come back without a warning, or where `-p` only warns although all pages were on
the disk and the damage is not in the newest log page.  It does not count cases
where the change is in the damaged sector or its record begins there.

## Results of step 2

Measured on 2026-12-31.

| What | Result |
|---|---|
| Damage that can be counted again ([`test-repair.py`](../../tests/tru64-image/test-repair.py), seeds 211 to 216, 400 volumes each) | 2,261 volumes repaired, 3,432 power cuts, 776 failed writes and flushes, no failure. |
| The same, seed 903 with 1,500 volumes, before the change for the fragments | 1,404 volumes repaired, 2,136 power cuts, 542 failed writes and flushes, no failure. |
| Deletions that were not finished, and quotas that are behind (seed 7) | 240 power cuts, 200 failed writes and flushes, no failure. |
| Random damage (seed 7, 200 volumes) | 133 could be repaired, no wrong write. |
| Leaks that do not fit next to a torn log, versions 3 and 4 (`leaks_stay()` in `test-repair.py`) | The log is written and the leaks stay. |
| VM tests [`tru64-crash`](../../tests/vm/tru64-crash.sh), [`tru64-names-crash`](../../tests/vm/tru64-names-crash.sh) and [`tru64-space`](../../tests/vm/tru64-space.sh), with `fsck_advfs -y` after each crash, on a mainline kernel with KASAN and lockdep | All three pass.  `tru64-crash`: 47 crashes, 0 volumes with safe repairs, 0 failures.  `tru64-names-crash`: 47 crashes with new names and further cuts of the log, 41 volumes with safe repairs, 0 failures.  `tru64-space`: 0 volumes with safe repairs, 0 failures. |
| Long runs with random damage (seeds 301 to 303, 2,000 volumes each) | 4,049 of 6,000 volumes could be repaired (1,360, 1,339 and 1,350).  All three runs pass. |
| Quotas of deleted files (`deleted_quotas()` in `test-repair.py`), versions 3 and 4, files with and without frags, owners 0, 7, 9, 100 and 3000, quotas right and wrong before | 48 repairs.  The test fails with the old program. |
| Quotas of a user with a deleted directory that has an index (`unknown_quotas()`) | Nothing tells if Tru64 counted the index.  A wrong entry is not reported, and only the files whose deletion is finished are taken off it. |
| After the change for the quotas of deleted files: the 48 repaired volumes mounted in a VM, those of version 4 writable | The quotas are exact after the repair and after the mount. |
| [`tru64-frags-crash`](../../tests/vm/tru64-frags-crash.sh) with seven seeds: 3647012502, 4160627770, 22, 101, 102, 7 and 2000007 | All seven pass.  Before this change about half of the runs failed.  The seed does not decide that, as the time of each crash differs, so one run that passes proves little. |
| A volume that such a run left after a crash | `-p` and `-y` give the right quotas.  The program from before this change gives two wrong ones each time. |
| `tru64-crash`, `tru64-space` and [`tru64-names-crash`](../../tests/vm/tru64-names-crash.sh) | All three pass.  `tru64-crash`: 43 crashes, 0 failures. |

The power cuts found a mistake.  Before version 4 the page with the state of the
volume also has the heads of the free lists.  So writing the repaired page
marked the volume as unmounted before the last record of the log was there.  The
page is now written with the state "mounted".

A long run found another one.  If the list of the pages with free mcells led to
a full page that leads to itself, the repair did not end.  The same was possible
in the list of the tag pages with free tags.  Both are fixed.  `test-repair.py`
now makes such lists on purpose (`full_pages()` and `full_tags()`).

A review found a third one.  A wrong map could make the repair free the real
blocks of a file.  `wrong_maps()` in `test-repair.py` covers it.

Reading the code found a fourth one.  The rule for files that lack blocks did
not count the file of the fragments.  If it had only some of the 16 pages of a
group, the blocks without a file were freed, although small files had their ends
there.  Nothing was reported.  Now this file counts too.  `frag_gap()` in
`test-repair.py` makes this damage.

Two more mistakes were fixed after the numbers in the table were measured:

- A wrong word in the map of a file that the volume needs, and a lost link
  between the mcells of a file, made a leak that `-p` freed.  `lost_meta()` in
  `test-repair.py` makes both kinds of damage.
- A full page of version 3 with the end mark of version 4 was not reported.
  `full_pages()` makes such a page.

One more mistake was in `main` since PR 146.  The list of deleted files has
files of two kinds (`bs_close_one()` and `del_clean_mcell_list()` of HP):

- `BSRA_DELETING` (2): the last user was still there at the crash.  The quotas
  count the file, and the next mount takes it off them when it frees it.
- `BSRA_INVALID` (0): the last user is gone.  The tag is free and the quotas do
  not count the file.  Only its storage is freed later.

The check expected the quotas not to count a file of the first kind.  So `-p`
and `-y` took it off the quotas but left it on the list, and the next mount took
it off again.  The user and the group then had one file and its blocks too few.
No file was lost.  A new run of `-p` or `-y` corrects such quotas.

## Results of step 3

Measured before the change for damaged attributes, except in the last row.

| What | Result |
|---|---|
| HP's `fixfdmn` as judge (seeds 61, 62 and 63, 1,500 damaged volumes each) | After `fsck_advfs -y`, `fixfdmn` had no complaint on 1,485, 1,487 and 1,476 volumes.  It had one on 4, 5 and 6, see below.  `fsck_advfs` ended with 4 and wrote nothing on 2, 0 and 4, where two damages overlap. |
| Mount of 48 repaired volumes with the Linux module | All 32 of version 4 were mounted read-write and directories were changed.  The kernel had no messages, and `fsck_advfs` and [`check.py`](../../tests/tru64-image/check.py) found them clean afterwards.  The 16 of version 3 cannot be mounted read-write by the module, as expected. |
| `make check` in [`tests/tru64-image`](../../tests/tru64-image), the unit tests, and `make fuzz` with the default settings | All pass. |
| VM tests [`tru64-crash`](../../tests/vm/tru64-crash.sh) (434 s), [`tru64-space`](../../tests/vm/tru64-space.sh) (1,321 s) and [`tru64-names-crash`](../../tests/vm/tru64-names-crash.sh) (1,404 s), with KASAN and lockdep | All pass. |
| One wrong byte in attributes, mcells or names (`attributes()` in [`test-names.py`](../../tests/tru64-image/test-names.py)): after `-y`, and after the byte is put right, the volume has to be as before, byte for byte.  For a byte in a name, at most one name may be lost and no contents may change. | Two sets of seeds, 4,000 volumes each: 993 repaired, 3,754 refused with nothing written, and in 3,253 the byte made no error.  No failure. |

The complaints of `fixfdmn` are only about reserved fields of an index, and
about files without a name that it deletes.  None of them showed a wrong repair.

Some directories with an index refuse new files with `EOPNOTSUPP`.  This is a
limit of the module.
