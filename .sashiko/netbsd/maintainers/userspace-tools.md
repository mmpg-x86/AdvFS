+++
title = "AdvFS Userspace Tools and Tests"
paths = [
    "tools/",
    "lib/userspace/",
    "tests/",
]
+++

# Userspace tools and tests

`mkfs`, `fsck`, `advfsdb` and the replay tools build on both NetBSD and Linux
(`Makefile` with GNU make, `Makefile.netbsd` with `bsd.prog.mk`).

- Portable C99 plus POSIX.1-2008 only; no Linux-only or NetBSD-only APIs
  without a guard. Builds use `-Werror`, so new warnings break the build.
- `fsck` and `advfs_replay` read damaged images by design: validate before use
  exactly as the kernel does, and never "repair" a field into an invalid state.
- `mkfs` reads back and validates every structure it writes.
- Tests fail loudly: a test that cannot find its fixture fails rather than
  passing or silently skipping.
