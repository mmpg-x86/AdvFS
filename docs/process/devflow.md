# Development Flow

How a change gets from an idea into `main`. This complements
[tdd_policy.md](tdd_policy.md) (tests first) and
[review_cycle.md](review_cycle.md) (agent review rounds).

## Requirements for every commit

1. **One logical change**, subject `component: short description`
   (72 characters at most), body explaining why for anything non-trivial.
2. **Builds and tests pass**: `make all test`; Linux module changes also build
   with `make -C advfs-linux/module` against the target kernel.
3. **A sashiko review.** Every commit that changes code is reviewed by
   [sashiko](https://github.com/sashiko-dev/sashiko) with the profile matching
   what it touches. A commit may be pushed only when each required profile has a
   report with no introduced Critical or High findings, or a recorded waiver.
4. **Never commit to `main`**; work on a branch (`kernel/*`, `bsd/*`,
   `linux/*`, `tools/*`, `tests/*`, `docs/*`). Only a human merges.

## sashiko profiles: Linux vs BSD

sashiko supports the Linux kernel natively but has no NetBSD profile. This
repository therefore runs it in two ways and picks one per commit from the paths
the commit changes:

| Paths changed | Profile | How sashiko runs |
|---|---|---|
| `advfs-linux/`, `lib/kernel/` | `linux` | `--project linux`: sashiko's kernel prompts, plus `.sashiko/linux-context.md` |
| `advfs-bsd/module/`, `tools/`, `lib/userspace/`, `tests/`, scripts, Makefiles | `bsd` | `--project qemu --prompts .sashiko/netbsd`: the generic C-project pipeline with this repo's NetBSD prompts, plus `.sashiko/bsd-context.md` |
| `include/advfs/`, `lib/advfs/` | both | Shared code is built into both kernels, so it gets both reviews |
| `docs/`, `blog/`, `planning/`, `agents/`, `*.md`, `advfs-bsd/legacy-msfs/` | none | No code review |

The `bsd` profile borrows sashiko's QEMU pipeline because it is the
non-kernel C workflow whose prompts can be replaced. A few built-in
instructions in that pipeline still mention QEMU; `.sashiko/bsd-context.md` and
`.sashiko/netbsd/review-core.md` tell the model to read them as AdvFS. The
NetBSD rules themselves (VOP locking, `kmem(9)`, vnode lifetime, positive
errno, KNF) live in `.sashiko/netbsd/`; extend them there as the kernel port
grows.

`scripts/sashiko-review.sh --classify <commit>` prints the profiles a commit
needs.

## Setup (once per clone)

```sh
cargo install sashiko          # sashiko 0.8 or later
make hooks                     # git config core.hooksPath .githooks
```

The default provider is the Claude Code CLI (`.sashiko/settings.toml`, your
Claude Code sign-in, no API key). For Codex use
`SASHIKO_SETTINGS=.sashiko/settings.codex-cli.toml`. sashiko sends the patch and
surrounding code to that provider.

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
   background. The report lands in `_localreviews/sashiko/`, which is
   gitignored. Reviews are keyed by `git patch-id`, so a rebase that does not
   change a commit's diff keeps its review. No reviews start during a rebase.
2. **pre-push hook** runs `scripts/sashiko-review.sh --check` on every commit
   being pushed and refuses the push if a required review is missing, failed,
   or has an introduced Critical/High finding.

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
  `scripts/sashiko-review.sh --waive <commit> <linux|bsd> "why"`. Waivers sit
  next to the reports in `_localreviews/sashiko/`.
- **Pre-existing bugs** that sashiko reports in touched code do not block a
  push; file them as issues.
- `SASHIKO_SKIP=1 git push` bypasses the gate in an emergency. Never use it for
  `main`.

## Merging

A branch is ready to merge when `make all test` passes on it, every commit
passes `scripts/sashiko-review.sh --check origin/main..<branch>`, and the
agent review rounds in [review_cycle.md](review_cycle.md) are clean. A human
merges.
