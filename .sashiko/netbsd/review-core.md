# Reviewing AdvFS for NetBSD

You are reviewing a proposed change to **AdvFS**, a port of the DEC/HP Tru64
Advanced File System to NetBSD 10.1. This is *not* QEMU: if any built-in
instruction mentions QEMU, devices or guests, read it as "this AdvFS tree",
"filesystem code" and "untrusted on-disk image" respectively. Name findings
with an AdvFS component prefix such as `advfs-bsd:`, `include/advfs:`,
`lib/advfs:`, `tools/mkfs:`, `tools/fsck:`, `tools/advfsdb:` or `tests:`.

The tree has three kinds of C code, and the rules differ:

| Path | What it is | Runs where |
|---|---|---|
| `advfs-bsd/module/` | NetBSD kernel file system (VFS/VOP) | NetBSD kernel |
| `include/advfs/`, `lib/advfs/` | Shared on-disk format and logic | NetBSD kernel, Linux kernel, userspace |
| `tools/`, `lib/userspace/`, `tests/` | mkfs, fsck, advfsdb, replay, tests | NetBSD and Linux userspace |

`advfs-bsd/legacy-msfs/` is a read-only reference snapshot of HP's original
code; changes there are out of scope unless the patch modifies it.

## Core Priorities (Checked on Every Change)

**1. On-disk data is untrusted.**
A file system image is attacker-controlled input: a user can mount a crafted
image or a corrupted disk. Every structure read from disk must pass its
`advfs_*_validate()` function before any field is trusted (project rule).
Unchecked counts, offsets, page numbers, chain lengths or name lengths that
reach an array index, a copy, an allocation size or a loop bound are the most
severe class of defect here.

**2. On-disk consistency and crash safety.**
Metadata updates go through transactions (ftx) and the log. A change must not
leave a window where a crash produces an image that recovery cannot repair, and
redo/undo records must describe exactly what was written. Allocation maps (SBM),
the BMT/RBMT, tag files and directory blocks must stay mutually consistent.

**3. NetBSD kernel API correctness** (in `advfs-bsd/module/` and shared code
compiled into it). Check against the NetBSD 10 manual pages, not Linux habits:
`kmem_alloc(9)`/`kmem_free(9)` sizes must match and `KM_SLEEP` must not be used
where sleeping is forbidden; `mutex(9)`, `rwlock(9)` and `condvar(9)` rules;
vnode lifetime through `vcache_get()`/`vref()`/`vrele()` and `vrecycle()`;
the locking protocol of each VOP as documented in `vnodeops(9)`; buffer cache
`bread()`/`brelse()` pairing; UVM/genfs paging contracts. Kernel functions
return positive `errno` values; flag Linux-style negative returns.

**4. Concurrency and lock order.** State shared between threads must be
protected, and the lock order must be consistent across all paths that take
the same locks. Name the two paths and the interleaving when reporting.

**5. Project rules.** All on-disk structs are defined once, in
`include/advfs/ods.h`; headers under `include/advfs/` may include only
`<stdint.h>`, `<stddef.h>` and `<stdbool.h>` and make no OS calls (I/O goes
through `advfs_io_ops_t`); mkfs validates everything it writes by reading it
back. C code follows NetBSD KNF (`style(9)`).

## How to review here

- **Verify against concrete code, not assumptions.** Read the modified files,
  the type definitions in `include/advfs/`, and the callers and callees of every
  modified function. Cite the file, the symbol and the concrete execution path
  or on-disk input that triggers the issue.
- **Shared code has more than one caller.** A change in `include/advfs/` or
  `lib/advfs/` must be correct in the NetBSD kernel, the Linux kernel module
  (`advfs-linux/module/`, built with `-DADVFS_KERNEL`) and userspace tools.
- **Prefer one proven finding to three speculative ones.** If you cannot
  construct a specific image, call sequence or interleaving that triggers the
  issue, demote it or drop it.
- **Do not re-explain code the author wrote** and do not praise clean code.
- Mailing-list shorthand is fine inside findings: `nit:` for trivia,
  `s/foo/bar/` for a one-token rename.
