# False Positive Prevention Guide

## Core principle

**If you cannot prove an issue exists with concrete evidence from this
codebase, do not report it.**

Evidence means code you have read: name the function, the on-disk field or
lock, and the concrete execution path that reaches it. Proving a path is
*structurally possible* is enough: an unvalidated on-disk length reaching a
copy is a bug even if no image in the test suite carries that length yet.

## Patterns that produce false positives here

### 1. Speculation without a scenario
If you cannot construct a specific image, call sequence or interleaving that
triggers the issue, demote it to `Low` or drop it. "This field is not
validated" is not a finding until you show the read path that skips
`advfs_*_validate()` and the memory or state the bad value then reaches.

### 2. Assuming validation happens elsewhere
Do not dismiss a defect by assuming a caller validated the structure. Go read
the caller and name the validate call. The reverse also holds: do not report a
missing check when a validate function you have read already rules it out.

### 3. Applying the wrong kernel's rules
`advfs-bsd/module/` is NetBSD code; `advfs-linux/module/` is Linux code; shared
code in `include/advfs/` and `lib/advfs/` is built for both and for userspace.
Do not report Linux API expectations (negative errno, `kmalloc`, `struct inode`)
against NetBSD code, or the other way round.

### 4. Style-only issues
KNF formatting is `Low` at most and never escalates without a functional
consequence.

### 5. Pre-existing issues
If the problem existed before this commit, mark `preexisting: true`. Never mark
an issue in unchanged code, or one merely moved by a refactor, as
`preexisting: false`. Check the parent revision (`Baseline SHA`) when in doubt.

### 6. The reference snapshot
`advfs-bsd/legacy-msfs/` is HP's original code kept for reference. Do not
report its pre-existing problems unless the patch modifies that code.

### 7. Patch series
If a concern on patch `k` is completed later in the series, inspect the
`Series End Commit` and discard the concern.

## Before you report

1. Which function, in which file, contains the defect?
2. What concrete input, image or sequence triggers it?
3. What is the observable consequence?
4. What code did you read that rules out the obvious reason this would be safe?
5. In a series, does the defect still exist at the `Series End Commit`?
