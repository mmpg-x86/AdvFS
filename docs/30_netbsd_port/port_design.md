# AdvFS NetBSD Port Design

This document describes the design decisions made when porting AdvFS (DEC/HP
Advanced File System) to NetBSD 10.1.  Audience: NetBSD kernel developers
reviewing the code for upstream inclusion.  Every adaptation from the Tru64
original is justified here with a reference to the relevant source files.

---

## 1. Scope: What Is Ported and What Is Left Out

### What is ported (Stage A)

- Read/write support for the legacy Tru64 on-disk format (ODS v3 and v4).
- Full VFS/VOP implementation: mount, unmount, lookup, create, read, write,
  mkdir, rename, unlink, symlink, readdir, fsync, statvfs, sync, fhtovp,
  vptofh.
- FTX (Fast Transaction) logging and crash recovery via journal replay.
- BMT (Bitfile Metadata Table) navigation and extent map resolution.
- Fileset enumeration and tag-to-vnode mapping.

### What is explicitly excluded

**CFS (Cluster Filesystem).**  The original Tru64 code is heavily conditioned
on `#ifdef ADVFS_CFS` (or the equivalent `clu_is_*()` tests) for distributed
cluster operations.  All CFS paths are removed.  Relevant exclusions:

- `clu_is_failover()`, `clu_is_globroot()`, `clu_is_ready()` guards in
  `msfs_mountroot()` — the cluster-root mount path is not implemented.
- `GlobalRootVpp` array and `global_rootdev[]` / `global_rootdev_count` —
  cluster-wide root device arrays, not applicable on a single-node NetBSD
  system.
- `NFS_FREEZE_LOCK` / `NFS_FREEZE_UNLOCK` macros in `msfs_vnops.c` —
  these serialize NFS server threads against a domain freeze operation
  (`advfs_freezefs`).  The freezefs syscall and its `dmnFreezeMutex` /
  `dmnFreezeFlags` infrastructure are CFS-related and not ported.
- `msfs_smoothsync()` — Tru64-specific smoothsync extension to `msfs_vfsops`
  table; returns `ENOSYS` on NetBSD.
- `advfs_quotactl()` — quota infrastructure depends on Tru64 credential
  types (`uucred`) and is stubbed to `ENOSYS` pending a NetBSD-native
  reimplementation.
- `msfs_getproplist` / `msfs_setproplist` / `msfs_delproplist` — Tru64
  extended attribute API; replaced by `VOP_GETEXTATTR` / `VOP_SETEXTATTR`
  in the NetBSD port (future work).

**DirectIO mount option.**  `Advfs_enable_dio_mount` is not wired up.

**Shadow access structures for `.tags`.**  The `.tags` pseudo-directory
(which exposes every bitfile by tag number) uses shadow `bfAccess` structs
in the original.  The `VTOA()` macro in `ms_osf.h` already handles
`real_bfap` indirection; this mechanism is retained as-is.

---

## 2. Tru64 → NetBSD Kernel API Mapping

The following table lists every Tru64 kernel primitive that appears in the
VFS/VOP layer and its NetBSD equivalent.  Sources: `sys/advfs/CLAUDE.md`,
`msfs_vfsops.c`, `msfs_vnops.c`, `ms_osf.h`.

```
Tru64 / original                   NetBSD 10.1                     Notes
--------------------------------   ------------------------------  ------
getnewvnode()                      vcache_get()                    getnewvnode removed in NetBSD
vgone(vp)                          vrecycle(vp)                    vnode recycling; see §5
vp->v_data  (caddr_t cast)         vp->v_data  (void *)            pvoid; no cast needed
insmntque(vp, mp)                  vfs_insmntque(vp, mp)           renamed in NetBSD
sched_tick                         hardclock_ticks                 kernel tick counter
caddr_t                            char *                          Tru64 typedef not in NetBSD
VTYPE (Tru64 specific)             VADV_FS                         new vnode type added to NetBSD
mp->m_info                         mp->mnt_data (struct advfs_mount *)  mount private data
krwlock_t + rw_enter/rw_exit       krwlock_t + rw_enter/rw_exit   identical API (already BSD-derived)
kmutex_t + mutex_enter/mutex_exit  kmutex_t + mutex_enter/mutex_exit  identical API
MALLOC(ptr, type, size, M_, flag)  kmem_alloc(size, flag)          KM_SLEEP / KM_NOSLEEP
FREE(ptr, type)                    kmem_free(ptr, size)            size required in NetBSD
ms_malloc_waitok() / ms_free()     kmem_alloc(KM_SLEEP) / kmem_free()  wrapper replacement
printf / uprintf                   printf / uprintf                same
panic()                            panic()                         same
```

The `fileSetNodeT` structure (from `ms_osf.h`) previously hung off
`mp->m_info`.  In the NetBSD port it hangs off `mp->mnt_data` as the private
`advfs_mount_t` structure, which embeds `fileSetNodeT` directly.  The
`GETDOMAINP(mp)`, `GETBFSETP(mp)`, `GETROOTVNODE(mp)` macros are updated
to dereference `mnt_data` instead of `m_info`.

---

## 3. VFS Operations

NetBSD VFS operations are registered via `vfsops`.  The following table maps
the Tru64 `msfs_vfsops` table (from `msfs_vfsops.c` lines 127–141) to
NetBSD VFS ops.

```
Tru64 function       NetBSD slot              Implementation notes
-------------------  -----------------------  ----------------------------------------
msfs_mount()         vfs_mount()              Parses device path; calls advfs_mountfs()
msfs_start()         vfs_start()              Stub: returns 0
msfs_unmount()       vfs_unmount()            Flushes dirty pages; calls bs_domain_deactivate()
msfs_root()          vfs_root()               Returns root_vp from advfs_mount_t
advfs_quotactl()     vfs_quotactl()           Stubbed: ENOSYS pending reimplementation
msfs_statfs()        vfs_statvfs()            Fills statvfs13 from domain free-block count
msfs_sync()          vfs_sync()               Writeback dirty vnodes; calls FTX flush
msfs_fhtovp()        vfs_fhtovp()             NFS file handle → vnode; uses tag as fid
msfs_vptofh()        vfs_vptofh()             vnode → NFS file handle; encodes tag
msfs_init()          vfs_init()               Module init; registers type "advfs"
msfs_mountroot()     vfs_mountroot()          Not implemented (CFS removed; ENOSYS)
msfs_noop()          (removed)                Smoothsync slot; not in NetBSD vfsops
```

### mount path

`msfs_mount()` tokenises the `from` path (domain#fileset syntax), opens the
domain via `bs_domain_activate()`, locates the fileset by name in the tag
directory, allocates `advfs_mount_t`, and sets `mp->mnt_data`.  The
`UNMOUNT_LOCK_INIT` / `MOUNT_VLIST_LOCK_INIT` / `MOUNT_LOCK_INIT` calls map
to `mutex_init` / `rw_init` on NetBSD.

### sync path

`msfs_sync()` walks the vnode list under `mnt_vnodelist_lock`, calls
`VOP_FSYNC` on dirty vnodes, then calls into the FTX log flush to write the
log tail.  The `msfs_sync_todr()` sub-function handles time-of-day record
update; `msfs_sync_mmap()` flushes mmap dirty pages.

---

## 4. VOP Operations

The Tru64 `msfs_vnodeops` table (`msfs_vnops.c` lines 177–220) maps to
NetBSD `vnode_ops` as follows.

```
Tru64 slot           NetBSD VOP               Status
-------------------  -----------------------  -----------------------------------
msfs_lookup          VOP_LOOKUP               Port: hash lookup in directory BMT
msfs_create          VOP_CREATE               Port: allocates tag, creates dir entry
msfs_mknod           VOP_MKNOD                Port: device/fifo bitfile creation
msfs_open            VOP_OPEN                 Port: access struct reference count
msfs_close           VOP_CLOSE                Port: drops access struct ref
msfs_access          VOP_ACCESS               Port: checks fsContext uid/gid/mode
msfs_getattr         VOP_GETATTR              Port: fills vattr from fsContext
msfs_setattr         VOP_SETATTR              Port: writes fsContext; FTX wrapped
msfs_read            VOP_READ                 Port: extent map → buf cache read
msfs_write           VOP_WRITE                Port: extent map → buf cache write; FTX
msfs_ioctl           VOP_IOCTL                Stub: ENOTTY for regular files
seltrue              VOP_POLL                 Stub: returns 1 (always ready)
msfs_mmap            VOP_MMAP                 Port: sets up UVM aobj (future)
msfs_fsync           VOP_FSYNC                Port: FTX flush + buf cache flush
msfs_seek            VOP_SEEK                 Stub: returns 0 (no restrictions)
msfs_remove          VOP_REMOVE               Port: unlink dir entry; FTX wrapped
msfs_link            VOP_LINK                 Port: hard link; increments link count
msfs_rename          VOP_RENAME               Port: directory entry move; FTX wrapped
msfs_mkdir           VOP_MKDIR                Port: allocates dir bitfile; FTX wrapped
msfs_rmdir           VOP_RMDIR                Port: removes empty dir; FTX wrapped
msfs_symlink         VOP_SYMLINK              Port: stores target in extent data
msfs_readdir         VOP_READDIR              Port: iterates directory blocks via BMT
msfs_readlink        VOP_READLINK             Port: reads symlink target from extent
msfs_abortop         VOP_ABORTOP              Removed: not in NetBSD VOP table
msfs_inactive        VOP_INACTIVE             Port: drops access ref; may call vrecycle
msfs_reclaim         VOP_RECLAIM              Port: frees advfs_node; see §5
msfs_bmap            VOP_BMAP                 Port: logical block → physical (extent map)
msfs_strategy        VOP_STRATEGY             Port: calls bread/bwrite via io_ops
msfs_print           VOP_PRINT               Port: kprintf tag + access ptr
msfs_page_read       (UVM)                    Replaced by uvm_vnp_uncache / getpages
msfs_page_write      (UVM)                    Replaced by putpages
msfs_swap            (removed)                Tru64 swap handler; not in NetBSD
msfs_bread           VOP_BWRITE               Internal: routes to io_ops write
msfs_brelse          (internal)               Buffer release; not a VOP in NetBSD
msfs_lockctl         VOP_ADVLOCK              Port: uses lf_advlock() (POSIX locks)
msfs_syncdata        VOP_PUTPAGES             Port: flush byte range to storage
msfs_getproplist     VOP_GETEXTATTR           Future: port to NetBSD extattr API
msfs_setproplist     VOP_SETEXTATTR           Future: port to NetBSD extattr API
msfs_delproplist     VOP_DELETEEXTATTR        Future: port to NetBSD extattr API
msfs_pathconf        VOP_PATHCONF             Port: returns AdvFS-specific limits
```

Tru64-specific slots (`msfs_refer`, `msfs_release`, `msfs_getpage`,
`msfs_putpage`, `msfs_write_check`, `msfs_objtovp`, `msfs_setpgstamp`,
`msfs_fs_cleanup`, `msfs_fs_replicate`, `msfs_log_and_meta_flush`) have no
NetBSD equivalents and are removed.

---

## 5. Vnode Lifecycle

### Allocation

Tru64 used `getnewvnode()`, which was removed from NetBSD.  The replacement
is `vcache_get()`.  In `advfs_node.c`:

```c
error = vcache_get(mp, &key, sizeof(key), &vp);
```

`key` is the bitfile tag (`advfs_tag_t`).  `vcache_get` looks up an existing
vnode by key in the mount's vnode cache; if not found it allocates a fresh
vnode and calls `advfs_node_init()` to attach `advfs_node_t` to `vp->v_data`.

After allocation, `vfs_insmntque(vp, mp)` adds the vnode to the mount's
vnode list.  This replaces the Tru64 `insmntque()` call.

### In-cache lookup

`bf_get()` (in `msfs_misc.c`) is the AdvFS equivalent of `iget()`.  It
calls `vcache_get()` (replacing the original `getnewvnode()`) and returns
a locked vnode with the access structure attached.

### Recycling

Tru64 called `vgone(vp)` to destroy a vnode that was no longer referenced.
NetBSD requires `vrecycle(vp)` instead.  `vrecycle` is called from
`VOP_INACTIVE` when the last reference is dropped and the file has been
unlinked (link count == 0).  `vrecycle` triggers `VOP_RECLAIM` before
recycling the vnode for reuse.

### Reclaim

`VOP_RECLAIM` (`msfs_reclaim`) must:
1. Remove the vnode from the `bfAccessT` back-pointer (`bfap->bfVp = NULL`).
2. Drop the `bfAccessT` reference (decrement ref count; free if zero).
3. Free `advfs_node_t` via `kmem_free`.
4. Clear `vp->v_data`.

The `fsContext` structure (file metadata cache: uid, gid, mode, size,
timestamps) lives inside `advfs_node_t` and is freed with it.

---

## 6. Private Vnode Data: v_data Pattern

Tru64 stored private vnode data in an embedded `bfNodeT` struct appended to
the vnode (accessed as `&vp->v_data`).  The `bfNodeT` struct (`ms_osf.h`
lines 39–44) contains:

```c
typedef struct bfNode {
    struct bfAccess *accessp;    /* in-memory access structure (file state) */
    struct fsContext *fsContextp; /* file metadata cache (uid/gid/mode/times) */
    bfTagT tag;                  /* this file's tag */
    bfSetIdT bfSetId;            /* this fileset's ID */
} bfNodeT;
```

In the NetBSD port this is replaced by `advfs_node_t`, allocated on the heap
and stored via `vp->v_data` (the standard pvoid field).  Access macros from
`ms_osf.h` are updated accordingly:

```
VTOA(vp)   →  ((advfs_node_t *)(vp)->v_data)->accessp
VTOC(vp)   →  ((advfs_node_t *)(vp)->v_data)->fsContextp
```

The `real_bfap` indirection in `VTOA()` (for `.tags` shadow vnodes) is
preserved in the new macro definition.

The mount-level structure `fileSetNodeT` (stored as `mp->mnt_data`) carries
the domain pointer, fileset pointer, root vnode, root tag, and quota state.
`GETDOMAINP(mp)`, `GETBFSETP(mp)`, `GETROOTVNODE(mp)` are updated to use
`mnt_data`.

---

## 7. Locking

### Tru64 lock types

The original code used a custom lock library (`ms_generic_locks.h`) with
43 named usage classes (`lkUsageT`), providing:

- `stateLkT` — simple state transition lock (mutex + condition).
- `ftxLkT` — lock used inside FTX for undo/redo lists.
- `bufLkT` — buffer-level lock.

These map onto NetBSD primitives as follows:

```
Tru64 primitive      NetBSD primitive         Notes
-------------------  -----------------------  ---------------------------------
krwlock_t            krwlock_t                Identical API (already BSD-derived)
kmutex_t             kmutex_t                 Identical API
rw_enter/rw_exit     rw_enter/rw_exit         Identical
mutex_enter/exit     mutex_enter/exit         Identical
lk_init()            mutex_init() / rw_init() with IPL_NONE
lk_destroy()         mutex_destroy() / rw_destroy()
stateLkT             kmutex_t + kcondvar_t    State lk = mutex + cv
```

The `mutex_init` and `rw_init` IPL argument: use `IPL_NONE` for leaf locks
and `IPL_SOFTCLOCK` where the lock is acquired from a softclock callout.
This was verified in `msfs_misc.c:vnode_fscontext_allocate()` which calls
`mutex_init(..., IPL_NONE)` and `rw_init(..., IPL_NONE)`.

### Locking hierarchy (must not be violated)

```
1. mount lock   (advfs_mount.am_lock, a krwlock_t)   -- outermost
2. node lock    (advfs_node.an_lock, a krwlock_t)     -- per vnode, innermost
```

Never acquire the mount lock while holding a node lock.  This matches the
order enforced by the VFS layer: mount lock is taken during mount/unmount;
node lock is taken per-VOP.

### FilesetLock

`FilesetLock` (a `krwlock_t` in `msfs_vfsops.c`) serialises access to the
global `FilesetHead` linked list of mounted filesets.  All traversals of the
fileset list take a read lock; insertions and removals take a write lock.

---

## 8. I/O Path via advfs_io_ops_t

All on-disk reads and writes go through `advfs_io_ops_t` (defined in
`include/advfs/advfs_io.h`):

```c
typedef struct advfs_io_ops {
    int (*read) (void *ctx, uint64_t off, void *buf, size_t len);
    int (*write)(void *ctx, uint64_t off, const void *buf, size_t len);
    int (*flush)(void *ctx);
    void *ctx;
} advfs_io_ops_t;
```

`write` and `flush` may be NULL for read-only contexts (kernel RO mount,
`advfsdb` default mode).  Every caller must check for NULL before writing.

### Kernel backend

`lib/kernel/advfs_io_netbsd.c` wraps `bread()`/`bwrite()`:

```
read  → bread(vp, blkno, ADVFS_PGSZ, 0, &bp); copy bp->b_data; brelse(bp)
write → getblk(vp, blkno, ADVFS_PGSZ, 0, 0); copy to bp->b_data; bwrite(bp)
flush → fsync_vp(devvp, FSYNC_WAIT)
```

The `ctx` field holds a pointer to the block device vnode (`devvp`) of
the volume.  Block address conversion: `byte_offset / ADVFS_BS_BLKSIZE`
gives the 512-byte sector number passed to `bread`.

### Userspace backend

`lib/userspace/advfs_io_posix.c` wraps `pread()`/`pwrite()` on a file
descriptor.  This backend is used by `mkfs`, `advfsdb`, and `fsck` so that
all tools share the same ODS logic with no code duplication.

### Why the abstraction

The original `msfs_vnops.c` and related files call `bread()`/`bwrite()`
directly.  Introducing `advfs_io_ops_t` as a seam between ODS logic and
actual I/O allows:

1. Userspace tools to use the same validation and navigation code
   (`ods_validate.h`, `ods_extent.h`) without linking against the kernel.
2. Unit tests to inject a memory-backed backend for reproducible testing.
3. A future NVMe-optimised backend (Stage B) to be swapped in without
   touching the ODS layer.

**VOP_STRATEGY / VOP_BMAP** still exist as VOP slots for the UVM page cache
path.  They internally call the `advfs_io_ops_t` backend rather than calling
`bread` directly, so all I/O is funnelled through the same abstraction.

---

## 9. KNF Compliance Notes

All new C files in `sys/advfs/` follow NetBSD Kernel Normal Form (KNF).
Key rules as they apply to this codebase:

**Indentation.** Tabs, width 8.  Continuation lines indent one additional
tab.  The original Tru64 source uses a mix of 4-space and 8-space tabs;
all new files use 8-space tabs throughout.

**Brace placement.** Functions: opening brace on its own line.  Control
structures: brace on same line.  The Tru64 code uses same-line braces for
functions; all new code corrects this.

```c
/* CORRECT — KNF function brace */
int
advfs_mount(struct mount *mp, const char *path, void *data, size_t *data_len)
{
        ...
}

/* WRONG — Tru64 style, not KNF */
int advfs_mount(...) {
        ...
}
```

**Comments.** `/* */` only.  The Tru64 source already uses `/* */`
throughout; `//` comments are not introduced.

**Types.** `uint8_t`, `uint16_t`, `uint32_t`, `uint64_t` for fixed-width
fields.  `size_t` for sizes.  `off_t` for file offsets.  The Tru64 typedef
layer (`uint32T`, `int32T`, etc.) is replaced in new code; the OG layer is
left in place where it is not being rewritten.

**No `caddr_t`.** Tru64 used `caddr_t` for generic pointer casts; replaced
with `char *` or `void *` as appropriate.

**Lint check.** Run `make lint` from the repository root to verify
indentation.  CI enforces zero lint errors before any PR can merge.

---

## 10. Known Limitations and Future Work

### Current limitations (Stage A)

- **Quotas not implemented.**  `advfs_quotactl()` returns `ENOSYS`.  The
  Tru64 quota infrastructure uses `uucred` (not `kauth_cred_t`) and requires
  a full reimplementation for NetBSD.

- **Extended attributes (proplist) not implemented.**  `msfs_getproplist`,
  `msfs_setproplist`, `msfs_delproplist` are stubbed.  A future version will
  map these to `VOP_GETEXTATTR` / `VOP_SETEXTATTR` using the NetBSD extattr
  framework.

- **`mountroot` not implemented.**  The cluster-root mount path (`msfs_mountroot`)
  depends on CFS infrastructure that is excluded.  AdvFS cannot be the root
  filesystem in Stage A; it must be mounted after the root device is already
  up.  This is not a practical limitation for the NetBSD use case.

- **DirectIO not wired.**  `Advfs_enable_dio_mount` exists as a global but
  is not connected to the mount option parser or UVM direct-I/O path.

- **UVM mmap / page cache.**  `msfs_mmap` / `msfs_page_read` / `msfs_page_write`
  require integration with NetBSD UVM (`uvm_vnp_uncache`, `genfs_getpages`,
  `genfs_putpages`).  Stage A ships with stubs that return `EOPNOTSUPP`; mmap
  is therefore not supported.

- **NFS re-export.**  `fhtovp` / `vptofh` are implemented (tag encoded as
  NFS file handle), but the NFS freeze mechanism (`dmnFreezeMutex`) is removed.
  NFS export of AdvFS volumes will work but `freezefs` is not available.

### Future work (Stage B and beyond)

- **NVMe-optimised ODS.**  A new on-disk format with larger page sizes (64 KB)
  and zone-aware allocation is planned for Stage B.  The `advfs_io_ops_t`
  abstraction is specifically designed to accommodate a new backend without
  modifying the VFS/VOP layer.

- **Soft updates / write-back ordering.**  The FTX log provides crash
  consistency today.  Soft-update integration with NetBSD's buffer cache
  ordering (as in FFS) would reduce log traffic for metadata-heavy workloads.

- **xfstests P1 suite.**  Stage 4b target: all P0 and P1 xfstests pass plus
  60 seconds of `fsstress` with `advfsdb <image> verify` clean.

- **Upstream submission.**  Target: `src/sys/external/gpl2/msfs/` in the
  NetBSD source tree, after Stage 4a gate passes.  A separate `newfs_advfs(8)`
  man page and `fsck_advfs(8)` man page will accompany the submission.

---

## References

| File | Purpose |
|------|---------|
| `src/sys/external/gpl2/msfs/dist/osf/msfs_vfsops.c` | Tru64 VFS operations |
| `src/sys/external/gpl2/msfs/dist/osf/msfs_vnops.c` | Tru64 VOP operations |
| `src/sys/external/gpl2/msfs/dist/osf/msfs_misc.c` | bf_get(), vnode_fscontext_allocate |
| `src/sys/external/gpl2/msfs/dist/msfs/ms_osf.h` | bfNodeT, fileSetNodeT, access macros |
| `src/sys/external/gpl2/msfs/dist/msfs/ms_generic_locks.h` | Tru64 lock type system |
| `src/sys/external/gpl2/msfs/dist/msfs/bs_public.h` | Primitive types, bfTagT, bsVdStatesT |
| `include/advfs/ods.h` | All on-disk structs (ground truth) |
| `include/advfs/advfs_io.h` | advfs_io_ops_t definition |
| `include/advfs/ods_validate.h` | Per-struct validation functions |
| `sys/advfs/CLAUDE.md` | KernelAgent design notes and module file plan |
| `docs/30_netbsd_port/naming_map.md` | Type name mapping table |
| `docs/30_netbsd_port/knf.md` | NetBSD KNF style rules |
