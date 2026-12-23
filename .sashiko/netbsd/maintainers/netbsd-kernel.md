+++
title = "AdvFS NetBSD Kernel File System"
paths = [
    "advfs-bsd/module/",
]
+++

# NetBSD kernel file system rules

Target: NetBSD 10.1 kernel. Check against the NetBSD manual pages, not Linux.

- **Memory**: `kmem_alloc(9)`/`kmem_zalloc` pair with `kmem_free` of the same
  size. `KM_SLEEP` only where the caller may sleep; never while holding a spin
  mutex.
- **Locks**: `mutex(9)` adaptive vs spin type must match the context;
  `rwlock(9)` and `condvar(9)` waits re-check their condition in a loop. Keep
  one documented lock order; report inversions with both paths named.
- **Vnodes**: obtain vnodes through `vcache_get()`/`vcache_new()`; balance
  `vref()`/`vrele()`/`vput()`; recycle with `vrecycle()`. Private data hangs off
  `v_data`. `getnewvnode()` no longer exists.
- **VOPs**: each operation follows the locking and reference protocol in
  `vnodeops(9)` on every return path, including errors.
- **Buffers**: every `bread()` is matched by `brelse()` (or `bwrite()`/
  `bdwrite()`) on all paths; never use buffer data after release.
- **Errors**: return positive `errno` values. Linux-style negative returns are
  bugs here.
- **Style**: KNF per `style(9)`; formatting issues are Low severity.
