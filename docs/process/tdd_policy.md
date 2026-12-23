# TDD Policy — AdvFS NetBSD Port

**Status:** Active.  Applies to all agents from Stage 6 onward.
**Rationale:** `docs/process/` (see blog/posts/08-the-deadlock.md for the incident that prompted this policy).

---

## Rule

**Tests are written before the implementation change that makes them pass.**

When a reviewer files a finding, or when a new feature is planned:

1. test-agent writes a test that fails (the failing test is the specification)
2. The responsible implementation agent reads the test as a specification
3. The implementation agent commits the code change that makes the test pass
4. test-agent verifies the test now passes in CI

No exceptions.  If step 1 is skipped — if implementation changes land before
the corresponding test exists — the process has broken down.

---

## Why

The alternative produces deadlocks.

When an implementation agent and the test-agent both edit the same test file
in the same window, their commits conflict.  Neither agent can resolve the
conflict because neither has the full context of both changes.  The conflict
requires human intervention.

Strict file ownership eliminates the shared mutable state.  If test-agent is
the only agent that edits `tests/`, and lib-agent is the only agent that edits
`lib/`, there is no intersection, and there is no conflict.

The failing test is also a better specification than a prose description in a
task file.  It is precise, verifiable, and cannot be misread.  An agent that
receives a failing test knows exactly what the expected API is, what inputs
are expected to succeed, and what inputs are expected to fail.  A prose
description of the same requirement leaves room for interpretation that
produces another round of review findings.

---

## File Ownership

Hard boundaries.  An agent does not edit files outside its ownership boundary.

| Agent      | Owns                                    | Never edits                        |
|------------|-----------------------------------------|------------------------------------|
| test-agent | `tests/unit/`<br>`tests/integration/`  | `lib/`, `tools/`, `sys/`           |
| lib-agent  | `lib/advfs/`<br>`lib/userspace/`        | `tests/`, `tools/`, `sys/`         |
| dev-agent  | `tools/`                                | `tests/`, `lib/`, `sys/`           |
| kernel-agent | `sys/advfs/`                          | `tests/`, `lib/`, `tools/`         |
| doc-agent  | `blog/`<br>`docs/`                      | `tests/`, `lib/`, `tools/`, `sys/` |
| sanitizer  | none (read-only analysis)               | everything                         |

`include/advfs/` is shared read-only infrastructure.  Changes to public
headers in `include/advfs/` are coordinated explicitly: the agent proposing
a header change opens a task that blocks all other agents until the header
change is merged.

`scripts/qa.sh` and `Makefile` at the repository root: any agent that adds a
new tool or test is responsible for wiring it in.  The policeman checks this.
No other agent should modify these files as a side effect of unrelated work.

---

## The Three-Step Sequence for Reviewer Findings

When the reviewer files a blocking finding (R1, R2, ...):

### Step 1 — test-agent writes a failing test

test-agent reads the finding.  It writes a test that:
- Calls the affected function with inputs that exercise the finding
- Asserts the expected behavior after the fix
- Fails against the current code (the finding is not yet fixed)

The test is committed to the feature branch with a message like:
```
tests: add failing test for R2 — walk_chain 8KiB stack (spec for lib-agent)
```

The test must fail.  A test that passes before the fix is not a specification
— it is noise.

### Step 2 — implementation agent reads the test

The implementation agent reads the failing test.  The test is the complete
specification.  The agent does not need to re-read the prose description of
the finding.  The test says:

- What the new API signature looks like (function parameters, types)
- What inputs should succeed and what should fail
- What return values are expected

The agent implements the change in its owned files to make the test pass.

### Step 3 — test-agent verifies

After the implementation commit, test-agent runs `make qa`.  The previously
failing test now passes.  The agent confirms there are no regressions.

---

## Signature Changes

API signature changes are the highest-risk operations in this process.  A
signature change in `lib/advfs/` touches:
- The function definition (`lib/advfs/advfs_bmt.c`)
- Every call site in `tools/` (`advfsdb`, `fsck`, `advfs-replay`)
- Every call site in `tests/unit/test_lib.c`

The correct sequence:

1. test-agent writes tests using the *new* signature (tests fail — old signature)
2. lib-agent updates the function definition and all call sites in `lib/` and `tools/`
3. lib-agent does NOT touch `tests/unit/test_lib.c` — test-agent owns that file
4. After lib-agent's commit, `tests/unit/test_lib.c` may fail to compile
   because call sites there still use the old signature — this is expected
5. test-agent updates the test call sites in `tests/unit/test_lib.c`
6. `make qa` passes

Step 4 is the key: a temporary compilation failure in the test file is
acceptable and expected.  It is resolved in step 5.  It must not be resolved
by lib-agent touching the test file.

---

## Kernel Module (Stage 10) Implications

The kernel agent (`kernel-agent`) owns `sys/advfs/`.  It does not edit
`tests/` or `lib/`.

Kernel VOP implementations are deeply coupled: a change to `advfs_lookup()`
may require updating `advfs_getattr()`, the vnode cache lookup, and the
corresponding xfstests fixtures.  Each of those is owned by a different agent.

The sequence for a kernel-layer change:

1. test-agent writes the xfstests fixture or unit test that captures the
   expected behavior
2. kernel-agent reads the test and implements the VOP change
3. test-agent runs xfstests and confirms pass

Lock ordering changes in the kernel module require explicit documentation in
`docs/40_design/locking.md` before any code is written.  A lock ordering
change without a document update is a policeman violation.

---

## Enforcement

The policeman checks:
- No agent has committed files outside its ownership boundary (file path audit)
- Every blocking reviewer finding has a corresponding failing test commit
  predating the fix commit

A branch where the implementation fix predates the test commit for the same
finding is a process violation, not just a style issue.  The policeman will
flag it.  The branch will be rejected.

The checklist item is:
```
[ ] For each blocking reviewer finding: failing test commit precedes fix commit
    (check git log order, not just presence of test)
```

---

## History

This policy was written after commit `816b1e1` resolved a deadlock between
lib-agent and test-agent over `tests/unit/test_lib.c`.

The deadlock: lib-agent needed to update `walk_chain` call sites in
`test_lib.c` (R2 fix — remove 8 KiB stack variable, add `pg_buf` parameter).
test-agent simultaneously needed to update `write_xtnts_rec` bCnt from 74
to 78 in `test_lib.c` (R1 fix — bounds check now requires header+body size).
Both changes were correct.  Neither could be applied without conflicting
with the other.  A human wrote `816b1e1` combining both.

The policy above, applied retroactively: test-agent should have committed
the `bCnt = 78` change (as a failing test) before lib-agent touched any
test file.  lib-agent should have read that test to derive the expected
behavior of `walk_xtnts_in_cell` after the R1 fix.  No file would have been
edited by two agents in the same window.
