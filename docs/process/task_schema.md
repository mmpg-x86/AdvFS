# Task JSON Schema

Every file under `agents/tasks/` is a JSON object describing one unit of work.
The scheduler reads these files to build the maintainer dashboard and detect
merge debt, pipeline bottlenecks, and unstarted work.

---

## Required fields

```json
{
  "id":           "string — unique, snake_case, matches filename stem",
  "title":        "string — one line description, ≤ 72 chars",
  "status":       "enum   — open | in-progress | done | blocked | abandoned",
  "owner":        "enum   — lib-agent | dev-agent | test-agent | doc-agent",
  "tdd_required": "bool   — true for all lib/ and tools/ changes",
  "blocked_by":   "array  — list of task IDs that must be done first",
  "acceptance":   "string — shell command that exits 0 when task is done",
  "stage":        "int    — roadmap stage this task belongs to (0–12)"
}
```

## Optional fields

```json
{
  "branch":      "string — git branch name (set when status → in-progress)",
  "reviewed_by": {
    "policeman":  "bool — POLICEMAN.md checklist passed",
    "reviewer":   "bool — REVIEWER.md deep review passed",
    "sanitizer":  "bool — ASan/UBSan/LSan build + tests passed"
  },
  "merged":      "bool   — true when branch has been merged to main",
  "notes":       "string — optional free-text context, caveats, links",
  "description": "string — extended description (multi-line ok)"
}
```

---

## Status lifecycle

```
open  →  in-progress  →  done  →  (merged to main)
                     ↘  blocked
                     ↘  abandoned
```

| Value         | Meaning                                                  |
|---------------|----------------------------------------------------------|
| `open`        | Not started. All deps may or may not be resolved.        |
| `in-progress` | Being actively worked. `branch` field must be set.       |
| `done`        | Acceptance test passes. Ready for review / merge.        |
| `blocked`     | Waiting on an external dependency not in `blocked_by`.   |
| `abandoned`   | Will not be done. Replaced by another task or descoped.  |

A task moves from `done` to **merged** when its branch lands on `main`.
The `merged` field is optional but the scheduler infers it from git history.

---

## Owner values

| Value         | Role                                                    |
|---------------|---------------------------------------------------------|
| `lib-agent`   | Works on `lib/advfs/` and `lib/userspace/`              |
| `dev-agent`   | Works on `tools/`, `sys/`, format changes               |
| `test-agent`  | Works on `tests/unit/`, `tests/integration/`            |
| `doc-agent`   | Works on `docs/`, `agents/`, process files              |

---

## TDD requirement

`tdd_required: true` means the task must be developed test-first:

1. Write a failing test that proves the feature/fix is absent.
2. Implement until the test passes.
3. `make qa` must show PASS before the task is marked `done`.

All `lib/` and `tools/` tasks require TDD. Documentation tasks do not.

---

## Reviewed_by checklist

Before a task can be merged, three sign-offs are expected:

| Sign-off      | What it means                                            |
|---------------|----------------------------------------------------------|
| `policeman`   | `agents/POLICEMAN.md` style/rules checklist passed       |
| `reviewer`    | `agents/REVIEWER.md` deep review passed (no R* findings) |
| `sanitizer`   | `make san-asan && make san-lsan` clean on the branch     |

A task without all three is merge-ready only with an explicit `notes` waiver.

---

## Stage values

| Stage | Description                          |
|-------|--------------------------------------|
| 0     | ODS headers (ods.h, validate, etc.)  |
| 1     | mkfs tool                            |
| 2     | advfsdb tool                         |
| 3     | fsck + advfs-replay tools            |
| 4     | NetBSD kernel module (ro then rw)    |
| 9     | FUSE driver (NetBSD puffs)           |
| 10    | NetBSD kernel module production      |
| 11    | Linux kernel module                  |
| 12    | Benchmarks vs ext4/XFS               |

---

## Minimal valid task (open, not yet started)

```json
{
  "id": "example_task",
  "title": "Example task title (≤72 chars)",
  "status": "open",
  "owner": "dev-agent",
  "tdd_required": true,
  "blocked_by": [],
  "acceptance": "make qa",
  "stage": 12
}
```

## Minimal in-progress task (branch set, deps resolved)

```json
{
  "id": "example_in_progress",
  "title": "Implement widget subsystem",
  "status": "in-progress",
  "owner": "lib-agent",
  "tdd_required": true,
  "blocked_by": ["example_task"],
  "acceptance": "make -C tests/unit test_widget",
  "stage": 3,
  "branch": "lib/widget-subsystem"
}
```

## Complete done task (ready to merge)

```json
{
  "id": "spec_001",
  "title": "Extract volume/domain on-disk structures from bs_ods.h",
  "status": "done",
  "owner": "dev-agent",
  "tdd_required": true,
  "blocked_by": [],
  "acceptance": "make check-headers && make -C tests/unit test_ods",
  "stage": 0,
  "branch": "spec/core-structs",
  "reviewed_by": {
    "policeman": true,
    "reviewer": true,
    "sanitizer": true
  },
  "merged": true
}
```

---

## Scheduler integration

`scripts/scheduler.py` reads every `agents/tasks/*.json` and:

1. **Merge debt**: tasks with `status=done`, a `branch` field, and that
   branch not yet merged to `main` → appears in the MERGE DEBT section.

2. **Bottleneck detection**: tasks with `status=in-progress` whose
   `blocked_by` chain is the longest → reported as pipeline bottleneck.

3. **Ready-to-start**: tasks with `status=open` whose entire `blocked_by`
   list is `done` → listed as immediately actionable.

Run the dashboard:

```sh
python3 scripts/scheduler.py        # human-readable dashboard
python3 scripts/scheduler.py --json # machine-readable JSON
```
