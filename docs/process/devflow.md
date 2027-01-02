# Development Flow

How a change gets from an idea into `main`. This complements
[tdd_policy.md](tdd_policy.md) (tests first) and
[review_cycle.md](review_cycle.md) (agent review rounds).

## Requirements for every commit

1. **One logical change**, subject `component: short description`
   (72 characters at most), body explaining why for anything non-trivial.
2. **Builds and tests pass**: `make all test`; Linux module changes also build
   with `make -C advfs-linux/module` against the target kernel and pass the
   [QEMU tests](#testing).
3. **A sashiko review.** Every commit that changes C sources or headers
   (`*.c`, `*.h`) is reviewed by
   [sashiko](https://github.com/sashiko-dev/sashiko) with the profile matching
   what it touches. A commit may be pushed only when each required profile has a
   report from the gating reviewer with no introduced Critical or High findings,
   or a recorded waiver.
4. **Never commit to `main`**; work on a branch (`kernel/*`, `bsd/*`,
   `linux/*`, `tools/*`, `tests/*`, `docs/*`). Only a human merges.

## Who does what

| Work | Model |
|---|---|
| Development | Claude Opus |
| Builds and tests | Claude Haiku |
| Critical bugs: data loss, on-disk corruption, crashes, deadlocks, memory safety | Claude Fable |
| Documentation | Claude Sonnet |
| Review | Codex for tools and tests; agy (Gemini) or Claude Opus for kernel code; see [Reviewers and effort](#reviewers-and-effort) |

## Kernels and data

Kernels, VM disk images, xfstests and results are under `/data-srv/advfs-dev`
(`ADVFS_DATA_DIR` changes it for the scripts):

| Directory | Contents |
|---|---|
| `kernels/` | kernel sources and builds |
| `qemu/` | temporary VM files |
| `xfstests/` | built xfstests tree |
| `results/` | test logs and results |
| `reviews/sashiko/` | review reports, waivers and logs |

The module is developed against mainline (`kernels/linux-mainline`). The debug
builds are `kernels/build-mainline-advfs-gcc-debug` and
`kernels/build-mainline-advfs-llvm-debug`. The `build-7.1.8-advfs-*-debug`
builds are kept for comparison.

### Building a debug kernel

`scripts/configure-debug-kernel.sh SOURCE_TREE OUTPUT_DIR BASE_CONFIG
LOCALVERSION [MAKE_ARGS...]` copies `BASE_CONFIG` to `OUTPUT_DIR/.config`,
enables KASAN, lockdep, kmemleak, UBSAN, object and VM debugging, fault
injection and what QEMU and bare metal need to boot, and runs
`olddefconfig`. `BASE_CONFIG` must be a different file from
`OUTPUT_DIR/.config`. It only configures; build with `make` afterwards. KCSAN
is not enabled because it cannot be combined with KASAN.

```sh
k=/data-srv/advfs-dev/kernels
scripts/configure-debug-kernel.sh $k/linux-mainline \
    $k/build-mainline-advfs-gcc-debug \
    $k/build-7.1.8-advfs-gcc-debug/.config -advfs-gcc-debug
make -C $k/build-mainline-advfs-gcc-debug -j"$(nproc)"

scripts/configure-debug-kernel.sh $k/linux-mainline \
    $k/build-mainline-advfs-llvm-debug \
    $k/build-7.1.8-advfs-llvm-debug/.config -advfs-llvm-debug LLVM=-19
make -C $k/build-mainline-advfs-llvm-debug LLVM=-19 -j"$(nproc)"
```

## Testing

`scripts/dev-pipeline.sh` runs, in order: the userspace builds and tests with
GCC and Clang, the module build with GCC and LLVM, the smoke test on both debug
kernels, and the review of `--rev` (default `HEAD`). `--run-xfstests` adds
xfstests on bare metal. It builds in the checkout it is run from. It uses the
mainline builds; `ADVFS_KERNEL=7.1.8` selects the 7.1.8 builds, and `KDIR_GCC`
and `KDIR_LLVM` name other ones. `--skip-kernel` also skips the smoke test,
which uses the modules built in that stage.

```sh
scripts/dev-pipeline.sh --skip-sashiko        # build and test
scripts/qemu-smoke.sh <bzImage> <advfs.ko> [timeout_sec]
scripts/qemu-xfstests.sh [-j VMs] [-t seconds] [-s size] [-o results-dir] \
    [-T] <bzImage> <advfs.ko> -g <group> | generic/NNN...
```

`qemu-smoke.sh` boots one VM and runs a fixed set of file system tests.
`qemu-xfstests.sh` boots one VM per test, by default 16 at a time with 3 GB of
memory each and a limit of 300 seconds per test.
With `-T` it makes all volumes in the Tru64 layout with `mkfs_advfs -T`, gives
every mount in the VM the option `tru64_write` through a mount helper, and runs
`tests/tru64-image/check.py` after each test instead of `fsck_advfs`.

`scripts/run-xfstests-nvme.sh` is different: it runs on the host, which must be
booted into the kernel under test, and it **formats** the NVMe partitions
labelled `advfs-xfs-test` and `advfs-xfs-scratch`.  It runs `mkfs.advfs -F` on
a partition only if the serial number of its drive is in the list of test
drives, one serial number on each line: `$ADVFS_DATA_DIR/test-drives`, or the
file that `ADVFS_TEST_DRIVES` names.  It never formats a drive that holds `/` or
the data directory.  Otherwise it stops with exit status 2.

### KUnit tests

`advfs-linux/module/advfs_kunit.c` tests functions of the module that need no
disk. They are not in a normal build. For a kernel with `CONFIG_KUNIT=y`:

```sh
make -C <kernel build> M=$PWD/advfs-linux/module CONFIG_ADVFS_KUNIT_TEST=y modules
scripts/qemu-xfstests.sh <bzImage> advfs-linux/module/advfs.ko tests/vm/kunit.sh
```

The tests run when the module is loaded, and `tests/vm/kunit.sh` looks at the
results. Numbers that the tools can be tested with as well are in headers in
`tests/unit`, such as `units_vectors.h`.

### Test machines

- Both QEMU scripts use KVM if the user can read and write `/dev/kvm`, and fall
  back to software emulation (TCG), which is many times slower.
  `ADVFS_ACCEL=kvm` or `tcg` forces one. A session that does not have the `kvm`
  group yet restarts itself with it.
- They refuse a kernel whose `.config` lacks KASAN, `PROVE_LOCKING`,
  `DEBUG_ATOMIC_SLEEP`, `DEBUG_LIST` or UBSAN; `ADVFS_ANY_KERNEL=1` runs it
  anyway. Other missing debug options are only listed. A build directory
  without a `.config` gets a warning and is not checked.

### What makes a run fail

The smoke test exits non-zero if a test step fails or the VM does not reach the
end within the time limit, and also if:

- the kernel log has a bug report (`BUG:`, `WARNING:`, KASAN, UBSAN, lockdep,
  oops, hung task and the like; the list is `KERNEL_BUG_PAT` in
  `scripts/qemu-lib.sh`);
- lockdep has switched itself off, since it checks nothing after its first
  report;
- kmemleak finds memory that leaked since the module was loaded.

`qemu-xfstests.sh` marks a test with `!` in `summary.txt` if its console log
has a bug report, whatever the result of the test. That includes a lockdep
that switched itself off and leaks with `advfs` in their stack trace. Its exit
status is 0 only if every test passed or was not run and none is marked.

To see that the checks themselves work after changing them or the kernel, add
a bug to a copy of the module (a read after `kfree()`, two mutexes taken in
both orders, a lost `kmalloc()`) and make sure that the smoke test fails.

### Logs

The smoke test keeps its logs in `results/smoke/<date>-<time>-<build>/`, or in
`ADVFS_LOG_DIR`. `qemu-xfstests.sh` writes to
`results/qemu-xfstests-<date>-<time>/`, or to the `-o` directory, with one
subdirectory per test (`generic-NNN/`).

| File | Contents |
|---|---|
| `run.txt` | commit, kernel, module checksum and accelerator; for xfstests also jobs, limit and xfstests version |
| `console.log` | serial console of the VM |
| `console.log.decoded` | the same with source lines in stack traces; made when a smoke run fails or an xfstests log has a bug report |
| `qemu.log` | output of QEMU itself |
| `summary.txt` | xfstests: result (`pass`, `fail`, `notrun`, `crash`, `timeout`, `error`), seconds and test |
| `kernel-bugs.txt` | xfstests: the lines of the bug report |
| `kmemleak.txt` | xfstests: leaks with `advfs` in the stack trace |
| `state.txt` | xfstests: processes, blocked tasks and CPU stacks, written shortly before the time limit |
| `check.log`, `check.full` | xfstests: output of `./check` |

## sashiko profiles: Linux vs BSD

sashiko supports the Linux kernel natively but has no NetBSD profile. This
repository therefore runs it in two ways and picks one per commit from the paths
the commit changes:

| Paths changed | Profile | How sashiko runs |
|---|---|---|
| `*.c`, `*.h` in `advfs-linux/`, `lib/kernel/`, `include/advfs/`, `lib/advfs/`, also if there are others | `linux` | `--project linux`: sashiko's kernel prompts, plus `.sashiko/linux-context.md` |
| `*.c`, `*.h` elsewhere: `advfs-bsd/module/`, `tools/`, `lib/userspace/`, `tests/` | `bsd` | `--project qemu --prompts .sashiko/netbsd`: the generic C-project pipeline with this repo's NetBSD prompts, plus `.sashiko/bsd-context.md` |
| Any other file (scripts, Makefiles, TOML, documentation) and `advfs-bsd/legacy-msfs/` | none | No sashiko review |

The `bsd` profile borrows sashiko's QEMU pipeline because it is the
non-kernel C workflow whose prompts can be replaced. A few built-in
instructions in that pipeline still mention QEMU; `.sashiko/bsd-context.md` and
`.sashiko/netbsd/review-core.md` tell the model to read them as AdvFS. The
NetBSD rules themselves (VOP locking, `kmem(9)`, vnode lifetime, positive
errno, KNF) live in `.sashiko/netbsd/`; extend them there as the kernel port
grows.

`scripts/sashiko-review.sh --classify <commit>` prints the profiles a commit
needs.

## Reviewers and effort

Only commits that change `*.c` or `*.h` files are reviewed. Claude writes the
code, so other models review it where they can:

| Change | Reviewers |
|---|---|
| Tools and tests | Codex, asked once; if it refuses, as below |
| Kernel code: `advfs-linux/`, `advfs-bsd/`, `include/advfs/`, `lib/` | agy (Gemini) for small changes; else Claude Opus |

A commit gets one review, with the prompts for Linux if it changes kernel code
for Linux or shared code.

The first review of a commit looks for everything. Fix what is Critical or High
and what is easy to fix, and put the rest on the follow-up list. If the commit
comes back with another patch and the same subject, the reviewer is only asked
for Critical and High findings (`.sashiko/later-round.md`), and one such round is
normally enough. Critical findings always block. If a High finding of a later
round is doubtful or hard to reach, waive it and write down why.

The settings are in `.sashiko/settings.*.toml`.

Claude Fable has a small quota. It is only asked by hand, with
`SASHIKO_MODELS=fable`: about critical bugs, and about changes of the journal,
the recovery or the disk format if the review of Opus leaves real doubt.

Codex reviews risky changes at a higher effort. A change is risky if it touches `advfs_ftx.c`, `advfs_log.c`,
`advfs_recovery.c` or `advfs_alloc.c` in `advfs-linux/module/`,
`include/advfs/ods*`, `lib/advfs/`, or C files in `tools/mkfs/` or
`tools/fsck/`, or if it changes a C line with locking, memory barrier,
transaction or bitmap code.

Claude reviews in a session of its own that has not seen the development, and
each report is named after its reviewer. One report is enough for the push, but
a blocking finding in any report blocks it.

The security filter of OpenAI refuses nearly all reviews of kernel code
("rejected the request" in the log), so Codex is not asked for them. If it
refuses another commit, the script notes that in
`<patch-id>.<profile>.codex.refused` and does not ask again.
The agy quota is limited: agy gets only changes of up to `SASHIKO_AGY_MAX` C
lines (default 150), and is left alone for five hours after a failure.

`SASHIKO_MODELS=codex,agy` asks for certain reviewers instead. For code that
Codex or Gemini wrote, set `SASHIKO_DEV_MODEL=codex` or `gemini`, for `git push`
too; the author's own reports do not count then. Codex uses effort `high`, and
`xhigh` for risky changes; `SASHIKO_EFFORT` overrides that.

By default sashiko runs a single-stage review (`--cheap`); `SASHIKO_CHEAP=0`
runs the full multi-stage one.

## Where the reviewer works

The reviewer works in a repository of its own,
`$TMPDIR/sashiko-copy.XXXXXX`: the commit with its history and `origin/main`,
with no remote, no shared objects and no linked worktree. It is deleted after
the review, also when the review is stopped. So the reviewer can't reach the
worktree or the real `.git` by accident, and of the code it sees only what is
committed.

Codex also gets `--ignore-rules` and `approval_policy="never"` from
`scripts/reviewer/codex`, which comes first in `PATH` for that call only. So a
command outside the read-only sandbox is refused, whatever
`~/.codex/config.toml` and `~/.codex/rules` say; those files are not changed.
Without this, a rule that allows `bash` approved any command outside the
sandbox, and on 2027-01-01 the cleanup of a reviewer's test program deleted a
worktree. Since Codex can write nowhere, it can't compile test programs in a
review.

What is checked and what blocks is the same as without the copy.

`tests/scripts/test-sashiko-review.sh` tests it. With `--codex` it also asks the
real Codex to write and delete outside its copy, which needs the network and a
Codex sign-in.

## Setup (once per clone)

```sh
cargo install sashiko          # sashiko 0.9 or later
make hooks                     # git config core.hooksPath .githooks
```

Sign in to the Codex and Claude Code CLIs; no API key is stored in the repository. sashiko sends
the patch and surrounding code to the reviewer's provider.

### First push of a new repository

The first commit imports the whole existing tree, so reviewing it would mean a
full review of the codebase as one patch. Waive it once, then the rule applies
to every commit after it:

```sh
root=$(git rev-list --max-parents=0 HEAD)
scripts/sashiko-review.sh --waive "$root" linux "initial import of existing code"
scripts/sashiko-review.sh --waive "$root" bsd   "initial import of existing code"
```

## What happens on each commit

1. **post-commit hook** starts `scripts/sashiko-review.sh HEAD` in the
   background. Reports, waivers and logs land in
   `/data-srv/advfs-dev/reviews/sashiko/`, and `_localreviews/sashiko` in the
   checkout is a link to it. Without `/data-srv` they stay in
   `_localreviews/sashiko/`, which is gitignored. Reviews are keyed by
   `git patch-id`, so a rebase that does not change a commit's diff keeps its
   review; `SASHIKO_FORCE=1` reviews again. No reviews start during a rebase.
   The reviewer works in [a copy](#where-the-reviewer-works), not in the
   checkout.
2. **pre-push hook** runs `scripts/sashiko-review.sh --check` on every commit
   being pushed and refuses the push if a required review is missing,
   unreadable, or has an introduced Critical/High finding.

Manual use:

```sh
scripts/sashiko-review.sh                    # review HEAD
scripts/sashiko-review.sh origin/main..HEAD  # review every commit on the branch
scripts/sashiko-review.sh --check origin/main..HEAD
SASHIKO_NO_AI=1 scripts/sashiko-review.sh    # dry run: extraction only, nothing sent
make sashiko REV=origin/main..HEAD
```

## Handling findings

- **Real bug**: fix it in the same commit (amend) or a follow-up commit,
  following the failing-test-first rule in [tdd_policy.md](tdd_policy.md).
  The changed commit is reviewed again automatically.
- **False positive or accepted risk**: record a waiver with a reason:
  `scripts/sashiko-review.sh --waive <commit> <linux|bsd> "why"`. A reviewer
  name before the reason (`... <linux|bsd> codex "why"`) waives that
  reviewer's report only. Waivers sit next to the reports.
- **Pre-existing bugs** that sashiko reports in touched code do not block a
  push; file them as issues.
- `SASHIKO_SKIP=1 git push` bypasses the gate in an emergency. Never use it for
  `main`.

## Merging

A branch is ready to merge when `make all test` passes on it, every commit
passes `scripts/sashiko-review.sh --check origin/main..<branch>`, and the
agent review rounds in [review_cycle.md](review_cycle.md) are clean. A human
merges.
