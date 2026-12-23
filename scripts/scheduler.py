#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# scripts/scheduler.py -- AdvFS Port Task Dashboard
#
# Reads all agents/tasks/*.json and prints a live ASCII dashboard then exits.
# Run from the repo root: python3 scripts/scheduler.py
#
# No external dependencies beyond Python stdlib.

import json
import os
import subprocess
import sys
from pathlib import Path

# ------------------------------------------------------------------ #
# Locate repo root (script lives in scripts/, tasks in agents/tasks/) #
# ------------------------------------------------------------------ #
SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
TASKS_DIR = REPO_ROOT / "agents" / "tasks"
QA_CACHE = SCRIPT_DIR / ".qa_last_result"


def load_tasks():
    tasks = []
    for path in sorted(TASKS_DIR.glob("*.json")):
        try:
            with open(path, "r") as f:
                data = json.load(f)
        except (json.JSONDecodeError, OSError) as exc:
            print(f"  warning: could not read {path}: {exc}", file=sys.stderr)
            continue

        task = {
            "id": data.get("id", path.stem),
            "title": data.get("title", data.get("name", "(no title)")),
            "status": data.get("status", "open").lower(),
            "branch": data.get("branch", "-"),
            # handle both spellings
            "blocked_by": data.get("blocked_by", data.get("blockedBy", [])),
        }
        tasks.append(task)
    return tasks


def status_upper(s):
    mapping = {
        "done": "DONE",
        "open": "OPEN",
        "blocked": "BLOCKED",
        "in_progress": "IN_PROGRESS",
        "ready": "OPEN",      # treat "ready" as open
    }
    return mapping.get(s.lower(), s.upper())


def get_git_branches():
    """Return list of (branch_name, short_hash) tuples for local branches."""
    result = subprocess.run(
        ["git", "branch", "--format=%(refname:short)"],
        capture_output=True,
        text=True,
        cwd=str(REPO_ROOT),
    )
    if result.returncode != 0:
        return []

    branches = []
    for line in result.stdout.splitlines():
        branch = line.strip()
        if not branch:
            continue
        log_result = subprocess.run(
            ["git", "log", "--oneline", "-1", branch],
            capture_output=True,
            text=True,
            cwd=str(REPO_ROOT),
        )
        if log_result.returncode == 0 and log_result.stdout.strip():
            short_hash = log_result.stdout.strip().split()[0]
        else:
            short_hash = "???????"
        branches.append((branch, short_hash))
    return branches


def check_stashes():
    result = subprocess.run(
        ['git', 'stash', 'list'],
        capture_output=True, text=True, cwd=str(REPO_ROOT)
    )
    stashes = [l for l in result.stdout.strip().splitlines() if l]
    return stashes


def read_qa_cache():
    if QA_CACHE.exists():
        try:
            return QA_CACHE.read_text().strip()
        except OSError:
            pass
    return None


def compute_ready_and_blocked(tasks):
    """
    Ready: status is open/in_progress AND all blocked_by ids are "done".
    Blocked: status is "blocked" OR (status open/in_progress AND some blocker is not done).
    """
    done_ids = {t["id"] for t in tasks if t["status"] in ("done",)}

    ready = []
    blocked = []

    for task in tasks:
        st = task["status"]
        blockers = task["blocked_by"]

        if st == "done":
            continue

        unresolved = [b for b in blockers if b not in done_ids]

        if st in ("open", "in_progress", "ready"):
            if not unresolved:
                ready.append((task["id"], task["title"]))
            else:
                blocked.append((task["id"], task["title"], unresolved))
        elif st == "blocked":
            blocked.append((task["id"], task["title"], unresolved))

    return ready, blocked


# ------------------------------------------------------------------ #
# Formatting helpers                                                   #
# ------------------------------------------------------------------ #
WIDE = 79

def rule(char="═"):
    return char * WIDE


def thin_rule(char="─"):
    return char * WIDE


def trunc(s, n):
    if len(s) > n:
        return s[:n - 1] + "…"
    return s


def print_dashboard():
    tasks = load_tasks()
    branches = get_git_branches()
    qa_cache = read_qa_cache()
    stashes = check_stashes()
    ready, blocked_list = compute_ready_and_blocked(tasks)

    # Header
    print()
    print("AdvFS Port — Task Dashboard")
    print(rule())
    print()

    # Task table
    col_id = 24
    col_title = 32
    col_status = 12
    col_branch = 0  # remainder

    header = (
        f" {'ID':<{col_id}} {'Title':<{col_title}} {'Status':<{col_status}} Branch"
    )
    print(header)
    print(" " + thin_rule("─")[: len(header) - 1])

    for task in tasks:
        tid = trunc(task["id"], col_id)
        title = trunc(task["title"], col_title)
        st = status_upper(task["status"])
        branch = task["branch"] if task["branch"] else "-"
        branch = trunc(branch, 30)
        print(f" {tid:<{col_id}} {title:<{col_title}} {st:<{col_status}} {branch}")

    print()
    print(rule())

    # Git branches section
    print("Git branches:")
    if branches:
        for bname, bhash in branches:
            print(f"  {bname:<36} {bhash}")
    else:
        print("  (no local branches found)")
    print()

    # QA last result
    if qa_cache:
        print(f"QA last run: {qa_cache}  — run 'make qa' to refresh")
    else:
        print("QA last run: unknown — run 'make qa' to refresh")

    print(rule())

    # Ready / Blocked summary
    if ready:
        items = ", ".join(f"{tid}" for tid, _ in ready)
        for tid, title in ready:
            print(f"Ready to start:   {tid} ({trunc(title, 50)})")
    else:
        print("Ready to start:   (none)")

    if blocked_list:
        for tid, title, unresolved in blocked_list:
            blockers_str = ", ".join(unresolved) if unresolved else "see task"
            print(f"Blocked:          {tid} (blocked by: {blockers_str})")
    else:
        print("Blocked:          (none)")

    if stashes:
        print(f"\n⚠  STASH WARNING: {len(stashes)} accumulated stash(es)")
        print(f"   Stashes can cause silent file pollution across branches")
        for s in stashes[:3]:
            print(f"   {s}")
        if len(stashes) > 3:
            print(f"   ... and {len(stashes)-3} more")

    print(rule())
    print()


def print_json():
    tasks = load_tasks()
    stashes = check_stashes()
    ready, blocked_list = compute_ready_and_blocked(tasks)

    summary = {
        "tasks": [
            {"id": t["id"], "status": t["status"], "branch": t["branch"]}
            for t in tasks
        ],
        "ready": [tid for tid, _ in ready],
        "blocked": [tid for tid, _, _ in blocked_list],
        "stash_warning": stashes,
    }
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    if "--json" in sys.argv:
        print_json()
    else:
        print_dashboard()
