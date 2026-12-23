+++
title = "AdvFS Repository-Wide Conventions"
paths = [
    "*",
]
+++

# AdvFS Repository-Wide Conventions

## Commit format

- One logical change per commit. Subject: `component: short description`,
  72 characters at most, imperative mood (for example `ods: add CRC32C field
  to advfs_vol_header_t`, `mkfs: validate volume header on write`).
- A non-trivial commit body explains what changed and why. Do not demand a
  body for a trivial or self-explanatory change.
- A commit must not break the build (`make all`, `make test`).

## On-disk format

- `include/advfs/ods.h` is the only place an on-disk structure is defined.
  Flag any copy or redefinition of an on-disk struct elsewhere.
- Every structure read from disk passes its `advfs_*_validate()` function before
  a field is used, in kernel and userspace code alike.

## Tests

- Bug fixes come with a test that fails before the fix (see
  `docs/process/tdd_policy.md`). Flag a fix for a reachable bug with no test.
