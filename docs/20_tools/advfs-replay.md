# advfs-replay: the journal of an AdvFS domain

**Audience:** developers of the port.
**Source:** [`tools/advfs-replay/main.c`](../../tools/advfs-replay/main.c),
[`lib/userspace/advfs_jrnl.c`](../../lib/userspace/advfs_jrnl.c); for volumes
made by Tru64 UNIX [`tools/advfs-replay/t64.c`](../../tools/advfs-replay/t64.c)
and
[`lib/userspace/advfs_t64_replay.c`](../../lib/userspace/advfs_t64_replay.c).

---

## Synopsis

```
advfs-replay [-V volume]... <volume> scan | dump | verify
advfs-replay [-V volume]... <volume> replay [--dry-run] [--to-lsn n]
```

`advfs-replay` shows the journal and replays it.  The replay follows the
rules of the kernel module.  `fsck_advfs -p` replays the journal too, so this
tool is for looking at the journal, or for replaying and nothing else.

It also shows the log of [volumes made by Tru64 UNIX](#volumes-made-by-tru64-unix),
but it never writes to them.  What this page says about the journal, its replay
and its errors is about volumes of `mkfs_advfs` without `-T`.  A volume of
`mkfs_advfs -T` has the layout of Tru64 UNIX and is handled like one of Tru64.

## Commands and options

For volumes made by Tru64 UNIX see [their section](#volumes-made-by-tru64-unix).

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

This is about volumes of `mkfs_advfs` without `-T`.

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

This is about volumes of `mkfs_advfs` without `-T`.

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

This is about volumes of `mkfs_advfs` without `-T`.

A crash can leave pages of the journal unwritten.  Behind the last checkpoint,
the journal ends in front of the first missing page, and what comes after it is
dropped.  A crash leaves such a gap only near the end.  If the missing page is
more than 256 pages before the newest record, the journal is damaged and cannot
be replayed.  The same is so if the newest records have no end of a transaction
for more than 256 pages.

The end of a transaction is a commit record.  Those of newer kernel modules
also say where their last write began.  A page in front of that write was on
disk before the write began.  If such a page is missing behind the last
checkpoint, no crash left it out: it was damaged later, or it cannot be read.
The journal is then damaged too and is not replayed, however near the end the
page is.  Only the newest commit record is asked.  Journals of older modules do
not say this and are read as before.

`scan` and `verify` report a damaged journal and exit with 1.

Some changes take more than one transaction.  The commit records in the middle
of such a group are marked.  The journal does not end at a marked record, but
at the newest unmarked one before it, so that the group is replayed as a whole
or not at all.  If there is no unmarked one, the journal ends at the newest
marked one without a gap in front of it.  Then blocks can be left in use that
no file has, which `fsck_advfs` reports as leaks.

A commit record can have more words than the tools know.  It is used like any
other, and the further words are ignored.

## Which records are of the last mount

This is about volumes of `mkfs_advfs` without `-T`.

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

These are volumes of `mkfs_advfs` without `-T`.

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

A volume of [format version 5](README.md#format-version-5) or newer is refused
by every command, and nothing is changed.  So is a damaged one that can be of
version 5.  The exit status is 1.

## Volumes made by Tru64 UNIX

`scan`, `dump`, `verify` and `replay --dry-run` take volumes of the on-disk
versions 2, 3 and 4.  Nothing is ever written to them.  `replay` without
`--dry-run` refuses them and exits with 1:

```
$ advfs-replay v4-dirtylog.img replay
v4-dirtylog.img: a volume made by Tru64 UNIX; only "fsck_advfs", which checks it and saves its files, "advfs-migrate", which moves them to a new volume, and "advfsdb" without --rw, which shows it, can use it.  Nothing was changed
advfs-replay: "replay --dry-run" shows what is only in its log
```

[`fsck_advfs -p` or `-y`](fsck_advfs.md#writing-the-log--p-and--y) can write
the log to the volume.

This is so with `--to-lsn` too.  `replay --dry-run --to-lsn n` says
`--to-lsn is not for volumes made by Tru64 UNIX` and exits with 2.  Give the
other volumes of the domain with `-V`.  Volumes of Tru64 UNIX and others cannot
be given together.

If a volume of the domain is missing, or other damage is found when the volumes
are opened, every command says so in a line that starts with `[ERR]` and exits
with 1:

```
$ advfs-replay v4-volumes.1.img scan
[ERR] The domain has 2 volumes, but only 1 were given.
...
```

The commands read the log as [`fsck_advfs`](fsck_advfs.md#volumes-of-tru64-unix)
does and do the recovery in memory.  They show the records of this recovery,
from where it starts to where the log ends, not all old records that are still
on the pages.  Support is limited to
[what was tested](../50_validation/tru64_images.md#what-was-tested).  The
examples here are from the synthetic images of `make tru64`.

| Command | What it shows |
|---------|---------------|
| `scan` | The pages of the log that have something, a count of the pages, where the recovery starts and ends, and the state of the log. |
| `dump` | The records with the pages that they change, their number, and the state of the log. |
| `verify` | The damaged pages, the same summary as `scan`, and `verify: OK` or `verify: FAIL`. |
| `replay --dry-run` | The records as `dump` does, the [changes of a recovery](#the-changes-of-a-recovery), and the last lines of `scan` without the count of pages. |

### The pages

```
$ advfs-replay v4-dirtylog.img scan
  page 0     lsn 2          first last
512 pages, 1 with records, 0 written in part, 0 damaged
log: a recovery starts on page 0 and ends on page 0, 3 records
log: the domain was not unmounted, 1 pages are not the same on the disk
```

A line has the number of the page in the log and the LSN of the page.  Pages
that never had a record are not listed.  `first` and `last` mark where the
recovery starts and ends.  They are missing if the log cannot be used.  A line
can also say:

| Text | Meaning |
|------|---------|
| `its last record is not complete` | The last write of the page did not finish.  This record is left out. |
| `written in part` | The page cannot be used. |
| `not a page of this log` | Its header or trailer is not that of this log.  It counts as `damaged`. |

In the count, `written in part` includes pages of the first two kinds, and
`with records` includes those of the first.

### The records

```
$ advfs-replay v4-dirtylog.img dump
record lsn 10 page 0 word 92: change 21 level 0 member 0 pass 2 agent 109 mss_common_1
  BMT of volume 1 page 0: bytes 3144+12
record lsn 12 page 0 word 126: change 22 level 0 member 0 pass 2 agent 109 mss_common_1
  BMT of volume 1 page 0: bytes 3436+12
record lsn 14 page 0 word 160: change 23 level 0 member 0 pass 2 agent 109 mss_common_1
  BMT of volume 1 page 0: bytes 6064+12
dump: 3 records
log: the domain was not unmounted, 1 pages are not the same on the disk
```

A change can have several parts, which form a tree.  Each part has a record.

| Field | Meaning |
|-------|---------|
| `lsn` | The LSN of the record. |
| `page`, `word` | Where the record is: the page of the log, and the word (4 bytes) in the data of the page. |
| `change` | The id of the change.  All parts of a change have the same. |
| `level`, `member` | The place of the part in the tree.  Level 0 is the root.  Level 0 and member 0 is the last part of a change. |
| `pass` | 2: the changes of the reserved files are done first, then those of all others.  3: changes of the RBMT, which are done before all of these. |
| `agent` | Who wrote the record: the number, and the name of the Tru64 function. |

If a record has data for more than changing pages, a line says how many bytes
there are `to undo`, `for the end of the change` and `to do again`.

Each further line is a page that the record changes: the file, the page in the
file, and the changed bytes as `offset+length` in the page of 8 KiB.  The file
is one of:

- `RBMT`, `SBM`, `fileset directory`, `log`, `BMT` or `misc file` of a volume,
- `tag directory of fileset <n>.<seq>`,
- `tag <n>.<seq> of fileset <n>.<seq>`, with the sequence numbers in
  hexadecimal.

`an entry without a change` changes nothing.  The Linux module writes such
entries to fill pages of the log.

### Changes that were not finished

A change without its root has to be taken back.  Tru64 has undo functions for
this.  The tools do not run them.  They leave out the records that these would
undo, and mark them `left out`.  This is a log with such a change.  It was made
for this example with the functions of
[`test-replay.py`](../../tests/tru64-image/test-replay.py):

```
record lsn 6 page 0 word 59: change 19 level 1 member 0 pass 2 agent 7 bs_bmt_alloc_mcell_v1, left out
  9 bytes to undo, 0 for the end of the change, 0 to do again
  BMT of volume 1 page 0: bytes 5000+4
```

`scan`, `verify` and `replay --dry-run` then say after the state of the log,
as `dump` does:

```
log: 1 changes were not finished, 2 records are left out
```

If the log cannot be used, no record is marked.

### The changes of a recovery

```
$ advfs-replay v4-dirtylog.img replay --dry-run
...
Changes in the order of a recovery:
  lsn 10       volume 1 block 48         BMT of volume 1 page 0: bytes 3144+12
  lsn 12       volume 1 block 48         BMT of volume 1 page 0: bytes 3436+12
  lsn 14       volume 1 block 48         BMT of volume 1 page 0: bytes 6064+12
log: a recovery starts on page 0 and ends on page 0, 3 records
log: the domain was not unmounted, 1 pages are not the same on the disk
```

A line has the LSN of the record, where the changed page is (the volume, and the
number of its first block, in blocks of 512 bytes), the file and the bytes.  The
recovery goes through the log once for each pass, so the LSNs need not go up.
Not listed are records that are left out, and pages that a later change has
removed or whose changes are not logged.  Without any change the heading is not
printed.

The list is not printed if a recovery does not apply the log: for an unmounted
domain of version 2 or 3, and for an unmounted one of version 4 if it is not
sure where the log ends.

### The state of the log

The last lines of each command start with `log:`.

| Text | Meaning | Exit status |
|------|---------|-------------|
| `nothing to replay, it was never used` or `..., the domain was unmounted` | Tru64 does not look at the log. | 0 |
| `<n> pages are not the same on the disk` | A recovery would change this many pages.  It starts with `the domain was not unmounted, ` after a crash. | 0 |
| `the last write is not complete and is left out` | The log is torn, as a crash can leave it.  Several pages can be on their way at the same time, so this also means that a page at the end is there, but not one in front of it. | 0 |
| `the last write is not complete, and <n> pages at the end are left out` | The same, and there are newer pages behind the one that is missing.  The driver of this project writes at most 32 pages at once.  With more the line goes on with `These are many for one write, so the last changes can be missing`. | 0 |
| `<n> pages on the disk already have changes that are left out, a recovery sets them back` | After a crash.  The log was damaged after these changes were written, or in rare cases a power cut has left that.  Also printed if the end of the log is cut. | 1 |
| `<n> pages on the disk look as if they already have changes that are left out, but a crash can leave that` | After a crash.  Too little of the left-out records is on the disk to [take it for damage](fsck_advfs.md#what--p-does-not-do-but--y-does).  If the log was damaged, a recovery sets these pages back. | 0 |
| `it is not known whether the disk already has changes that are left out` | After a crash.  The search for such changes could not be done. | 1 |
| `its end is left out, as something before it is damaged or was never written` | The log is damaged: a page has something else than an earlier write, or more is missing than the last writes. | 1 |
| `it cannot be used: <why>` | The log is damaged, and nothing of it is applied.  `dump` and `replay --dry-run` still show the records in front of the damaged one, and add `log: which changes were not finished is not known`. | 1 |
| `no page has a record` | A new log.  It exits with 1 if `, but the domain was not unmounted` follows, or if the pages have something that cannot be read. | 0 or 1 |
| `the domain was unmounted, but it is not sure where the log ends.  <n> pages are not the same on the disk and are left as they are` | After an unmount all changes are on the disk.  What is left of the log can be older, so it is not applied. | 1, or 0 if `<n>` is 0 |

In version 4 Tru64 also looks at the log after a clean unmount, so it is read
and applied then too.  In versions 2 and 3 it does not.  The log of an
unmounted domain of these versions says `nothing to replay`.  If its log is
damaged, every command also says `log: it is damaged, but not needed: <why>`,
and `dump` and `replay --dry-run` that it is not known which changes were not
finished.  Only `verify` fails: the others exit with 0.

`verify` also says `verify: FAIL` and exits with 1 if a page is
`not a page of this log`, also one that is not needed.  `scan` counts such a
page as `damaged`, but exits with 0 if no recovery needs the page and nothing
else is wrong.  Pages that are written
in part do not make `verify` fail by themselves.

## Exit codes

| Code | Meaning |
|------|---------|
| 0 | Done. |
| 1 | An error: the volume cannot be opened, there is no usable journal or it cannot be read, `scan` or `verify` found that it cannot be replayed, `scan` found damaged pages in a journal that has to be replayed, `scan` could read nothing in a damaged journal, `verify` found something else, the replay failed, or the old records could not be cleared. |
| 2 | Wrong usage, or `replay --dry-run --to-lsn` on a volume made by Tru64 UNIX. |

Code 1 is described for volumes of `mkfs_advfs`.  For those of Tru64 UNIX it
also means that `replay` without `--dry-run` refused them.  For their logs see
[the state of the log](#the-state-of-the-log).

## Limits

- Volumes made by Tru64 UNIX are only read.  Their log cannot be replayed to
  the disk.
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
