# HP's own tools as judges

`fixfdmn` is the program that repairs AdvFS domains on Tru64 UNIX. HP released
its source in 2008 under the GPL, version 2. Here it is built for Linux, and
looks at volumes that our code wrote. It shares no code with us, so it finds
what a wrong idea of the format hides from our own checkers.

    make get                            # loads HP's source, 2 MB, once
    make check                          # the volumes of tests/tru64-image
    make judge VOLUMES="1.img 2.img"    # all volumes of one domain

It runs with `-n`, which writes nothing to the volumes. The files of volumes
have to end in `.img`. `judge.sh` prints what fixfdmn finds, and its exit status
is 0 if that is nothing, 1 if there are findings, and 2 if fixfdmn could not
finish.

HP's source is not in this repository: `make get` loads it from SourceForge and
compares its SHA-256. Only the archive of the source is needed, and nothing of
Tru64 UNIX itself. The files here are ours:

- `tru64.h` and `tru64.c` stand in for the headers and libraries of Tru64
- `messages.py` makes the header with the numbers of the messages

The Makefile changes three things in copies of HP's files: how an empty set of
signals is written, a declaration of `errno`, and the name of `div_t`.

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
