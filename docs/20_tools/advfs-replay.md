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
| `replay` | Replay the journal and mark it clean.  See [Deleted files](#deleted-files). |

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

## Deleted files

A file that was deleted while it was in use has link count 0 and no directory
in its attributes.  The Linux module looks for such files only when it replays
the journal.  So if `replay` finds any, it does not mark the journal clean.  It
ends the journal with an empty transaction, and prints this in place of
`log is clean`:

```
$ advfs-replay o.img replay
64 transactions with 101 records replayed, 0 records undone, 0 failed
1 files were deleted while they were in use: the next mount or fsck_advfs -p frees them

$ advfs-replay o.img verify
512 pages, 512 with records, 1 transactions to replay
verify: OK
```

With `--dry-run` this is not printed.  With `--to-lsn` the files are not looked
for.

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
log: 0 pages, never used, log is clean
```

## Exit codes

| Code | Meaning |
|------|---------|
| 0 | Done. |
| 1 | An error: the volume cannot be opened, there is no usable journal or it cannot be read, `scan` or `verify` found that it cannot be replayed, `scan` found damaged pages in a journal that has to be replayed, `scan` could read nothing in a damaged journal, `verify` found something else, or the replay failed. |
| 2 | Wrong usage. |

## Limits

- A mounted device is refused by `replay`.
- `replay` is refused while another program is changing the volume:
  `<volume>: another program is changing it`.
- A journal that cannot be replayed is not touched.  `fsck_advfs -y` can drop
  it.
- `scan`, `dump` and `verify` do not say that a volume of the domain was not
  given.  Give all of them.
- Domains with more than two volumes have not been tested.
