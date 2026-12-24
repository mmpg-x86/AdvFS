# AdvFS NetBSD Port — Agent Handbook

*Reference for anyone (human or AI agent) joining this project.
Read this before opening any task file.*

---

## 1. Project Overview

**AdvFS** (Advanced File System) originated at DEC, shipped with Tru64 UNIX,
and was later open-sourced by HP.  It is a log-structured, extent-based
filesystem with per-fileset semantics, a transactional journal (FTX), and a
separation between the volume manager layer (BMT/RBMT) and the filesystem
layer (directories, vnodes).

**What we are building (Stage A):** a fully functional read-write port of the
legacy Tru64 on-disk format (ODS v3 and v4) to NetBSD 10.1.  The goal is
eventual upstream inclusion into the NetBSD source tree at
`src/sys/external/gpl2/msfs/`.

**What we are not building (yet):** a new on-disk format, NVMe optimisation,
or quota support.  Stage B (NVMe-optimised ODS) begins only after Stage A is
stable and merged.

**FreeBSD is explicitly out of scope.**  Target platforms:

| Platform | Role |
|----------|------|
| NetBSD 10.1 amd64 | Primary target — kernel module, xfstests, upstream |
| Linux (Debian host) | Development host — tools, unit tests, CI |
| Linux (production) | Benchmark target for Stage B performance work |

**Why NetBSD?**  The reference port (`advfs-netbsd/src`, branch `advfs-2`) was
already partially de-CFS'd for NetBSD.  The VFS/VOP API is clean and
well-documented.  The codebase is small enough to audit fully before
submission.

---

## 2. The Agent Hierarchy

Seven roles operate on this codebase.  Each has a distinct scope and a clear
ownership boundary.  Overlapping scope causes merge conflicts and review
failures.

```
Human
  │  architecture decisions, merge approvals, scope changes
  │
  ├── Scheduler agent
  │     reads agents/tasks/*.json, surfaces decisions
  │     runs: make dashboard (scripts/scheduler.py)
  │
  ├── Policeman agent
  │     runs after every dev/lib/test agent commit batch
  │     checks process and conventions — NOT code correctness
  │     produces: APPROVED or REJECTED + violation codes (F1, F2, ...)
  │
  ├── Reviewer agent
  │     runs after policeman APPROVED
  │     checks code correctness and kernel safety
  │     produces: APPROVED or REJECTED + issue codes (R1, R2, ...)
  │
  ├── Sanitizer agent
  │     runs dual compiler pass: ASan+UBSan build, LSan build
  │     any new sanitizer output not on main is a NEEDS CHANGES finding
  │
  ├── Doc agent
  │     owns blog/posts/ and docs/ exclusively
  │     always runs in parallel — never touches production code or tests
  │
  ├── Lib agent
  │     owns lib/advfs/ and lib/userspace/ exclusively
  │     one change at a time; full pipeline required after each change
  │     all other agents pull from lib, never write to it
  │
  ├── Test agent
  │     owns tests/ exclusively
  │     writes tests before code ships (task description → test)
  │     writes regression tests after each reviewer finding
  │     takes input from reviewer and sanitizer reports
  │     never touches production code (tools/, sys/, lib/)
  │
  └── Dev agents  (one active at a time)
        SpecAgent    — include/advfs/ headers and validators
        mkfsAgent    — tools/mkfs/
        ToolsAgent   — tools/advfsdb/, tools/fsck/, tools/advfs-replay/
        KernelAgent  — sys/advfs/
        Never touches lib/ or tests/ — those belong to lib-agent/test-agent
```

### What the policeman checks (process and conventions)

| Code | Check |
|------|-------|
| F1 | New binary present in .gitignore |
| F2 | New tool wired into root Makefile SUBDIRS and scripts/qa.sh |
| F3 | Makefile.netbsd present for every new tool |
| F4 | agents/tasks/*.json entry exists for the work |
| F5 | No acceptance tests that exit 77 (stub / not implemented) |

The policeman does not read code.  It applies this checklist to every
branch before the reviewer sees it.  A rejected branch goes back to the
originating agent; the agent fixes the violations in a follow-up commit.

### What the reviewer checks (correctness)

The reviewer reads the code and verifies:

- On-disk struct fields match `bs_ods.h` field by field
- Every disk read goes through `advfs_*_validate()` before field access
- No `malloc`/`free` in `lib/` or `sys/advfs/` — only `kmem_alloc`/`kmem_free`
- No hardcoded `/tmp` paths in production code
- No stack allocations larger than 256 bytes in kernel-portable code
- Kernel code compiles on NetBSD 10.1 without warnings (`-Werror`)
- FTX locking order is not violated (see `docs/40_design/ftx_transactions.md`)

Full checklist: `docs/50_validation/code_review_checklist.md`

### What the human decides

The human does not read individual lines of code.  The human reads the
policeman and reviewer summary tables and decides:

- Is this the right approach for the project?
- Does this belong in scope now, or is it premature?
- Is the branch ready to merge to `main`?

No branch merges to `main` without human approval.

---

## 3. Parallel Agent Guidance

The right amount of parallelism depends on where the project is.

### The rule

```
Day 1 rule: run as many dev agents as you have terminals.
Day 2 rule: run one dev agent at a time. Run oversight agents in parallel
            with each other and with the active dev agent.
```

This is not theoretical.  Early in the project, three parallel dev agents
produced six tools, fifteen docs, and five blog posts in one session.  Later,
three parallel dev agents produced a branch committed to the wrong target,
five files silently staged from an unrelated context, and a partial refactor
that reported success while leaving two of three targets untouched.  The tasks
crossed the threshold where they interact.  Above that threshold, parallel dev
agents produce interference, not leverage.

### When to run agents in parallel (safe)

- **Policeman + Reviewer** reviewing the same branch simultaneously — they
  read the same diff and produce independent reports; no overlap possible
- **Sanitizer** running while the dev agent works on the next branch — the
  sanitizer only reads; it never writes
- **Doc agent** always runs in parallel — it owns `docs/` and `blog/` and
  never touches production code, lib/, or tests/
- **Test agent** writing tests for already-merged code while the dev agent
  works on the next feature — as long as the test agent's branch is based on
  `main` and the dev agent's branch is also based on `main`, there is no
  overlap

### When NOT to run agents in parallel (dangerous)

- Two dev agents touching overlapping files — any file modified by both
  agents causes a merge conflict at minimum and silent semantic corruption at
  worst
- **Lib agent + dev agent** both modifying `tools/` — the lib agent's
  refactoring changes tool code; if the dev agent is also changing that code,
  both sets of changes are valid independently and incompatible together
- Any two agents on branches that share a common file — check before
  launching; if in doubt, serialize

### How to check for overlap before launching

```bash
# Find files changed on branch A
git diff main..branch-a --name-only

# Find files changed on branch B
git diff main..branch-b --name-only

# If any file appears in both lists, do not run A and B in parallel
```

---

## 4. Rules Every Agent Must Follow

These rules are non-negotiable.  A branch that violates them will be rejected
by the policeman before the reviewer ever sees it.

### Before every commit

```bash
git branch --show-current          # confirm you are on the right branch
make qa                            # must be 9/9
```

The branch check is not optional.  Each shell invocation gets a fresh
environment.  A `git checkout -b my-branch` in one Bash call does not persist
to the next call.  Run `git branch --show-current` immediately before every
`git add` and `git commit`.  If it does not print your branch, stop and
switch.

If `make qa` fails, fix it before committing.  Do not use `--no-verify`.

### Commit format

```
component: short description (72 chars max)
```

One logical change per commit.  Do not bundle unrelated changes.  Do not
commit files that are not part of your stated task — check `git status` and
`git diff --cached` before committing to verify the staging area contains only
your intended changes.

### Scope discipline

- Never touch files outside the scope stated in your task JSON
- Never define or copy a struct from `include/advfs/ods.h` into another file
- Never use `malloc`/`free` in `lib/` code (see §5)
- Never hardcode `/tmp` paths in production code
- Never commit to `main` — always use a feature branch
- **Lib agent only:** touch `lib/`
- **Test agent only:** touch `tests/`
- **Dev agents:** touch your assigned tool; never touch `lib/` or `tests/`

### When adding a new tool

Every new tool directory requires all of the following:

| Required | File / action |
|----------|---------------|
| Build | Add to root `Makefile` `SUBDIRS` |
| QA | Add build + test steps to `scripts/qa.sh` |
| NetBSD | Add `Makefile.netbsd` (uses `bsd.prog.mk`) |
| Binary | Add compiled binary to `.gitignore` |
| Tracking | Add `agents/tasks/<tool_task>.json` |
| Tests | Implement acceptance tests — exit 0, not 77 |

A tool not wired into `qa.sh` is invisible to every future health check.
This is the single most common review failure (policeman F2).

---

## 5. The lib/ Contract

`lib/advfs/` contains code shared between userspace tools and the kernel
module.  It must be **kernel-portable** at all times.

### What lib/ code must never do

| Forbidden | Reason |
|-----------|--------|
| `#include <stdlib.h>`, `malloc()`, `free()` | Not available in kernel context |
| `#include <stdio.h>`, `printf()`, `fprintf()` | Not available in kernel context |
| Global mutable state | Not safe under concurrent kernel operation |
| `read()`, `pread()`, `write()`, `pwrite()` | Direct I/O bypasses the seam |
| Stack allocations > 256 bytes | Kernel stacks are 8 KiB; one function cannot use it all |
| VLAs | Unbounded stack; prohibited by `-Wvla` in kernel builds |
| Hardcoded block device paths | Tools must be path-agnostic |

The 256-byte stack rule is not conservative — it is exact.  The kernel module
will call lib functions from within VOP handlers with other frames already on
the stack.  A single 8 KiB `advfs_bmt_page_t` local variable in a lib
function exhausts the entire kernel stack budget.  Pass large buffers as
parameters from caller-owned storage.

### The I/O seam

All disk access in `lib/` goes through `advfs_io_ops_t`
(defined in `include/advfs/advfs_io.h`):

```c
typedef struct advfs_io_ops {
    int (*read) (void *ctx, uint64_t off, void *buf, size_t len);
    int (*write)(void *ctx, uint64_t off, const void *buf, size_t len);
    int (*flush)(void *ctx);
    void *ctx;
} advfs_io_ops_t;
```

- Kernel backend: `lib/kernel/advfs_io_netbsd.c` — wraps `bread()`/`bwrite()`
- Userspace backend: `lib/userspace/advfs_io_posix.c` — wraps `pread()`/`pwrite()`
- Test backend: memory-backed buffer injected by unit tests

`write` and `flush` may be NULL for read-only contexts.  Every caller checks
for NULL before writing.  Never call `pread()`/`pwrite()` directly in lib/
code — always go through the ops pointer.

### What lib/ code may do

- Include `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`
- Call `advfs_*_validate()` functions from `include/advfs/ods_validate.h`
- Call `advfs_io_ops_t` read/write via the ops pointer
- Use stack allocation for structures ≤ 256 bytes

---

## 6. Review Pipeline

Every branch follows this pipeline before merging to `main`:

```
Agent commits to branch
          │
          ▼
  make qa  (9/9)         ← agent self-check before requesting review
          │
          ▼
  Policeman review       ← checks process: F1–F5 checklist
          │
     APPROVED?
     ├── NO  → agent fixes violations, re-runs make qa, re-requests review
     └── YES ↓
          │
          ▼
  Reviewer review        ← checks correctness: on-disk layout, locking, safety
  [Sanitizer runs        ← concurrent with reviewer; any new output = FAIL]
          │
     APPROVED?
     ├── NO  → agent fixes issues, re-runs make qa, re-requests review
     └── YES ↓
          │
          ▼
  Human merge decision   ← architecture fit, scope, timing
          │
          ▼
  git merge → main
          │
          ▼
  make qa on main        ← must be 9/9 before any new agent starts
```

None of these roles is redundant.  The agent cannot review itself.  The tests
cannot check conventions.  The policeman cannot evaluate correctness.  The
human cannot read every line but doesn't need to — that is what the pipeline
is for.

---

## 7. Roadmap Summary

### Stage 0 — On-disk format headers (DONE)

All `include/advfs/` headers extracted from `bs_ods.h`, validated, and
confirmed correct against reference images.

### Stage 1 — mkfs (DONE)

`mkfs_advfs` creates a valid AdvFS image that `advfsdb verify` accepts.
`make qa` 9/9 green.

### Stage 2 — advfsdb (DONE)

`advfsdb` navigates domain root, volumes, BMT, tag directory, fileset entries.
`verify`, `tag`, `ls`, `dir` commands implemented.

### Stage 3 — fsck and replay (IN PROGRESS)

`replay_stage1_gate` done.  `tools_stage3_gate` blocked on crash-injection
test.  `fsck_advfs --repair` is the same as `-y`.

Stage 3 gate: `advfs-replay <image> replay` brings a dirty image to clean state;
`fsck_advfs` exits 0; `fuzz_replay` passes 10 000 iterations.

### Stage 4 — Kernel module (BLOCKED — awaits Stage 3 gate)

`sys/advfs/` VFS/VOP for NetBSD 10.1.  Read-only mount first (Stage 4a),
then full read-write (Stage 4b).

---

## 8. Key Files to Read Before Starting Any Task

| File | What it tells you |
|------|-------------------|
| `CLAUDE.md` | Project rules — non-negotiable, enforced by the policeman |
| `include/advfs/ods.h` | Ground truth for all on-disk structures and constants |
| `include/advfs/ods_validate.h` | Validation functions — call these on every disk read |
| `docs/10_ods/on_disk_layout.md` | Block layout, structure locations, page geometry |
| `agents/tasks/<your_task>.json` | Your acceptance criteria — start here after CLAUDE.md |
| `docs/30_netbsd_port/port_design.md` | Tru64 → NetBSD API mapping, locking hierarchy |
| `docs/40_design/ftx_transactions.md` | FTX journal design — required before touching log code |
| `docs/50_validation/code_review_checklist.md` | What the reviewer checks — know it before you write |

### Confirming the baseline before you start

```bash
git checkout main
make qa                 # must be 9/9 before you branch
git checkout -b <your-branch>
git branch --show-current   # confirm — do this again before every commit
```

---

## 9. Quick Reference — Common Mistakes

**Not wiring the new tool into qa.sh (F2).**  Most common, most damaging.
A tool not in `qa.sh` is invisible to every future health check.  Add a
`build_tool` entry to STEP 1 and a test entry to STEP 6.

**Committing to the wrong branch.**  Branch state does not persist between
shell invocations.  Run `git branch --show-current` before every commit.
Verify `git status` and `git diff --cached` show only your intended files.

**Staging area contamination.**  Other agents' unstaged changes accumulate
in the git index.  Run `git diff --cached` before committing.  If files you
did not touch appear in the diff, run `git restore --staged <file>` to
unstage them before committing.

**8 KiB stack frames in lib/ code.**  `advfs_bmt_page_t` is 8192 bytes.
Declaring it as a local variable in any lib/ function is a kernel stack
overflow.  Pass page buffers as parameters.  Maximum local variable total:
256 bytes.

**bCnt/xCnt not validated before use.**  Any on-disk integer used as a size
or index must be bounds-checked before the first dereference.  The reviewer
will find it.  The kernel will not warn you; it will read garbage.

**Not adding Makefile.netbsd (F3).**  Copy from any existing tool; update
`PROG`, `SRCS`, `MAN`.

**Stub acceptance tests that exit 77 (F5).**  Zero coverage.  Implement the
tests before marking the task done.

**Using the wrong block size constant.**  `ADVFS_PGSZ = 8192` (AdvFS page).
`ADVFS_BS_BLKSIZE = 512` (sector).  BMT block addresses are in ADVFS pages.

---

## 10. The Deadlock Incident (2026-03-08)

On 2026-03-08, two agents edited `tests/unit/test_lib.c` simultaneously for
thirty minutes without making progress.

**What happened:**

The lib-agent had just changed `advfs_bmt_walk_chain` to require a caller-
supplied page buffer (`pg_buf` parameter) to eliminate the 8 KiB stack
allocation (reviewer finding R2).  It needed `test_lib.c` updated to match
the new signature so `make qa` would pass.

The test-agent, working in parallel, was writing new unit tests for the same
function.  It needed `lib/advfs/advfs_bmt.c` to be stable — committed and
not under active change — to know what the API contract was.

Neither agent could proceed.  Each was blocked waiting for the other's file
to settle.  Both modified `test_lib.c` in successive commits.  Neither
modification was compatible with the other.  The branch diverged.

**Resolution:**

Hard file ownership boundaries (see §3).  The lib-agent owns `lib/`.  The
test-agent owns `tests/` and `scripts/qa.sh`.  Neither agent may touch the
other's files regardless of how convenient it would be.

The TDD workflow (see `agents/TEST_AGENT.md §TDD Workflow`) prevents
recurrence: the test-agent writes tests against the function signature in
`include/advfs/` headers before the implementation exists.  The lib-agent
reads the failing tests as its specification.  File ownership never
overlaps because the spec (headers), the tests, and the implementation are
each in separate directories owned by separate agents.

**Lesson:**

Shared mutable state between agents requires a conflict resolution protocol.
File ownership is that protocol.  If two agents need to modify the same file
to make progress, that is a design smell — the work should be split so that
each agent owns its half.  If the split cannot be made clean, escalate to the
orchestrator before starting work.

**Policeman enforcement:**

The policeman now checks file ownership on every branch (F6 violation code).
A commit that modifies files outside the committing agent's ownership domain
is rejected without review.

---

*This handbook is a living document.  Add new mistakes to §9 when found.
Add new agent roles to §2 when introduced.  Add new incidents to §10.
It is subject to the same review pipeline as code.*
