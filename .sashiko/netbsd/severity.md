# Severity Levels

Assign a severity to every finding. `Critical` is reserved for catastrophic
failures; `High` means severe functional breakage on realistic use. Use
`Medium` as the default for real functional defects and `Low` for defensive
hardening, rare edge cases and hygiene.

AdvFS reads attacker-controllable disk images in the kernel and stores users'
data. Calibrate against *those* consequences, not theoretical perfection.

## Calibrating the level (reason before you label)

State this reasoning at the start of `severity_explanation`.

- **Blast radius and irreversibility**: kernel memory corruption from a crafted
  image, or silent corruption of data or metadata on disk, is catastrophic; a
  wrong value in a debugging tool's output is contained.
- **Likelihood and preconditions**: name the concrete path and preconditions.
  Escalate for on-disk input only when a crafted or corrupted image can actually
  reach the code. A narrow race window lowers the severity.
- **Speculative findings**: if a finding rests on an unverified assumption,
  mark it speculative and cap it at `Medium`.

## Critical

- **Definition**: kernel memory corruption, information leak or panic
  reachable by mounting or using a crafted or corrupted image; or silent,
  persistent corruption of file data or metadata on a valid image.
- **Question to ask**: can a crafted image or ordinary use reach this, and does
  it corrupt kernel memory, leak it, panic, or destroy on-disk data?
- **Examples**:
    - An on-disk count, offset or page number used as an index, copy length or
      allocation size before `advfs_*_validate()` checks it.
    - A transaction that commits a log record which does not match the blocks
      written, so recovery replays the wrong data.
    - Use-after-free of a vnode, buffer or in-core metadata reachable from
      normal system calls.

## High

- **Definition**: major functional breakage on primary, realistic use: a valid
  image fails to mount or is misread, a common operation deadlocks, panics on a
  valid image, or leaks resources on a common path.
- **Examples**:
    - A lock-order inversion with a concrete interleaving between two VOPs.
    - `kmem_free()` with a size different from the `kmem_alloc()` size.
    - A VOP that returns with the vnode lock in the wrong state per
      `vnodeops(9)`.
    - `fsck` "repairing" a valid image into an invalid one.

## Medium

- **Definition**: contained bugs: leaks or wrong results on rare error paths,
  mishandled boundary values that are valid but unusual, wrong behavior in a
  secondary tool path.
- **Examples**:
    - A missing `brelse()` on an error path that needs an I/O error to reach.
    - advfsdb printing a wrong field for a rarely used record type.
    - Commit hygiene: a subject without a `component:` prefix, or a body that
      does not explain why a non-trivial change was made.

## Low

- **Definition**: defensive hardening, improbable edge cases, style and
  documentation.
- **Examples**:
    - KNF (`style(9)`) issues: brace placement, indentation, line length.
    - Stale comments or confusing names in the touched area.
    - Hardening where no realistic image or call sequence triggers a failure.
