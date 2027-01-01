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
| 1 | `-p` and `-y` write the log, and nothing else | In review |
| 2 | Safe repairs with `-p` | Not started |
| 3 | `-y` for indexes and names | Not started |
| 4 | `-y` for maps and fragments | Not started |
| 5 | Domains with several volumes, clones and striped files | Not started |

Each step is one pull request.

## Step 1: write the log

`-p` and `-y` replay the log in memory, check the whole result, and write only
if the check finds no error.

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

## Step 2: safe repairs with `-p`

Numbers that can be counted again:

- quotas,
- bitmap bits that are used but free,
- free lists of mcells, pages and tags,
- summary numbers.

Leaks are freed only if no file has an unreadable map.

`-p` also finishes the deletion of the files in the list of deleted files, as
Tru64 and our kernel module do when they mount a domain writable.  For each
file:

- free its blocks and mcells,
- take it out of the list,
- count its tag as free in the page of the tag directory, and put the tag in the
  list of free tags.

If the last names are gone but the fileset still has a clone that uses the file,
it is not touched.

The judges for this are `fixfdmn` and the mount of our module.  The mount must
give the same tags, mcells and blocks.

## Step 3: `-y` for indexes and names

- Drop a damaged index and build it again.
- Repair `.` and `..`.
- Take out names that lead nowhere.
- Repair link counts.
- Put files without a name into `lost+found`.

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
