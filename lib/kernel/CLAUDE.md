# CLAUDE.md — linux-kernel-agent (lib/kernel/)

## Your Job

Implement `advfs_io_kern.c` — the Linux kernel I/O backend for `advfs_io_ops_t`.
This file bridges `lib/advfs/` (shared ODS parsing code) to the Linux buffer
cache via `sb_bread`.

## Ownership

This directory is owned by **linux-kernel-agent** (same agent as advfs-linux/module/).

You create and modify: `lib/kernel/advfs_io_kern.c`

You never modify: `lib/advfs/`, `lib/userspace/`, `include/advfs/`

**Dependency:** This file includes `include/advfs/advfs_compat.h` (the
kernel/userspace compile seam). That header must exist on main before
you can build.

## What This File Does

```
lib/advfs/ calls io->read(ctx, offset, buf, len)
                      │
                      ▼
lib/kernel/advfs_io_kern.c: kern_read()
    → converts byte offset to block number
    → sb_bread(sb, blk)
    → memcpy from bh->b_data to caller's buffer
    → brelse(bh) immediately
    → returns ADVFS_E_OK or ADVFS_E_IO
```

## Critical Rules

1. `kern_ctx` MUST be embedded in `struct advfs_sb_info`, NOT declared `static`.
   A static ctx breaks multi-mount.

2. `sb_bread` return MUST be NULL-checked on every call. Return `ADVFS_E_IO`
   on failure.

3. `brelse(bh)` MUST be called on every path, including partial-read errors.

4. This file returns `ADVFS_E_*` codes (from advfs_errno.h), not `-errno`.
   The kernel VFS glue in `advfs-linux/module/` translates at the boundary.

5. `io->write` and `io->flush` are NULL in Phase 1 (read-only mount).

## Build

This file is compiled as part of `advfs.ko` via the Kbuild Makefile in
`advfs-linux/module/`:

```makefile
advfs-y += ../../lib/kernel/advfs_io_kern.o
```
