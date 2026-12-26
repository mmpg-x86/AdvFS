# Fuzzers for format version 5

Each `fuzz_*.c` gives damaged input to one part of `lib/advfs`. They run in user
space with AddressSanitizer and UndefinedBehaviorSanitizer, so the code that
the kernel module uses is tested without a kernel.

| Fuzzer | What it tests |
|---|---|
| `hdr` | the volume header: check, comparison of copies, features |
| `cell` | cells and all their records, file attributes, the table of volumes |
| `folder` | blocks of folders: check, find, add, remove, index of names |
| `tree` | blocks of the trees |
| `map` | the pieces of a file, as a list and as a tree, against a simple model |
| `index` | the index of a large folder, against a simple model |
| `log` | anchors, segments, search, replay, and the next mounts |
| `newvol` | the numbers that a new volume is made from |
| `space` | bitmap, summary and quotas |

After most changes the checksums are made right again. Otherwise nearly all input
would stop at the first check. The other changes keep the wrong checksum, and then
only a refusal is right, or for a log the state after an earlier segment.

A failure is a report of a sanitizer, or a line `wrong:` with the rule that does
not hold. The rules are in the fuzzers, most of them as a second, simple version of
what the library does (`slow_...`, `is_right()`). It is written from the
description of the format, and has to agree with the library on what is refused
and on what comes out. So a check that gets lost in the library is a failure too.
When a check of the format is new or changes, change both.

To see that a new check is really tested, take it out of a copy of the library: with
`corpus/`, or after a minute of fuzzing, one of the fuzzers has to fail. Inputs in
`corpus/` with `each` in their name try every number in a block or cell with one more
and one less, which finds limits that are wrong by one.

## Run them

	make && build/fuzz_log -max_total_time=60 -max_len=8192 /tmp/new corpus/log
	make check

`make` needs clang with libFuzzer (Debian: `clang` and `libclang-rt-dev`).
The first directory gets the new inputs, so do not give `corpus/log` alone.
`make check` works with gcc too: it runs the inputs in `corpus/` and 500 changes
of each, always the same ones. `CHANGES=5000` finds more. An input that fails is
saved as `failed-input`.

With clang, `make SAN=-fsanitize=memory OUT=build/msan` finds the use of memory
that nobody has set. `make PORTABLE=1 OUT=build/c check` runs the checksums in C
in place of those of the CPU.

What the fuzzers do not test: when a segment may be written, or a block may go to
its place. The simulator in `tests/log5sim` does that.

To see again what a file does: `build/fuzz_log file`, or `build/run_log file`.

Some rules of the format are not checked by the library yet. They are in the
fuzzers as `FUZZ_KNOWN`, and fail only after `make FUZZ_STRICT=1`. Make one of them
a `FUZZ_CHECK` when the check is there.

## The inputs in corpus/

They come from new, empty volumes of `mkfs_advfs` and from `seeds.c`. Never add
anything from a real Tru64 volume. After a change of the input of a fuzzer, make
them again. Without `IMAGES`, only those of `seeds.c` are made. The others need an
`mkfs_advfs` that knows version 5, which has the option `-x`:

	mkfs_advfs -F -x v5 -b 4k -s 512m -d fuzz a.img
	make seeds IMAGES="a.img"

A small input that has found an error belongs here too, with a name that says
what it was.

## Damaged volumes in the kernel

`scripts/fuzz-mounts.sh` mounts damaged volumes in VMs, reads and changes them, and
keeps each one that causes a report of the kernel, a hang or a crash:

	scripts/fuzz-mounts.sh -m 20 <bzImage> <advfs.ko> <folder>

The volumes are made in the VM by the module itself, and damaged by
`mount/damage.py`, again with checksums that are right. The last line of the
output, and of `result.txt` in the folder, starts with `PASS` or `FAIL`.

With `-b old` it takes the volumes in `tests/old-volumes` instead, ours of version 4
and those with the format of Tru64 UNIX. A mount may not change a single byte of a
volume of Tru64, also if the mount is writable or is refused, and of ours only the
journal if it is for reading. With `-b "4 16 64 old"` both kinds are done.
