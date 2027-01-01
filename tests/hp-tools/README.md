# HP's own tools as judges

`fixfdmn` is the program that repairs AdvFS domains on Tru64 UNIX. HP released
its source in 2008 under the GPL, version 2. Here it is built for Linux, and
looks at volumes that our code wrote. It shares no code with us, so it finds
what a wrong idea of the format hides from our own checkers.

    make get                            # loads HP's source, 2 MB, once
    make check                          # the volumes of tests/tru64-image,
                                        # what advfsdb metadump makes of them,
                                        # new volumes of mkfs_advfs -T, and logs
                                        # of the generator and of our writer, and
                                        # volumes with one wrong byte
    make judge VOLUMES="1.img 2.img"    # all volumes of one domain

The new volumes have 8 MiB, 64 MiB, 3 GiB with a log of 64 MiB, and 2047 GiB.
`recover` must find nothing to replay on them.  The largest one is not tried
with `recover`, which keeps a volume in memory.

It runs with `-n`, which writes nothing to the volumes. The files of volumes
have to end in `.img`. `judge.sh` prints what fixfdmn finds, and its exit status
is 0 if that is nothing, 1 if there are findings, and 2 if fixfdmn could not
finish.

HP's source is not in this repository: `make get` loads it from SourceForge and
compares its SHA-256. Only the archive of the source is needed, and nothing of
Tru64 UNIX itself. The files here are ours:

- `tru64.h` and `tru64.c` stand in for the headers and libraries of Tru64
- `kernel.h` and `kernel.c` stand in for more of its kernel, for `recover`
- `messages.py` makes the header with the numbers of the messages

The Makefile changes three things in copies of HP's files: how an empty set of
signals is written, a declaration of `errno`, and the name of `div_t`.

## The recovery of HP's kernel

    ./recover 1.img 2.img               # all volumes of one domain

`recover` replays the log of a domain that was not unmounted. The code that does
it is that of the Tru64 UNIX kernel: `ftx_recovery.c`, `ftx_routines.c` and
`ms_logger.c`, unchanged. `recover.c` gives it the pages of the volumes in
memory, and finds the pages of files with a small reader of its own. **It writes
to the volumes**, so use copies. The exit status is 0 if the log was replayed, 1
if HP's code found damage, and 2 if this program cannot do it. Then the volumes
are as they were. With 3 writing them failed, and they can have a part of the
changes.

The kernel reads the maps of the reserved files, such as the BMT, when it opens
the domain, and not again during the recovery. `recover` does the same: a record
for a page of the BMT that only a record in the log adds is damage to it.

The log itself stays as it is, and the volume stays marked as mounted. Replaying
it again does the same again.

`recover` also replays the changes of a file that is being deleted, as
`bs_map_bf()` of HP does in a recovery.

A transaction that was not finished has to be undone. That needs most of the
kernel, so `recover` stops there with exit status 2.

`test-recover.py` writes logs with the generator of `tests/tru64-image`, lets
`recover` replay them, and compares every byte. `replayed` prints the pages as
the replay of our tools sees them, and they are compared in the same way. What
`recover` taught us about the three passes of the recovery, where a record names
the pass it is for:

- Version 4 begins with a pass for the RBMT. Only records that name it count.
- In the metadata pass come all other records for files with a negative tag, in
  the order of the log, also if they name the data pass.
- In the data pass come the records for all other files, such as directories and
  tag directories of file sets, and only if they name the data pass. One that
  names the metadata pass is never applied.

`test-log-writer.py` tests `lib/advfs/advfs_t64_log.c`, which writes the log for
the kernel module. HP's recovery replays what it wrote, and every byte is
compared, so the writer and the recovery are checked against each other. The
Makefile builds the library as `build/log-writer.so`, and the test calls it from
Python. It has small and large records, a log that goes round, pages that are
lost or torn in a crash, two records that are on their way at once, a recovery
that starts at a record which is not complete, and random records. `make check` runs it. After that it can be run
alone with another seed:

    python3 test-log-writer.py 7

`test-repaired-log.py` tests the record that `fsck_advfs -p` adds to a log. It
repairs a generated volume of version 3 or 4 which lacks a page of the last
write to its log. Then it adds up to 700 changes with a clean unmount and runs
`recover`. That must change nothing. HP's recovery looks for the end of the log
with a binary search, so the missing page is mostly one that the search looks
at. `make check` runs it too. It takes a seed like the test above.

## What fixfdmn gets wrong, or does not know

- It counts the header of a property list record as data, so with some lengths it
  misses the end of the list. `v3-proplists` has such a list, and `check.sh`
  knows that finding.
- A file that is only a hole and a last fragment is a fault to it. Tru64 itself
  makes such files.
- It knows versions 3 and 4. A volume that was raised from version 2 to 3 still
  has pages with a 2, which it reports.
- It does not look at everything: not at quota files, for example, and of 120
  volumes with one changed byte in the metadata it found about half. No finding
  is not a proof.
- It empties the log in memory and does not replay it. A volume that was not
  unmounted is judged without the changes that are only in its log.

## Damaged volumes

    python3 test-damage.py ../tru64-image/fsck_san ../tru64-image/images 1 300

`test-damage.py` changes one byte of the metadata in a copy of a generated
volume, and asks both `fsck_advfs -n` and `fixfdmn -n` about it. The numbers are
the first seed and how many volumes. What only `fixfdmn` finds is printed, and
the test fails then: `fsck_advfs` should find all that HP's program does. The
other way round is normal, as `fixfdmn` does not look at everything. A volume
that `fixfdmn` does not finish within 30 seconds, or crashes on, is only
counted.
