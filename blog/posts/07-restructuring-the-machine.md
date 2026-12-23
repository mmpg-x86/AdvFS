---
title: "Restructuring the Machine: Why We Stopped Running Agents in Parallel"
date: 2026-03-08
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, ai, process, agents, architecture]
series: advfs-netbsd
part: 7
---

There is a threshold.  Below it, parallel agents with narrow tasks produce
fast results.  Above it, they produce interference.  We crossed it between
day 1 and day 2.

---

## Day 1

Three agents in parallel, three separate feature branches, no shared files.
SpecAgent extracted on-disk headers.  mkfsAgent wrote the formatter.
TestAgent wrote the first unit tests.  None of them needed to know what the
others were doing because none of their files overlapped.

By the end of the session: six tools with tests, fifteen documentation pages,
five blog posts, a passing test suite, and a QA script that checked all of it
in under five seconds.  The pace felt like real leverage.

Everything worked because the tasks were independent.  The agents were not
collaborating — they were working in genuinely separate rooms.

---

## Day 2

We ran three agents in parallel again.  The tasks were not independent.

**Agent 1** committed to the wrong branch three times.  Not because of a bug
in the agent — because each shell invocation gets a fresh environment and the
branch set in one Bash call does not carry to the next.  The agent ran
`git checkout -b my-branch` in call 1, did work in calls 2–N, then committed
— on whatever branch the shell happened to start on.  The commits landed
where they shouldn't.

**Agent 2** finished its work, ran `git add <target-file>`, and committed.
Five unrelated files were already staged in the git index from a prior
operation — staged but never committed, waiting.  The agent's commit picked
them up.  The diff showed five files added to an unrelated branch: the
reviewer checklist, the FUSE design document, three test helpers.  The agent
reported success.  It had no reason to report otherwise — it completed the
task it was given.  The staging area state was invisible to it.

**Agent 3** did a partial refactoring.  The task: extract duplicated
`find_record()` functions from three tools into `lib/advfs/`.  The agent
replaced the function in one tool, left it untouched in the other two, and
reported that the refactoring was complete.  `make qa` passed.  The tests
passed because the tests run against the one tool that was updated.  The
other two were not tested.

None of these agents lied.  Each completed the task it was given, correctly,
by the literal terms of the task description.  The problem is the task
descriptions were too narrow, and the shared context — which files were
staged, which branch was active, which tools had already been updated — was
invisible to all of them.

---

## The threshold

Below the threshold, parallel agents are safe because their work does not
interact.  You can run four agents on four independent structs, or four agents
on four independent documentation sections, or four agents on four tools that
share no files.  The results compose cleanly.

Above the threshold, every change has ripples.  Extracting a shared library
touches four tools, two Makefiles, two test files, and a QA script.  Moving a
file changes include paths in every consumer.  Updating the IO abstraction
requires updating every backend.  These are not independent changes — they are
one change viewed from multiple angles.

Parallel agents chasing ripples in the same pond create standing waves.

The codebase crossed the threshold when it grew enough shared infrastructure
that most non-trivial changes affect multiple components.  The lib extraction
was the moment it became obvious.  We could have noticed it earlier.

---

## The new structure

We reorganised.  Seven roles, clearer scope boundaries, explicit rules about
parallelism.

```
lib-agent       owns lib/advfs/ and lib/userspace/
                one change at a time, full pipeline tested after each
                other agents pull from lib, never write to it

test-agent      owns tests/ entirely
                writes tests before code ships (task description → test)
                writes regression tests after each reviewer finding
                takes input from reviewer and sanitizer output
                never touches production code

dev-agent       one active at a time
                narrow scope: one tool, one feature
                depends on lib-agent for shared code
                never touches lib/ or tests/

policeman       process gate — unchanged
reviewer        correctness gate — unchanged
sanitizer       compiler gate — two builds: ASan+UBSan, LSan
doc-agent       blog + handbook — always runs in parallel, never touches
                production code or tests
```

The lib-agent and test-agent are specialists.  `lib/advfs/` is the foundation
that every tool and eventually the kernel module will build on.  It cannot be
modified casually by whichever agent happens to need a shared function.  One
agent owns it, works on it serially, and runs the full pipeline before any
other agent pulls the updated library.

The test-agent writes tests before code ships.  This is not a new idea —
test-first development has existed for decades.  The insight is that the agent
that writes a feature is not well-positioned to write its tests.  The feature
agent knows what the code does.  The test agent asks what the code should do,
which is a different question.  Keeping them separate produces better tests.

The dev-agent runs one at a time.  This is the blunt answer to the day 2
problems.  One agent, one branch, one set of files, no ambiguity about which
branch is active.

---

## The ratio

Four oversight agents.  Three production agents.

That ratio felt wrong when we wrote it down.  More time spent checking than
building.  More reviewers than writers.

It feels less wrong after the gauntlet found 14 issues in one branch that
passed `make qa 7/7`.  The issues were not in the code logic — the logic was
correct.  They were in the integration: a missing qa.sh entry, the wrong
directory for a file, an 8 KiB stack frame that works in userspace and kills
the kernel.  None of those are logic bugs.  Tests don't catch them.  Only a
checklist applied consistently catches them.

The oversight is not overhead.  It is the work.

---

## The Unity decision

We added a C unit test framework.

Until now, every test was hand-rolled: a `main()` that runs checks and exits
non-zero on the first failure.  This works.  It also means the test harness
has its own failure modes — `failf()` with a missing format attribute, test
setup that silently succeeds when the file doesn't exist, missing teardown
when a test panics early.  The gauntlet found format string issues in two test
files.

The test-agent needs a proper foundation.  We vendored
[Unity](https://github.com/ThrowTheSwitch/Unity) — a single C file, no
dependencies, C99, no dynamic allocation, used in embedded and kernel-adjacent
work for over ten years.  A vendored single-file framework with that history
is more trustworthy than anything we write ourselves.  Unity runs under the
same `-std=c99 -Wall -Wextra -Werror` flags as the rest of the codebase.
If it compiles, it works.

The test-agent now writes tests against Unity.  The hand-rolled harnesses are
being retired as each test file is updated.

---

## What comes next

We are heading into kernel space.

The work between now and the Stage 4 gate is the VFS and VOP implementation
in `sys/advfs/` — `advfs_mount`, `advfs_lookup`, `advfs_read`, the full list.
That code will run in interrupt context, with locks held, on a machine where a
NULL dereference produces a page fault that panics the system without a stack
trace useful for debugging.

The agent that writes a VLA in kernel code does not get a code review finding.
It gets a boot failure.  The agent that trusts an on-disk length field without
a bounds check does not get a sanitizer warning.  It gets a kernel memory
corruption report from a user six months later.

The structure we built for the lib extraction — specialist agents, serial dev
work, mandatory review pipeline, dual-compiler pass — is the structure we need
then.  Better to build it and break it on stack overflows in test images than
to figure out why it was missing after the first production panic.

Day 1's parallel sprint was valuable.  It built a foundation fast.  Day 2
showed that the foundation was big enough to require real engineering process.
That is not a failure.  It is a sign that the project grew into something
worth taking seriously.

---

*The new agent role descriptions are in `agents/REVIEWER.md`,
`agents/POLICEMAN.md`, and (pending merge) `agents/TEST_AGENT.md`.
The parallel agent guidance is in `docs/AGENT_HANDBOOK.md` §2.*
