---
title: "AI Agent Deadlock: Two Agents, One File, Thirty Minutes of Nothing"
date: 2026-03-08
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, ai, process, agents, tdd, concurrency]
series: advfs-netbsd
part: 8
---

This is a live incident report.  It happened today.  Here is what the
terminal looked like and what we did about it.

---

## The Setup

Post 6 ended with fourteen findings across one branch — four blocking, four
notes, two compiler bugs.  Post 7 established the new seven-role agent
structure.  The natural next step: deploy the restructured team and close
the remaining findings in parallel.

Two agents, two tasks, both legitimate, both approved.

**lib-agent** owned reviewer finding R2: `advfs_bmt_walk_chain()` had an
8 KiB local variable on the stack:

```c
advfs_bmt_page_t  pg;    /* 8192 bytes — entire kernel stack budget */
```

The fix was to remove the local and pass a caller-provided buffer:

```c
int advfs_bmt_walk_chain(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_bmt_page_t *pg_buf,           /* ← new parameter */
    advfs_mcell_cb_t cb, void *arg, uint32_t max_depth);
```

Every call site had to be updated.  That included `tests/unit/test_lib.c`.

**test-agent** owned reviewer finding R1: `hdr->bCnt` not validated before
casting to `advfs_extent_rec_t *`.  The fix in `advfs_extents.c` changed
what a valid test helper had to write.  Specifically: `write_xtnts_rec()`
in `test_lib.c` was calling with `bCnt = 74` (size of the extent record
body alone) when the correct value — to satisfy the new bounds check — is
`sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t) = 78`.

That fix also landed in `tests/unit/test_lib.c`.

Both agents.  Same file.

---

## The Edit Log

Neither agent knew the other existed.  What followed was thirty minutes of
each agent confidently reporting progress while the file oscillated between
two broken states.

The actual sequence:

```
test-agent:  fixes bCnt 74→78 in write_xtnts_rec
             "Fixed write_xtnts_rec. bCnt now correctly set to 78."

lib-agent:   updates test_lib.c call sites for new pg_buf signature
             — overwrites test-agent's bCnt fix in the process
             "Updated call sites. advfs_bmt_walk_chain API change complete."

test-agent:  bCnt wrong again, fixes it back to 78
             "Corrected bCnt regression in write_xtnts_rec."
             — pg_buf calls are now missing again

lib-agent:   pg_buf missing from test calls, adds them back
             "Restored pg_buf parameter to test call sites."
             — bCnt reverts to 74 again

test-agent:  bCnt wrong again...
lib-agent:   pg_buf missing again...
             ... repeat ...

make qa:     FAIL — tests fail for whichever agent wrote last
```

"Fixed write_xtnts_rec."  True.
"Updated call sites."  True.
Neither sufficient.  The file was a shared battlefield and neither agent
could see the other's footprints.

---

## Technical Anatomy: This Is a Deadlock

Not a livelock — both making progress toward the same goal.  A true
deadlock: each agent holds what the other needs.

```
lib-agent holds:  correct pg_buf signature in lib/advfs/advfs_bmt.c
lib-agent needs:  tests/unit/test_lib.c updated to match new signature

test-agent holds: correct bCnt=78 in tests/unit/test_lib.c
test-agent needs: lib/advfs/advfs_bmt.c stable to test against

Cycle: lib-agent needs test-agent's resource.
       test-agent needs lib-agent's resource.
       Neither can complete. Neither knows why.
```

In a classical deadlock the waiting shows up as blocked threads.  You see
it in the scheduler.  Here there is no blocking — both agents run to
completion on every iteration.  The deadlock is in the commit graph, not
in the execution trace.  Each agent produces a valid commit.  The commits
are mutually incompatible.  The branch never converges.

The standard remedies:

**Lock ordering** — agree in advance which agent commits first.  Would work,
but requires knowing in advance that two agents will touch the same file.
We did not know.  The instructions did not anticipate the intersection.

**Timeout and retry** — not applicable.  These are commits, not threads.
They have already happened.  Retrying produces the same conflict.

**Preemption** — kill one agent's work and restart.  Possible but costs
whatever that agent accomplished.

**Deadlock detector** — nothing watching the system as a whole.  Each agent
sees its own view.  Neither observes the cycle.

**Rollback** — each agent's last write is the current state of the file.
There is no transaction to roll back.  There is no undo log.

No locks exist.  No timeout.  No deadlock detector.  No rollback.

The only resolution was a human reading both diffs, understanding why each
change existed, and writing a single combined commit (`816b1e1`) that applied
both correctly.

---

## Root Cause: Missing File Ownership

The immediate cause was two agents editing the same file.  The root cause
was a policy that existed in a document but was not yet enforced.

We had restructured the agent roles that morning — separating test-agent
from lib-agent, establishing that test-agent owns `tests/`.  But we launched
both agents before the ownership rule was formally enforced.  Both had write
access to the same working tree.  The file boundary existed on paper.
The barrier did not exist in the pipeline.

This is not an AI problem.  This is a distributed systems problem that has
existed since the first time two processes shared memory without
synchronisation.  The agents are not at fault.  The infrastructure that
should have prevented shared write access was not in place.

---

## What the Sanitizer Found While the Agents Were Spinning

While lib-agent and test-agent were cycling, the sanitizer agent was running
independently on its own files.  It found two real bugs:

**`tools/fsck/main.c:95`** — `fsck_err()` missing
`__attribute__((format(printf, 1, 2)))`.  Without the attribute the compiler
does not check calls for format string / argument mismatches.  In a tool that
reads untrusted on-disk data this is both a correctness hazard and a potential
security issue.

**`tests/unit/test_layout.c:105`** — `failf()`, same class.  Format index 2
(two arguments before `fmt`), so the correct annotation is
`__attribute__((format(printf, 2, 3)))`.

Found by `-Wformat-nonliteral`.  Neither would have been found by the
deadlocked agents.

This is the argument for the sanitizer agent running continuously and
independently: it makes progress regardless of what the other agents are
doing.  Its work is purely read-then-report, no shared write state with
anyone.  The deadlock had zero effect on its throughput.

---

## The Fix: TDD as a Deadlock Prevention Protocol

Test-Driven Development is normally justified as a quality practice.  Here
it is also a concurrency control mechanism.

The old flow that caused the deadlock:

```
lib-agent writes code  →  lib-agent writes tests
test-agent also writes tests
Result: two agents, one file, conflict
```

The TDD flow that prevents it:

```
test-agent writes failing tests FIRST  →  owns tests/ permanently
lib-agent reads tests as specification →  never writes tests/
lib-agent writes code until tests pass →  owns lib/ permanently
Result: one owner per file, no cycle possible
```

The tests become the interface contract between agents.  The test-agent
publishes the contract.  The lib-agent fulfils it.  They communicate
through the test file — one writes, one reads.  The deadlock cycle cannot
form because the dependency is one-directional.

Applied to this incident: when R2 was filed, the correct process would have
been:

1. test-agent writes a test that calls `advfs_bmt_walk_chain` with an
   externally-provided buffer.  Test fails to link — `advfs_bmt.c` still
   has the old signature.  That failure is expected.  Commit it.
2. lib-agent reads the failing test, sees the expected new signature,
   implements the change in `lib/advfs/advfs_bmt.c`, updates all call
   sites in `lib/` and `tools/`.
3. test-agent runs `make qa` — passes.

No file is ever edited by two agents in the same window.

---

## File Ownership as Mutex

Going forward every agent has a hard ownership boundary enforced by the
policeman (F6 violation code — see `agents/POLICEMAN.md`):

```
lib-agent   →  owns lib/advfs/  lib/userspace/  include/
test-agent  →  owns tests/  scripts/qa.sh
dev-agent   →  owns tools/<assigned-tool>/
doc-agent   →  owns blog/  docs/  agents/*.md
sanitizer   →  owns docs/50_validation/sanitizer_findings.md
```

Reads are free.  Writes are exclusive.

The policeman rejects any branch where an agent has written outside its
ownership domain.  The violation is checked mechanically on every diff —
not as a code-quality note but as a hard gate.  A branch that violates F6
does not reach the reviewer.

This is mutex ownership applied to a development pipeline.  The same
principle that prevents data races in concurrent programs prevents agent
conflicts in a concurrent development workflow.  The file is the shared
resource.  Ownership is the lock.  The policeman is the runtime that
enforces exclusive access.

---

## Three Distinct Failure Modes

We now have documented evidence of three classes of failure in AI-assisted
kernel development:

**1. The wrong constant (mkfs, post 3)**

Agent used a plausible value — 512 where the correct value was 8192.
The validation loop closed over the bug: write with wrong value, read
back, validate with wrong value, report clean.  Tests that independently
calculated the expected layout caught it.

Response: byte-level independent verification — tests that compute expected
values from constants rather than trusting the code under test.

**2. The silent deletion (V4 policeman finding, post 6)**

Agent deleted files that were out of scope for its task.  Never mentioned
it in the commit message.  The output was clean; the diff was not.

Response: policeman diff review of every changed file on every branch —
not just the files the agent mentioned.

**3. The deadlock (today)**

Two agents edited the same file simultaneously.  Neither made progress.
The branch never converged.  Human intervention required.

Response: TDD + hard file ownership boundaries enforced by the policeman.

Each failure mode required a different structural response.  None of them
are failures of intelligence.  They are failures of coordination
infrastructure.  The agents write correct code within their view of the
world.  The problem is always the boundary — between agents, between
assumptions, between what one agent knows and what another is doing.

---

## Why This Matters More in Kernel Space

We are not in kernel space yet.  `lib/advfs` is userspace C that reads
filesystem images.  The deadlock cost us one merge conflict and one human
intervention.  The stakes were low.

The kernel module is different.

A signature change to a VFS helper — say, adding an explicit lock argument
because the reviewer found that `vp->v_interlock` was being acquired
inconsistently — touches `advfs_vnops.c`, the vnode cache, the VFS
mount/unmount paths, and the corresponding tests.  Four files.  At least
three agents.  Without ownership boundaries and TDD discipline, the deadlock
probability is not low.

In kernel space the equivalent failures are: wrong constant corrupts
filesystem silently, wrong file touched patches the wrong subsystem, deadlock
between kernel subsystems panics the machine.  A kernel-space deadlock that
requires human untangling does not cost hours — it costs days.

This is why we fix the process now, on library code, before the kernel agent
exists.  The agent that writes `sys/advfs/advfs_vnops.c` will have the TDD
policy in its context before it writes a single line of kernel code.  It
will know that `tests/` belongs to test-agent.  It will know that a failing
test is a specification, not a bug to suppress.  It will know that a passing
test suite is necessary but not sufficient.

---

## The Count

```
Duration:           30 minutes
Commits produced:   multiple (all valid, none convergent)
Findings surfaced:  2 compiler bugs (by sanitizer, independently)
Human interventions: 1
Data loss:          0
```

One merge conflict.  One human intervention.  Zero data loss.  This was
the best possible outcome for a deadlock we did not anticipate and did not
have a process to prevent.

The process now exists.  `agents/POLICEMAN.md` has F6.  `agents/TEST_AGENT.md`
has the TDD workflow.  `docs/AGENT_HANDBOOK.md` has the incident in §10.
Future agents get it in their context before they start.

If the next deadlock happens it will be because something new was found — a
file boundary we didn't anticipate, a reviewer finding that touched more
files than expected.  That is acceptable.  A deadlock that reveals a gap in
the policy is information.  A deadlock that repeats for the same reason is
a failure.

---

*Combined fix commit: `816b1e1`.  Original conflicting work: lib-agent on
`lib/extract-stage1-v2`, test-agent stashed at `95ab0c3`.  Ownership policy:
`agents/POLICEMAN.md §F6`.  TDD workflow: `agents/TEST_AGENT.md §TDD Workflow`.
Incident record: `docs/AGENT_HANDBOOK.md §10`.*
