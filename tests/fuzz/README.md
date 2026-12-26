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

Checksums are made right again after each change. Otherwise nearly all input
would stop at the first check. A failure is a report of a sanitizer, or a line
`wrong:` with the rule that does not hold. The rules are in the fuzzers:
input that a check accepts must be safe to use, and what the code writes must
pass the same check.

## Run them

	make && build/fuzz_log -max_total_time=60 -max_len=8192 /tmp/new corpus/log
	make check

`make` needs clang with libFuzzer (Debian: `clang` and `libclang-rt-dev`).
The first directory gets the new inputs, so do not give `corpus/log` alone.
`make check` works with gcc too: it runs the inputs in `corpus/` and 2,000 changes
of each, always the same ones. `CHANGES=100` is quicker.

To see again what a file does: `build/fuzz_log file`, or `build/run_log file`.

Some rules of the format are not checked by the library yet. They are in the
fuzzers as `FUZZ_KNOWN`, and fail only after `make FUZZ_STRICT=1`. Make one of them
a `FUZZ_CHECK` when the check is there.

## The inputs in corpus/

They come from new, empty volumes of `mkfs_advfs` and from `seeds.c`. Never add
anything from a real Tru64 volume. To make them again:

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
