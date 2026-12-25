# A collection of volumes to run the tools on

`make.py` makes small volumes of all formats, also damaged ones.  `run.py` runs
the tools on each of them, and compares all bytes of the volume before and
after each run.

## Running it

```
$ make all
$ make tru64
$ make -C tests/corpus check
$ make -C tests/corpus check JOBS=8
```

The images of `make tru64` are part of the collection, so make them first.  It
needs `python3`.  The tools are built in `san/` with the address and undefined
behaviour sanitizers.

| Variable | Meaning | Default |
|----------|---------|---------|
| `COUNT` | damaged volumes for each volume and kind of damage | 1 |
| `SEED` | seed of the damage | 1 |
| `JOBS` | volumes that are checked at the same time | the number of CPUs |

The volumes are made in `volumes/` and kept.  They are made again only if
`make.py` is newer.  So after `make clean`, or `rm -rf volumes`, a new `COUNT`
or `SEED` takes effect.  With `COUNT=1` there are 310 volumes, which take 5 GB.
With `COUNT=6` there are 1630, which take 27 GB.

One volume is checked by its name, after `make -C tests/corpus`:

```
$ cd tests/corpus
$ python3 run.py san volumes v4-files-clean
```

## The volumes

A volume is a file `NAME.img`, or `NAME.1.img` and `NAME.2.img` for a domain of
two volumes.  `NAME` is `FORMAT-SOURCE-STATE`.

- `FORMAT` is `v3` or `v4` for volumes of our tools and module, and `t2` to
  `t4` for the Tru64 layout, made by
  [tests/tru64-image](../tru64-image/NOTES.md).  `v5` are volumes of version 4
  whose header says version 5.
- `SOURCE` says where the volume comes from: a new one of `mkfs_advfs`, one of
  [tests/old-volumes](../old-volumes/README.md), or a case of the Tru64
  generator.
- `STATE` is `clean`, `crash` (with a journal to replay), or the state with a
  kind of damage and a number, as in `clean_flip0`.

| Kind | Damage |
|------|--------|
| `flip` | single bits |
| `words` | wrong numbers where numbers are |
| `zero` | pages that are all zeros |
| `torn` | a page of which only the first sectors were written |
| `place` | a page written to the place of another one |
| `cut` | the end of the image is missing |

The same arguments give the same bytes, but for the UUIDs and times of new
volumes.

Volumes of real Tru64 machines never go into the collection or the repository.

## What is checked

- No tool ends with a signal or a message of the sanitizers, and each one ends
  within 300 seconds.  An exit status above 16 fails too.
- The output of `export json` can be read as JSON.
- A command that only reads changes no byte.
- Volumes of Tru64 and of version 5 never change, and the commands that write
  do not exit with 0 on them.
- On the other volumes without damage, the commands exit with 0, and those that
  write with 0 or 1.  `fsck_advfs -S`, `advfs-migrate` and `advfs-vrestore` are
  left out, as they need root or another input.  So are the volumes of the first
  module (`9afbe82`), which have an error of their own.
- `fsck_advfs -p` and `-y` change nothing when they exit with 0, except to
  replay the journal.
- `advfs-replay replay` changes nothing on a volume whose name ends in
  `-clean`.
- After `fsck_advfs -p` or `-y` has exited with 0 or 1, `-n` finds nothing, and
  the same command again changes nothing.

## The result

Each failure is printed with `FAIL:` and the end of the output.  At the end a
table has a line for each command, with how many runs had which exit status:

```
command                                    exit status: runs
fsck_advfs -n {v}                          0: 37, 4: 2, 8: 33
fsck_advfs -S {d} {v}                      0: 26, 4: 18, 8: 2
...
46 volumes, 0 failures
```

This one is from `COUNT=0`, without damaged volumes.  `{v}` stands for the
volumes, `{d}` for a new directory.  A status other than 0 is no failure by
itself.  `make` fails if there is a failure.
