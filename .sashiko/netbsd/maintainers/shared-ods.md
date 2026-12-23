+++
title = "AdvFS Shared On-Disk Format and Library"
paths = [
    "include/advfs/",
    "lib/advfs/",
]
+++

# Shared on-disk format and library code

This code is compiled into the NetBSD kernel, the Linux kernel module
(`advfs-linux/module/`, with `-DADVFS_KERNEL`) and the userspace tools. A
change must be correct in all three.

- Headers under `include/advfs/` include only `<stdint.h>`, `<stddef.h>` and
  `<stdbool.h>`; they make no libc or kernel calls and must compile standalone
  with `cc -std=c99 -Wall -Wextra -pedantic`. I/O goes through
  `advfs_io_ops_t`.
- On-disk fields are little-endian; conversions go through the helpers in
  `ods_endian.h`. Flag direct use of an on-disk multi-byte field on a
  big-endian-unsafe path.
- Struct layout changes are on-disk format changes: offsets, sizes and the
  `_Static_assert` checks must stay consistent with the Tru64 format.
- Validate functions must reject every value that later code would use as an
  index, length, count or loop bound without a further check.
