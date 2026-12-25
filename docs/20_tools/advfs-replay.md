# advfs-replay: the journal of an AdvFS domain

**Audience:** developers of the port.
**Source:** [`tools/advfs-replay/main.c`](../../tools/advfs-replay/main.c),
[`lib/userspace/advfs_jrnl.c`](../../lib/userspace/advfs_jrnl.c).
For version 5: [`tools/advfs-replay/v5.c`](../../tools/advfs-replay/v5.c),
[`lib/userspace/advfs5_jrnl.c`](../../lib/userspace/advfs5_jrnl.c).

---

## Synopsis

```
advfs-replay [-V volume]... <volume> scan | dump | verify
advfs-replay [-V volume]... <volume> replay [--dry-run] [--to-lsn n]
```

`advfs-replay` shows the journal and replays it.  The replay follows the
rules of the kernel module.  `fsck_advfs -p` replays the journal too, so this
tool is for looking at the journal, or for replaying and nothing else.

Up to the examples, this page is about version 4.  See
[Volumes of version 5](#volumes-of-version-5) for the other one.

## Commands and options

| Command | What it does |
|---------|--------------|
| `scan` | The pages of the log with their LSN, how many pages are damaged, and how many transactions a mount would replay.  It also exits with 1 if the journal has to be replayed and has damaged pages (the last line ends with `, but not with damaged pages`), or if a transaction that has to be replayed is not complete (`log: a transaction is not complete, so it cannot be replayed`).  It marks pages that do not count with `old`, see [which records are of the last mount](#which-records-are-of-the-last-mount). |
| `dump` | All records, by transaction. |
| `verify` | Look for pages that cannot be read, pages that are not those of a journal, pages with a damaged end (trailer), missing pages that are needed, and incomplete transactions that are needed. |
| `replay` | Replay the journal and [empty it](#the-journal-is-emptied).  See also [Deleted files](#deleted-files). |

| Option | Meaning |
|--------|---------|
| `-V volume` | Another volume of the domain.  Comes before the first volume. |
| `--dry-run` | Do the replay in memory.  Print the records and how many blocks would change. |
| `--to-lsn n` | Replay only up to commit record `n`.  The journal is left as it is. |

Only `replay` without `--dry-run` writes, and only if the whole replay worked.
The journal is written after everything else is on the disk, so it is not
marked clean before that.

If the journal needs replay and pages of it are damaged, `replay` writes
nothing and exits with 1.  `--dry-run` still shows what a replay would do, then
says `But a replay writes nothing because of the damaged pages.` and exits with
1.  `fsck_advfs -y` goes on without these pages:

```
1 of 512 pages of the log are damaged: the last changes can be missing.
Nothing is written.  fsck_advfs -y goes on without these pages.
```

If pages are damaged and nothing in the journal can be read, `replay` says
`log: nothing in it can be read` and exits with 1.  `verify` fails too if
nothing in the journal can be read.

`replay`, also with `--dry-run`, exits with 1 if a volume that is given with
`-V` does not say in its superblock that it is in the same domain as volume 1:
`<volume>: not a volume of the same domain, or its superblock is damaged`.
It does the same if fewer volumes are given than the domain has:
`advfs-replay: give all volumes of the domain`.

If the volume is in use, `advfs-replay` says
`The volume is in use: what is reported can be wrong.`

If the journal cannot be read, every command names the pages, as
`[ERR] page <n> cannot be read`, and exits with 1.

`--to-lsn` leaves the volume partly replayed: incomplete transactions are not
undone, and the journal still needs replay.  Use it on a copy.  If no
transaction that has to be replayed ends at `n`, it says
`No transaction that has to be replayed ends at lsn <n>.` and exits with 1.

## The journal is emptied

`replay`, `fsck_advfs -p` and `fsck_advfs -y` empty the journal after they
have written a replay or a repair, also when `-p` writes only the replayed
journal.  This way a later recovery cannot replay the old records over what is
newer.  First page 0 gets the marker of a clean journal, if it has none.  Then
the pages behind it are zeroed, and then the marker is written for the last
time.  `scan` then
says `log: <n> pages without a record, log is clean`.  The marker that is written
last says that all other pages are zero (`ADVFS_LOG_MARK_ZEROED` in
[`include/advfs/ods_log.h`](../../include/advfs/ods_log.h)).  The LSNs go on from
where they were.  If the next one would be `0xE0000000` or more, an emptied
journal starts again with 1.  With [deleted files](#deleted-files) the journal
is emptied in another way.

A run that has nothing to replay or repair writes nothing.  The journal is not
emptied:

- with `--to-lsn`,
- if the map of the journal is damaged,
- by `fsck_advfs`, if errors are left after the repairs and blocks had several
  owners.

`replay` does not check whether a file has blocks of the journal.  If a page of
the log has something other than a journal page or zeros on it, it leaves the
old records, says `The old records are left in the log: it has a page with
other data.` and exits with 0.  `fsck_advfs` checks the owners of the blocks
itself.

If emptying it fails, the replay or the repairs are written.  `advfs-replay`
then says `the journal is replayed, but its old records cannot be cleared` and
exits with 1.  `fsck_advfs` says `the changes are written, but the old records
of the journal cannot be cleared` and exits with 8.

## Deleted files

A file that was deleted while it was in use has link count 0 and no directory
in its attributes.  The Linux module looks for such files only when it replays
the journal.  So if `replay` finds any, it does not mark the journal clean.  It
adds an empty transaction behind the newest record, writes it together with the
replay, and then zeroes all other pages.  The journal stays one to replay.

The transaction gets the next LSN and the next page.  If the next LSN is 0 or
one of the 15 in front of it, the transaction gets LSN 1, and its page moves on
by as many pages as LSNs were left out, around the end of the journal if need
be.  If page 0 would then have LSN 0 in this round, the transaction goes to
page 0.

The journal can still have old records, which could seem to continue the
transaction.  So `replay` first fills some pages: the 224 behind the page of the
transaction, and page 0.  If the transaction goes to page 0 instead of its page,
that page is filled too.  A filled page has no record.  It has the header of a
journal page that is not safe to use, and at the start of each sector the LSN
that the page would have in the round before this one.  So a crash in the middle
of a later write cannot make one page out of two.  Pages that have a record with
this LSN, and pages that do not look like a page of a journal, are left.  So are
pages of zeros, except page 0.  Page 0 is also left if that LSN would be 0.  The
filled pages are written and flushed before the transaction.

After the replay is written, all pages but page 0 and that of the transaction
are zeroed.  If the transaction is not in page 0, page 0 then gets a page
without a record, with the LSN that it has in the round of the transaction.

`replay` prints this in place of `log is clean`:

```
$ advfs-replay o.img replay
64 transactions with 101 records replayed, 0 records undone, 0 failed
1 files were deleted while they were in use: fsck_advfs -p frees them

$ advfs-replay o.img verify
512 pages, 1 with records, 1 transactions to replay
verify: OK
```

With `--dry-run` this is not printed.  With `--to-lsn` the files are not looked
for.

`fsck_advfs -p` does the same if it writes only the replayed journal and
repairs nothing, so that the next mount looks for these files.  Otherwise `-p`
and `-y` mark the journal clean and free the files.  If such a run is
interrupted after the journal is written, or `-y` leaves a damaged directory or
tag, the files stay until a later `-p` or `-y` frees them.

## Where the journal ends

A crash can leave pages of the journal unwritten.  Behind the last checkpoint,
the journal ends in front of the first missing page, and what comes after it is
dropped.  A crash leaves such a gap only near the end.  If the missing page is
more than 256 pages before the newest record, the journal is damaged and cannot
be replayed.  The same is so if the newest records have no end of a transaction
for more than 256 pages.  `scan` and `verify` report this and exit with 1.

Some changes take more than one transaction.  The commit records in the middle
of such a group are marked.  The journal does not end at a marked record, but
at the newest unmarked one before it, so that the group is replayed as a whole
or not at all.  If there is no unmarked one, the journal ends at the newest
marked one without a gap in front of it.  Then blocks can be left in use that
no file has, which `fsck_advfs` reports as leaks.

A commit record can have more words than the tools know.  It is used like any
other, and the further words are ignored.

## Which records are of the last mount

Older kernel modules start every mount in page 0 and leave the records of
earlier mounts in the pages behind.  Each page from page 0 on has the next LSN.
The LSN has 32 bits, and these modules let it wrap around.  So an old record can
have a higher LSN than a new one.

If the journal is not clean, the tools take n, the LSN of page 0.  If page 0 has
no whole record, n is the latest LSN at the start of its sectors.  Sectors with
0 there do not count.  This n is used only if page 0 has the type of a journal
page, its LSNs are close to each other, and the LSN of some record is close to
n.  Close means within 131072.

The tools then look at the records with an LSN close to n.  Let N be the number
of pages of the journal.  A record in page p with LSN n + a fits if a - p is a
multiple of N.  The journal has wrapped LSNs if it has LSNs below `0x10000000`
and LSNs from `0xF0000000` on.  Then a - p must also not be above 0.

- If no record fits, page 0 is the torn first write of a mount.  All records are
  old.
- Else the fitting record with the highest a is the newest.  All records that do
  not fit, or are not close to n, are ignored.
- But if that a is below -1, the records can fit by chance.  Then the record
  with the highest a of all that are close to n is the newest, and none is
  ignored.

If n is not known, the highest LSN is the newest.  But with wrapped LSNs, all
records must be of one round and the one before it.  If they are not, nothing
tells which ones are the newest.  The journal cannot be replayed, and `scan`
says that a page that is needed is missing.

If the journal is clean, this is no error.  `scan` then says that the log is
clean, and `dump` says `The log is clean, but not all of its old records can be
shown.`  Both exit with 0.

If all records are old, what they have changed is in its place.  Nothing is
replayed, but `replay` still looks for [deleted files](#deleted-files).  `scan`
and `dump` say:

```
All records are from before the last mount or unmount, and none is needed.
```

They say the same if no page has a record and page 0 is not all zeros, unless
page 0 does not look like a page of a journal.  With more than 225
pages written in part and no record, the journal cannot be replayed instead.

`scan` shows a whole record that is ignored as `page <p> lsn <n> old`.  If all
records are old, it shows all of them so.  Its count of pages `with records`
includes these pages.

## Examples

A volume that was not unmounted:

```
$ advfs-replay c.img scan
  page 0     lsn 8705
  page 1     lsn 8706
...
scan: 512 pages, 512 with records, 0 written in part, wraps=1
log: 2 transactions to replay

$ advfs-replay c.img verify
512 pages, 512 with records, 2 transactions to replay
verify: OK

$ advfs-replay c.img dump
...
transaction 2306: 1 records, commit lsn 9008, to replay
  lsn 9007     page 302  redo mcell-write     volume 1 mcell 15.12 tag 430, then 16 free
dump: 295 records in 217 transactions

$ advfs-replay c.img replay
2 transactions with 2 records replayed, 0 records undone, 0 failed
log is clean
```

A domain of two volumes:

```
$ advfs-replay -V two2.img two1.img verify
512 pages, 511 with records, 0 transactions to replay
verify: OK
```

A volume from `mkfs_advfs` that was never mounted:

```
$ advfs-replay x.img scan
log: 0 pages without a record, log is clean
```

## Volumes of version 5

The commands work on [format version 5](README.md#format-version-5) too, which
calls the journal the log.  [`mkfs_advfs -x
v5`](mkfs_advfs.md#volumes-of-version-5) makes such volumes, with an empty log.
The examples are from images made the way `tests/unit/test_jrnl5.c` makes
them.

A disk that [does not belong to the file system any more, or was being
added](fsck_advfs.md#volumes-that-are-added-or-removed), is left out, with a
line that says so.

The volume in front of the command decides which version is meant, in the same
way as [for `advfsdb`](advfsdb.md#volumes-of-version-5).  Give more volumes with
`-V`.  The log is on volume 1, which has to be one of them.  `--to-lsn` is not
for version 5 and exits with 2.

| Command | What it shows or does |
|---------|-----------------------|
| `scan` | The anchors, the segments, and the blocks that would get a wrong header. |
| `dump` | The anchors, the segments and every block that the log changes.  It does not print single records. |
| `verify` | The anchors, and `verify: OK` or `verify: FAIL`. |
| `replay --dry-run` | The anchors and every block that the log changes. |
| `replay` | Write these blocks and leave the log clean. |

They say how many segments are in use and how many blocks are to write, or what
is wrong with the log.

```
$ advfs-replay one.img scan
log: 254 pages of 4096 bytes from byte 1052672 on
anchor A: generation 4, epoch 3, tail is segment 1 at page 252, durable up to 2
anchor B: the same
  segment 1: page 252, 1 pages, 0 records, transactions 0 to 0, durable up to 0
  segment 2: page 253, 2 pages, 1 records, transactions 1 to 5, durable up to 1
  segment 3: page 1, 1 pages, 1 records, transactions 6 to 6, durable up to 2
log: 3 segments in use, 1 blocks to write

$ advfs-replay one.img replay
log: 254 pages of 4096 bytes from byte 1052672 on
anchor A: generation 4, epoch 3, tail is segment 1 at page 252, durable up to 2
anchor B: the same
log: 3 segments in use, 1 blocks to write
1 blocks written, log is clean

$ advfs-replay one.img replay
log: nothing to replay, log is clean
```

### The output

- **Anchors.**  The log has two.  The line of the newer one shows where the log
  starts (the tail), and `clean` if it is marked so.  The other line says
  `the same`, `older` or `not valid`.
- **Segments.**  Each line has the number of the segment, its first page, its
  size, the number of records, its transactions, and up to which segment the
  log was durable when it was written.
- **Blocks.**  `volume 1 block 600: segments 2 to 3, ok` is a block that the
  replay makes from segments 2 to 3, and what is wrong with its header.

Every command first prints `<volume>: the header and its copies are not the
same; advfsdb header shows them` for each volume whose header and copies are not
all good and equal.  This does not change the exit status, and
`replay` does not make the copies equal.  [`fsck_advfs -p`](fsck_advfs.md#format-version-5)
does, if it finds no error, the header at byte 131072 is good and [the places do
not contradict each other](fsck_advfs.md#the-header-and-its-copies).

If there are blocks to write and the log is marked clean, the tools read them
from the disk.  The line with their number then ends with one of these:

| End of the line | Meaning |
|-----------------|---------|
| `, which are in place already` | Both anchors are the same, all volumes of the blocks are given, and each block is on the disk. |
| `, although it is marked as clean` | One of these is not so, and `replay` does not take the mark. |

A log that is not marked clean has neither.

If the log is good but `replay` would [refuse](#when-replay-writes-nothing) to
write it, they also print `log: it cannot be replayed to the disk: <reason>`.
`verify` is about the log and can still say `verify: OK`.  `replay --dry-run`
exits with 1.

### Read errors

A page of the log that cannot be read can be where the log ends, for example
after a torn write.  This is only so if the drive says that it cannot read the
page: the error is `ENODATA` or `EILSEQ`.  On Linux, a read that fails with
`EIO` is tried again with direct I/O, to get this error.  `advfs-replay` then
says `log: page <n> (byte <offset>) cannot be read`.

Every other error stops the reading.  The tools say
`log: <error>, which says nothing about the log`, `verify` fails and `replay`
writes nothing.  Another try can work.

### When replay writes nothing

`replay` first looks whether there is anything to do.  If both anchors are the
same and marked clean, and the blocks of the log are in place, it says
`log: nothing to replay, log is clean`, writes nothing and exits with 0.

Else it refuses in these cases.  It says
`The log cannot be replayed: <reason>; nothing was written.` and exits with 1.

| `<reason>` | Meaning |
|------------|---------|
| `cannot be read`, `no valid anchor`, `written by a newer version`, `the oldest segment is damaged`, `a segment in the middle is damaged`, `wrong record`, `a block for a change is missing` | What is wrong with the log. |
| `no such block, or no memory` | A record is for a block that cannot hold metadata, or there is not enough memory.  A line in front of it says which. |
| `it changes a volume that is not given` | Give it with `-V`. |
| `the header of a volume is damaged` | The header at byte 131072 is damaged, and a copy is used. |
| `the copies of a header contradict each other` | [See `fsck_advfs`](fsck_advfs.md#the-header-and-its-copies). |
| `a volume is larger than its device` | |
| `the file system has features that are not known here` | The header of volume 1 has an unknown feature: incompatible, read-only or log.  The headers of the other volumes are not looked at for this. |
| `the drive has larger sectors than the log was made for` | The sectors of the device of volume 1 are larger than the alignment. |
| `it is damaged` | None of the above, but a block would get a wrong header. |

`scan`, `dump` and `verify` print these reasons too if the log itself is good,
[as above](#the-output).  This does not change their exit status.

A record for a block that cannot hold metadata counts as damage: a block of the
header area, of the log or of the far copy, or one behind the end of the volume.

`replay` writes the anchors, the blocks, an empty segment and the anchors again.
It can be interrupted at any point and run again.  If a write fails, it says
`writing failed, run it again` and exits with 1.

The exit status is 1 also if a volume has no good header, if volume 1 is not
given, or if the volumes do not belong together.  For a volume without a good
header the message says that it can also have version 4 with an interrupted
change to version 5.

### A volume in doubt

A volume with a damaged superblock can be [in
doubt](README.md#a-volume-in-doubt).  `scan`, `dump`, `verify` and
`replay --dry-run` read it as one of version 4 and say so.  `replay` refuses it
and exits with 1.  Before `replay` writes to a volume with a damaged superblock,
it can [search the whole volume](README.md#the-search-before-a-write) for a
header of version 5, which can take long.

## Exit codes

| Code | Meaning |
|------|---------|
| 0 | Done. |
| 1 | An error: the volume cannot be opened, there is no usable journal or it cannot be read, `scan` or `verify` found that it cannot be replayed, `scan` found damaged pages in a journal that has to be replayed, `scan` could read nothing in a damaged journal, `verify` found something else, the replay failed, or the old records could not be cleared. |
| 2 | Wrong usage. |

## Limits

- A mounted device is refused by `replay`.
- `replay` writes nothing if a read failed, even one that worked later.  It
  then exits with 1.
- `replay` is refused while another program is changing the volume:
  `<volume>: another program is changing it`.
- `replay` also leaves the old records, with `it has a page with other data`,
  if a crash cut off the first write to a page that was zero before, so that its
  first sector is zero and others are not.  This is harmless.
- The tools do not tell a marker of a clean journal that a crash has cut off
  from a torn write of records.  Old records that fit its LSN are then taken for
  new ones.
- A journal that cannot be replayed is not touched.  `fsck_advfs -y` can drop
  it.
- `scan`, `dump` and `verify` do not say that a volume of the domain was not
  given.  Give all of them.
- Domains with more than two volumes have not been tested.
