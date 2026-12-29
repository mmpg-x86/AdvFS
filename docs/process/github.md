# AdvFS GitHub maintenance

## Backlog

[Twenty proposed issues](backlog.tsv) follow the
[roadmap](../40_design/linux_production_roadmap.md). No dates are implied.
Start with the known write-path issue, HP replay checks and space allocation.
Keep v5 paused. Defer NetBSD until Linux is ready for upstream review.

Preview with `python3 scripts/github-backlog.py`. After reviewing the titles
against the live issue list, the maintainer can run
`python3 scripts/github-backlog.py --apply` with GitHub CLI authenticated
as mmpg-x86. This creates three milestones and files missing issues.
It checks open and closed titles, skips exact matches and never edits
existing issues. Review renamed items manually before rerunning.
See the [release policy](release-policy.md) for evidence requirements.

## Branch review on 2026-12-28 UTC

[Inventory](branches.tsv) records 182 remote branches at main `29577af`.
55 tips including main are in its history. Of the remaining 127, 115 are
reachable from another tip and 12 are independent. Ancestry cannot establish
whether a change was reapplied in a different commit. No deletion is proposed.

| Independent branches | Disposition |
|---|---|
| kernel/v5-attributes, m/v5-features | Preserve both kernel histories while v5 is paused |
| tools/v5-log-proof, m/xfstests-v5 | Preserve tools and validation history with the kernel work |
| wip/tru64-space | Review before resuming allocation work |
| m/tru64-log-format, m/tru64-log-write, m/tru64-metadump-2, m/tru64-mkfs | Compare with PRs 59–63 before considering cleanup |
| m/corpus, tools/metadump-view, claude/project-thread-uuhbs9 | Review fixtures, metadata tooling and saved-input changes individually |

The v5 column marks 95 unmerged branches named for v5 or log5. Keep the
whole snapshot, including dependencies with other names. A TSV alone cannot
restore Git objects. From a full clone with current remote refs, create and
verify an offline archive before any branch cleanup.

```sh
git bundle create ../AdvFS.bundle --remotes=origin
git bundle verify ../AdvFS.bundle
git bundle list-heads ../AdvFS.bundle
```

Store the bundle and its checksum independently. To recover without changing
existing branches, run the following in a new empty Git repository.

```sh
git fetch ../AdvFS.bundle 'refs/remotes/origin/*:refs/heads/archive/*'
git fsck --full
```
