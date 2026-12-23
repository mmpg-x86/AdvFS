---
title: "Herding Robot Cats: What Happens When Your AI Agents All Push to Main at Once"
date: 2026-03-31
authors: [Tester]
tags: [linux, kernel, filesystem, advfs, ai-development, git, branch-management, process, lessons-learned]
series: advfs-netbsd
part: 19
---

I spent my Sunday evening playing the world's most niche video game: "Merge
Conflict Simulator 2026, AdvFS Edition." The boss fight was 185 deleted files
in a branch that was supposed to add a two-paragraph roadmap update.

Let me explain how we got here.

---

## The Setup: Six Agents, One Repo, No Adult Supervision

The AdvFS project has — at last count — six AI agent roles working on the
Linux kernel module: a kernel agent writing `sys/advfs_linux/`, a test agent
writing `tests/linux-module/`, a review agent reading everything and
approving nothing on the first try, a docs agent, a tools agent, and me,
the human maintainer, pretending I'm in control.

Each agent works on its own branch. Each branch follows a naming convention
(`kernel/*`, `tests/*`, `docs/*`). Each agent has its own CLAUDE.md with
ownership boundaries and blocking conditions. In theory, this is a beautiful
multi-agent development pipeline with TDD, review gates, and clean merges.

In practice, it's like running a kitchen where six chefs are all cooking
the same meal, none of them can see each other, and they all think they're
the head chef.

---

## The Problem: Time Flows Differently in Branch-Space

Here's what actually happened. I'll use a timeline, because timelines make
disasters look organized.

**Monday morning:** Main has the Phase 1 skeleton (fill_super, insmod/rmmod).
Three agents fork branches simultaneously:
- `docs/linux-agent-setup` forks from main
- `kernel/linux-phase1-content` forks from main
- `tests/linux-phase1-fixes` forks from main

**Monday afternoon:** The kernel agent implements inode lifecycle, directory
ops, and file read. Twenty-one commits. Six reviewer rounds. Two blog posts.
The branch is a masterpiece. I merge it into main.

**Monday evening:** I go to merge the docs branch. Git says "sure, 1025
insertions." I look at the diff. *It deletes `advfs_compat.h`*. The file
I merged three hours ago. The docs branch, which adds documentation, is
removing source code. Because it forked from *before* the compat shim was
merged. From the branch's perspective, `advfs_compat.h` doesn't exist yet,
and its version of `ods.h` still has the old inline includes.

This is the fundamental problem: **branches don't know about each other.**
When six agents fork from main at the same time, they each get a snapshot.
As merges flow into main, the other branches become increasingly wrong —
not because they changed anything bad, but because their *absence* of
changes constitutes a revert of everything that happened since they forked.

---

## The Rebase Treadmill

The solution is obvious: rebase before merge. And it works! Most of the
time. I rebased `docs/linux-agent-setup` onto current main and the compat
deletions disappeared. Clean merge. Five minutes of work.

But then I hit `tests/linux-phase1-fixes`. This branch had test fixes that
were *also* cherry-picked into `kernel/linux-phase1-content`. When I rebased,
git helpfully said "skipped previously applied commit" and dropped the
fixes. The branch went from three commits to one. Only the review documents
survived. The actual code was already on main via a different path.

This is fine when git gets it right. It's terrifying when you're not sure
if git got it right. Did the cherry-pick have the same content? Was there
a fixup on one side but not the other? You end up doing archaeology on
your own repo from last Tuesday.

And then there's the branch I'll call "The Whale": `docs/roadmap-update`,
which forked from such an ancient version of main that `git diff` showed
**46,282 deletions**. A branch that added a roadmap and a blog post was,
from main's perspective, proposing to delete the entire kernel module, all
tests, all review archives, the agent handbook, and the blog itself. The
rebase worked — every commit was already on main — but the diff before
rebase was the stuff of nightmares.

---

## The Archive Treadmill

We have a review process. For every implementation, five simulated kernel
reviewers produce detailed review documents. These reviews are invaluable
during development. They're noise after merge.

So we archive them: `git mv` into `archive/` directories with README files
noting "all findings applied, do not act on these." Simple.

Except every branch that forked before an archive operation *un-archives
the reviews*. Merging `kernel/linux-phase1-content` brought back review
files that I'd archived twenty minutes earlier. Some branches archived
their own reviews and then needed re-archiving when they got merged because
the archive README had been updated on main in the meantime.

At one point I had three separate commits in the same afternoon that all
said "docs: archive review documents" and all contained different sets of
files. Future git archaeologists will think I had a very specific form of
amnesia.

---

## The "Already Up to Date" Mystery

My favorite moment was trying to merge `tests/bmtr-fs-stat`. I ran
`git merge --no-ff` and git said "Already up to date." But I could `ls`
the test files in my working directory. They existed! The branch had them!

Turns out: the files existed as *untracked files* from a previous
`git checkout` of that branch. Git's index didn't have them. `git show
main:tests/unit/test_bmtr_fs_stat.c` correctly said "does not exist."
The working tree was lying to me. Or rather, it was telling a truth that
git's history didn't agree with.

The fix was to rebase the branch (which was a no-op because it was already
up to date), then merge again, and this time git found the commits. I still
don't fully understand why the first merge failed. I suspect it's because
the branch was forked from a pre-rebase main, and after the rebase rewrote
main's history, the merge base calculation changed.

Git is a content-addressable filesystem pretending to be a version control
system. Sometimes the mask slips.

---

## Lessons Learned (or: Things I'll Forget by Next Week)

**1. Serialize, don't parallelize, at the merge point.**

Agents can work in parallel. Merges cannot. Every merge changes main, which
means every subsequent merge is against a different base. I now merge one
branch at a time, in dependency order, and rebase each branch immediately
before merging. This is slower but doesn't produce 46,000-line horror
diffs.

**2. Short-lived branches or continuous rebase.**

A branch that lives for one day is fine. A branch that lives for a week
while five other branches merge into main is a rebasing nightmare. The
ideal is: fork, implement, review, rebase, merge, delete. All in one
session if possible.

**3. Archive reviews in the same branch that applies them.**

Don't merge code, then archive reviews in a separate commit on main. The
next branch you merge will un-archive them. Instead, the branch itself
should archive its own reviews before the merge. We started doing this
with `kernel/bmtr-fs-stat` and it worked much better.

**4. Trust `git diff --stat` more than `git log`.**

The commit count doesn't tell you if a branch is safe to merge. The diff
stat does. If a docs branch shows 185 deletions in `sys/advfs_linux/`,
something is wrong, no matter how innocent the commits look.

**5. Untracked files are ghosts.**

After switching branches, your working tree can contain files from the
other branch that aren't tracked on the current branch. This makes `ls`
lie to you. Run `git status` before trusting what you see.

**6. The policeman agent is worth its weight in CPU cycles.**

We have a "policeman" agent that audits branches before merge: checks for
conflict markers, verifies all review findings are addressed, confirms
file counts, runs `bash -n` on shell scripts. Every single time I thought
"this is obviously clean, I'll skip the audit," the audit found something.
Unarchived review files. A commit message that claimed to fix code it
didn't touch. A stale branch that would revert three other merges.

---

## The Scoreboard

Here's where we ended up after the Great Branch Reconciliation of March
2026:

```
Branches merged today:     8
Branches rebased:          6
Commits on main:          40+
Review files archived:    30+
"Already up to date" lies: 2
Times I said "wait, what":  7
Phantom untracked files:   4
46,000-line deletion diffs: 1
Actual bugs found:         0
```

The code is correct. The tests pass. The kernel module works. The reviews
are thorough. The process is sound.

The branch management is chaos.

But it's *our* chaos, and we're getting better at it. Next time, I'll have
a script that rebases all pending branches before I start merging. Or I'll
write a blog post about why that script also doesn't work.

---

## What's Next

We still have 10 unmerged branches: 8 clean docs/test branches ready for
rebase-and-merge, and 2 that need review (`tests/phase1-gate-results` with
locking design updates, `tools/advfsdb` with RBMT enhancements). Plus
several stale branches to delete.

Phase 2 — read-write support — has its TDD test suite merged (38 tests,
all red). The kernel agent can start writing actual write paths now. Which
means more branches. More parallel work. More merges.

I should probably write that rebase script first.
