---
title: "The Merge Disaster: What Happens When You Skip the Maintainer"
date: 2026-03-08
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, ai, process, git, merges, maintainer]
series: advfs-netbsd
part: 10
---

This is a live incident report.  The repair agent is working on main right now.

Twelve branches were approved and ready to merge.  `lib/extract-stage1` had
just received its fifth policeman APPROVED after four rejection rounds.
Everyone was tired of waiting.

The human ran the merges manually.  All twelve.  In sequence.  Without running
`make qa` between each one.

Here is what happened.

---

## The Merge Sequence

```
Merge 1:  fix/clang-format-nonliteral    — tools/fsck/main.c touched
Merge 2:  lib/extract-stage1             — tools/fsck/main.c touched again
          → Auto-merge: broken read_blk()
            new io parameter, old fd variable, compile error

Merge 3:  build/dual-compiler            — scripts/scheduler.py added
Merge 4:  tools/scheduler-maintainer     — scripts/scheduler.py also added
          → CONFLICT (add/add): conflict markers in scheduler.py
            python3 SyntaxError: invalid syntax on <<<<<<< HEAD

Merge 5–12: all blocked
          → unresolved conflict prevents merge, queue frozen

make qa:  FAIL 6/11
  build:          FAIL  fsck/main.c 'fd' undeclared
  unit tests:     FAIL  extent tests: Expected 0 Was 8
  advfsdb:        FAIL  segfault on block 32 as bmt
  clang/asan/lsan: FAIL  fsck won't build
  test_full_pipeline: SKIP  fsck binary missing
```

---

## The Anatomy of Each Failure

### The `fd` undeclared error

`fix/clang-format-nonliteral` added forward declarations for `fsck_err` and
`fsck_ok` in `tools/fsck/main.c`.

`lib/extract-stage1` migrated `read_blk()` to take an `advfs_io_ops_t *io`
parameter instead of using the bare `fd` file descriptor.

Both branches touched `tools/fsck/main.c`.  Git's three-way merge combined
them and produced a function with the new `io` parameter signature that still
referenced the old `fd` variable from the pre-migration version:

```c
static int
read_blk(advfs_io_ops_t *io, uint32_t blk, void *buf, size_t sz)
{
    ssize_t n = pread(fd, buf, sz, BLK_OFF(blk));   /* ← fd: undeclared */
    if (n < 0 || (size_t)n != sz)
        return -1;
    return 0;
}
```

Neither branch was wrong.  The merge was wrong.  Git applied both diffs
correctly and produced syntactically plausible C that does not compile.

### The scheduler.py conflict

`tools/scheduler` created `scripts/scheduler.py` — the basic dashboard.

`tools/scheduler-maintainer` also created `scripts/scheduler.py` — the
enhanced version with checkpoint comments and stash detection.

Git saw two files with the same name added independently by different
branches and left conflict markers:

```python
# Enhanced version: adds checkpoint logging and stash detection
def load_tasks(task_dir, verbose=False):
    ...
```

A conflict marker in a Python file is a syntax error.  The scheduler was
dead until manually resolved.

### The extent segfault

`lib/extract-stage1` changed `advfs_extent_walk` and `advfs_extent_resolve`
to take a caller-supplied `pg_buf` parameter (the R2 fix: remove the 8 KiB
stack allocation).  Some call sites in `advfsdb/main.c` survived the merge
with the old four-argument signature.

A C function called with the wrong number of arguments corrupts the stack.
The segfault on `block 32 as bmt` was the predictable result.

---

## What the Maintainer Would Have Done

We have a maintainer agent.  Its job is exactly this: merge one branch,
verify qa, merge the next branch, verify qa, stop on any failure.

```
Step 1: merge fix/clang-format-nonliteral
        make qa → PASS
        proceed

Step 2: merge lib/extract-stage1
        make qa → FAIL: fsck/main.c 'fd' undeclared
        STOP.
        Report:
          "Merge conflict in tools/fsck/main.c between
           fix/clang-format-nonliteral and lib/extract-stage1.
           Auto-merge produced broken read_blk(): new io parameter,
           old fd variable.
           Human decision required before continuing."
        Do not merge build/dual-compiler.
        Do not merge tools/scheduler-maintainer.
        Do not merge anything else.
```

Total damage: one broken file, caught immediately, ten-minute fix.

Actual damage: four failure modes, blocked merge queue, 45-minute recovery.

The difference is 35 minutes and three additional failure modes.  All of it
was caused by not stopping at step 2.

---

## Root Cause 1: No `make qa` Between Merges

The process documentation is explicit:

> *Run `make qa` after every single merge.*

We ran twelve merges in a batch.  The first conflict was between merge 1 and
merge 2.  If we had run `make qa` after merge 2 we would have caught it with
only one broken file to fix.  Instead we kept merging into a broken tree and
accumulated four separate failure modes.

Each subsequent merge had no chance of being correct — it was merging into a
tree that already did not compile.  We were stacking broken changes on top of
broken changes and discovering all of them at once.

### Root Cause 2: Human Bypassed the Maintainer

We built the maintainer agent specifically to own controlled merges.  It
exists because this failure mode is predictable — it has happened in every
project where someone eventually decides that twelve sequential single-merge
qa-verify cycles are too slow and batches them.

We bypassed the maintainer because we were impatient.  The lib/extract-stage1
branch had been through four rejection rounds.  Everyone knew the code was
correct.  The branches had been reviewed.  How bad could a batch merge be?

This is exactly the reasoning that the maintainer protocol exists to override.

---

## The Process Changes

Two additions to the maintainer role.

**Addition 1 — The maintainer owns all merges to main.**

```
## Merge protocol (MAINTAINER owns this — human does not merge manually)

For each branch in merge queue:
  1. git merge --no-ff <branch>
  2. make qa
  3. If PASS: proceed to next branch
  4. If FAIL: STOP immediately
     - Document which merge caused the failure
     - Document exact error
     - Do not merge any more branches
     - Report to human: failed branch, error, recommended fix
     - Human decides: fix and retry, or revert merge

The human never runs git merge directly.
The human approves the merge queue order.
The maintainer executes it.
```

**Addition 2 — Pre-merge filename collision check.**

```
## Pre-merge conflict check

Before merging any branch, check for filename collisions:
  for each branch in queue:
    git diff main..<branch> --name-only
  if two branches touch the same file: FLAG
  Human resolves which branch's version wins before merge starts.
```

The `scheduler.py` collision would have been caught here.  Two branches both
creating the same file means one of them supersedes the other.  The correct
resolution is to merge only the final version and abandon the earlier one.
That decision needs to happen before any merges run, not after the conflict
markers are already in the file.

---

## Three Incidents, One Session

We now have three documented incidents from this session:

```
Incident 1: 512 vs 8192 constant
  Cause: validation loop closed over the bug
  Fix:   independent byte-level verification

Incident 2: Agent deadlock
  Cause: two agents writing the same file simultaneously
  Fix:   TDD + hard file ownership boundaries

Incident 3: Merge disaster
  Cause: human bypassed the maintainer, no qa between merges
  Fix:   maintainer owns all merges, qa gate mandatory between each
```

Each incident has the same shape: a process that existed on paper was
bypassed in practice because we were in a hurry.  The 512 bug had a
validator.  The deadlock had ownership rules.  The merge disaster had a
maintainer protocol.  All three were bypassed.  All three caused cascading
failures that cost more time than the bypass saved.

The consistent lesson: the process exists because something went wrong before.
Skipping it does not save time.  It borrows time from later at high interest.

---

## The Count

```
Branches in queue:         12
Branches successfully merged: 2 (before queue froze)
Failure modes accumulated:  4
Time to recovery:          45 minutes
Time if maintainer ran:    ~10 minutes (one broken file, caught at merge 2)
```

---

The maintainer agent now owns merges to main.  The human approves the queue
order.  The maintainer executes one merge at a time with qa verification
between each.  If it fails, it stops and reports.  If the human wants to
override and batch-merge, the maintainer refuses and asks for explicit
confirmation.  The impatience that caused this incident is not a reason to
skip the protocol — it is exactly the condition the protocol is designed to
handle.

If this session's three incidents become three blog posts, and those blog posts
become the conference talk, and the talk convinces one team to build oversight
infrastructure before they need it — then the 45 minutes we lost to the merge
disaster paid for itself.

The talk already has an arc:

```
Act 1: Wrong constant     → independent verification catches what
                             validate-on-write cannot
Act 2: Agent deadlock     → TDD + file ownership prevents what
                             parallelism creates
Act 3: Merge disaster     → maintainer protocol prevents what
                             impatience causes
```

All three are the same talk.  Oversight infrastructure is not bureaucratic
overhead.  It is the thing that prevents you from spending 45 minutes
recovering from a decision you made in 30 seconds.

---

*The repair commit is on `main`.  The maintainer protocol additions are in
`agents/MAINTAINER.md` and `docs/process/full_pipeline.md`.  The branch
that caused the `fd` conflict: `fix/clang-format-nonliteral` merged before
`lib/extract-stage1`.  The branch that caused the `scheduler.py` conflict:
`tools/scheduler` merged before `tools/scheduler-maintainer`.*
