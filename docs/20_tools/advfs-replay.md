# advfs-replay: the journal of an AdvFS domain

**Audience:** developers of the port.
**Source:** [`tools/advfs-replay/main.c`](../../tools/advfs-replay/main.c),
[`lib/userspace/advfs_jrnl.c`](../../lib/userspace/advfs_jrnl.c).

---

## Synopsis

```
advfs-replay [-V volume]... <volume> scan | dump | verify
advfs-replay [-V volume]... <volume> replay [--dry-run] [--to-lsn n]
```

`advfs-replay` shows the journal and replays it.  The replay follows the
rules of the kernel module.  `fsck_advfs -p` replays the journal too, so this
tool is for looking at the journal, or for replaying and nothing else.

## Commands and options

| Command | What it does |
|---------|--------------|
| `scan` | The pages of the log with their LSN, how many pages are damaged, and how many transactions a mount would replay.  It also exits with 1 if the journal has to be replayed and has damaged pages (the last line ends with `, but not with damaged pages`), or if a transaction that has to be replayed is not complete (`log: a transaction is not complete, so it cannot be replayed`). |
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
newer.  The marker of a clean journal is written first, then the pages behind
it are zeroed, and then the marker is written for the last time.  `scan` then
says `log: <n> pages without a record, log is clean`.  The LSNs go on from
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
replay, and then zeroes all other pages.  It does not do this if the newest
LSN is 4294967294 or 4294967295: then the journal is marked clean, the next
mount does not look for these files, and only `fsck_advfs -p` or `-y` frees
them.  `replay` prints this in place of `log is clean`:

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
be replayed.  `scan` and `verify` report this and exit with 1.

Some changes take more than one transaction.  The commit records in the middle
of such a group are marked.  The journal does not end at a marked record, but
at the newest unmarked one before it, so that the group is replayed as a whole
or not at all.  If there is no unmarked one, the journal ends at the newest
marked one without a gap in front of it.  Then blocks can be left in use that
no file has, which `fsck_advfs` reports as leaks.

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

A volume of [format version 5](README.md#format-version-5) or newer is refused
by every command, and nothing is changed.  So is a damaged one that can be of
version 5.  The exit status is 1.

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
- A journal that cannot be replayed is not touched.  `fsck_advfs -y` can drop
  it.
- `scan`, `dump` and `verify` do not say that a volume of the domain was not
  given.  Give all of them.
- Domains with more than two volumes have not been tested.
