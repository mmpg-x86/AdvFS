---
title: "You Cannot Trust Your Own Exit Code: The Policeman Agent"
date: 2026-03-07
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, ai, process, agents, code-review]
series: advfs-netbsd
part: 5
---

Here is the thing about running four AI agents in parallel: they all think they are
done at the same time, and they are all right about the thing they were asked to
do, and they are all wrong about what "done" means for the project.

We learned this lesson once with `mkfs_advfs`.  The formatter exited 0, the test
suite said PASS, the image was structurally valid — and every structure was written
at the wrong address.  The validator was reading what the writer had just written,
using the same wrong constant, and pronouncing everything correct.  Exit 0 does
not mean correct.

We just learned it again, one level up.

---

## The Setup

Four agents were running in parallel on separate branches:

- `tools/advfs-replay-stage1` — the FTX journal log scanner
- `tools/fsck-repair` — four repair functions for `fsck_advfs`
- `docs/tru64-images` — a Tru64 image validation guide
- `docs/roadmap-fuse` — a FUSE driver design document

Each agent was given a task, a CLAUDE.md with instructions, and access to
`make qa`.  Each ran its task, ran the health check, and reported `Overall:
PASS (7/7)`.

The replay agent was telling the truth.  `make qa` did pass 7/7.  The replay
tool built without errors, the log scanner ran correctly on a fresh mkfs image,
the code was sound.

The replay branch was still rejected.

---

## What the Policeman Caught

The policeman agent runs after every batch of parallel agents.  It has a
checklist.  It applies the checklist to every branch.  It does not care whether
the code works — that is what the tests are for.  It checks whether the
*project* is in good shape.

```
BRANCH REVIEW SUMMARY
─────────────────────────────────────────────────────

tools/advfs-replay-stage1   REJECTED
  F1  binary tools/advfs-replay/advfs-replay not in .gitignore
  F2  tool not wired into root Makefile SUBDIRS or qa.sh STEP 1
  F3  Makefile.netbsd absent (required project convention)
  F4  no task JSON in agents/tasks/ (work not tracked)
  F5  tests/unit/test_replay exits 77 (stub, not implemented)

tools/fsck-repair            APPROVED
  ✓   binary fsck_advfs already in .gitignore
  ✓   tool present in SUBDIRS, covered by qa.sh STEP 1
  ✓   Makefile.netbsd present
  ✓   no new task file required (extends existing fsck task)
  ✓   no new test binary (extends existing test suite)
```

Five violations.  One approved, one rejected.  The replay agent was running
`make qa` in a world where `make qa` did not know replay existed.

---

## F2 Is the One That Matters

Five violations, but they are not equal.  F1 is cosmetic — an untracked binary
in the working tree is annoying but not dangerous.  F3 and F4 are process
failures — missing a file that convention requires, not recording the completed
work.  F5 is a test gap — a stub that claims to test something but exits before
trying.

F2 is structural damage.

A tool that is not wired into `qa.sh` is invisible to every future health check.
The next agent — the one working on the kernel module, the one writing documentation,
the one adding a new feature to the replay tool itself — will run `make qa`,
get 7/7, and have no idea whether the replay tool still builds.  The replay tool
can silently rot while every health check reports green.

This is the exact failure mode that kills long-running projects.  Not a single
catastrophic bug, but a slow accumulation of things that are not tested because
the test harness doesn't know about them.  By the time someone notices, the
problem has been invisible for months.

The fix required six lines: one in `Makefile` SUBDIRS, three in `qa.sh` STEP 1
build section, and later `test_replay` in STEP 6.  Six lines that close the
gap between "the tool exists" and "the tool is tracked".

---

## Why the Agents Couldn't See This Themselves

The replay agent was not careless.  It read its task file, implemented the
feature, ran the tests, and shipped working code.  The log scanner does exactly
what it was asked to do.  The code is correct.

The problem is that the agent's context is local.  It knows its task.  It knows
its Makefile.  It does not know that this project has a convention that every
tool gets a `Makefile.netbsd`.  It does not know that the policeman will check
for a task JSON file.  It does not know that `qa.sh` needs to be updated when a
new tool is added.  These are project-wide conventions that live outside any
single agent's prompt.

This is not a failing of the agent — it's a structural property of how agents
work.  Each one has a window.  The window is wide enough to write correct code
for its task.  It is not wide enough to see the project conventions that
accumulate over months of development.

Human developers have this problem too.  Someone joins a project, writes a
feature, runs the existing tests, ships it.  Two weeks later a reviewer notices
that the new endpoint doesn't appear in the API documentation, the rate-limiting
middleware wasn't applied, and the database migration wasn't added to the
rollback script.  The code was correct.  The integration was incomplete.

This is why code review exists.

---

## The Policeman as Automated Code Review

Code review on human teams is not primarily about finding logic bugs.  Tests
do that.  Code review enforces conventions, checks integration, verifies that
the work fits the project structure, and ensures that the next person who touches
this code will understand what they are looking at.

The policeman agent is that, mechanized.

Its checklist is a review rubric.  Each item on the checklist exists because
something went wrong before — either in this project or in a prior one.
The items that caught the replay violations:

| Check | Why it's there |
|-------|---------------|
| Binary in `.gitignore` | Untracked binaries break `git status` and can leak into commits |
| Wired into build system | A tool not in SUBDIRS can silently break without anyone knowing |
| Covered by `qa.sh` | A tool not in the health check is invisible to future agents |
| `Makefile.netbsd` present | Required for NetBSD src tree integration; all tools need it |
| Task JSON exists | Future agents read this to know what work is complete |
| No stub acceptance tests | A test that exits 77 provides zero coverage; might as well not exist |

None of these checks require reading the code.  They are pattern matching
against project conventions.  A human reviewer can do all six checks in
sixty seconds on any branch.  So can the policeman.

The checklist is a living document.  When a new class of violation is found —
something that slipped through and caused a problem — a new check gets added.
The checklist is the accumulated institutional memory of what integration looks
like in this project.

---

## After the Rejection

The replay agent received the rejection report and fixed all five violations in a
single follow-up commit:

```
tools/advfs-replay: add stage-1 FTX log scanner

Fix five review violations:
- F1: add tools/advfs-replay/advfs-replay to .gitignore
- F2: wire into root Makefile SUBDIRS and qa.sh STEP 1 build
- F3: add tools/advfs-replay/Makefile.netbsd for NetBSD src tree
- F4: add agents/tasks/replay_stage1_gate.json (status: done)
- F5: implement tests/unit/test_replay.c (4 real tests, exit 0)

make qa passes 7/7.
```

After the fix, `make qa` passed on the replay branch for the right reasons —
not just because the build worked, but because the tool was now wired in, tracked,
and tested.  The health check knew it existed.  A future agent running `make qa`
would get 7/7 and that number would now include the replay tool.

The second run of `make qa` after the fix was materially different from the first,
even though both printed `Overall: PASS (7/7)`.

---

## What This Means for AI-Assisted Development

If you are running multiple AI agents on a codebase — whether in parallel or
sequentially — you need to accept one uncomfortable fact: no single agent's
self-assessment is sufficient.  "make qa passed" is necessary but not sufficient.
The agent can only self-assess against what it knows.  It does not know what
it does not know.

A sustainable AI-assisted development process needs three layers:

**1. A health check that knows about everything.**  `qa.sh` must be updated
every time a new tool is added.  An agent that adds a tool without updating
`qa.sh` has not finished its work, regardless of whether the tool itself is
correct.  The policeman enforces this.

**2. A reviewer that checks scope and conventions.**  This is the policeman.
It does not read code.  It checks structure.  Does the branch have the files
it should have?  Is the new tool wired into the build?  Is the work recorded?
These are questions a checklist can answer faster and more reliably than any
code review.

**3. A human who reads the summary table and makes the merge decision.**
The policeman produces a table.  The human reads the table.  The human decides
whether to merge.  The human is not reading the code either — that's what the
tests are for.  The human is making architectural decisions: is this the right
approach, does this belong in the project now, does the scope make sense?

The division of labor:

```
Agent         write correct code for the task
Tests         verify the code is correct
Policeman     verify the branch integrates correctly
Human         make architectural decisions, approve merges
```

Nobody is redundant in this chain.  The agent cannot review itself.  The tests
cannot check conventions.  The policeman cannot evaluate correctness.  The human
cannot review every line of code but doesn't need to.

---

## The Irony

There is something amusing about needing an AI agent to supervise other AI agents.
The policeman is itself a Claude session with a checklist.  It checks whether
the other Claude sessions followed the project conventions.  This is not a
profound insight into AI — it is just a code review process that happens to
run automatically.

What makes it work is not the intelligence of the policeman.  The policeman is
not particularly smart.  It is applying a fixed checklist to a branch.  What
makes it work is that the checklist is good — specific, grounded in real
violations, regularly updated, and applied consistently.

The value is in the process discipline, not in the intelligence of the reviewer.
The same checklist applied by a junior developer who has been on the project for
a week would catch the same violations.  The policeman just never forgets to
check, never skips an item because the code looks good, and never feels awkward
about rejecting a branch.

---

## What Comes Next

The policeman now runs after every batch of agent work.  The checklist lives in
`docs/40_design/review-checklist.md`.  Future agents get told explicitly at the
start of their prompt: the policeman will review your branch, here is the
checklist, do not make it reject you.

Giving agents the checklist in advance is the same thing you do with human
developers: you tell them what the review rubric is before they start writing
code.  They write differently when they know what is being checked.  So do agents.

The replay tool, now properly wired in, has its acceptance test passing, and is
tracked in the task queue.  `make qa` counts it.  The next agent that touches
the replay code will break a tracked test if they get something wrong.

That is the right state.  We got there one rejection and one follow-up commit
later.

---

*The policeman checklist is at `docs/40_design/review-checklist.md`.
The fixed replay commit is `6d438a5` on `tools/advfs-replay-stage1`.
The pre-fix commit (five violations intact) is `6a34ec8` in the git log.*
