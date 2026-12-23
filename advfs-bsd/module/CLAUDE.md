# CLAUDE.md — KernelAgent (advfs-bsd/module/)

## Your Job
Implement the NetBSD 10.1 kernel filesystem module for AdvFS.

## BLOCKED UNTIL
agents/tasks/tools_stage3_gate.json has "status": "done"
(meaning: advfs_replay passes crash injection test; fsck --verify exits 0)
DO NOT start kernel work until this gate passes.

## Critical Reference: OG Port Code
Read https://github.com/advfs-netbsd/src branch advfs-2 BEFORE writing any code.
Key files that are already partially de-CFS'd:
  src/sys/external/gpl2/msfs/dist/msfs/advfs_vfsops.c  -- mount/unmount, partially adapted for NetBSD
  src/sys/external/gpl2/msfs/dist/msfs/advfs_vnops.c   -- vnode ops, partially adapted
Pay attention to commit messages — they document exactly what was changed and why.

## NetBSD-Specific Adaptations (from OG commits — already resolved)

  vrecycle() not vgone()           -- for vnode recycling
  v_data (pvoid)                   -- private vnode data storage
  vcache_get()                     -- replaces removed getnewvnode
  vfs_insmntque()                  -- replaces old BSD 4.4 insmntque
  hardclock_ticks                  -- replaces Tru64 sched_tick
  (char *) not caddr_t             -- Tru64 type replacement
  VADV_FS vnode type               -- already added to NetBSD vnode types

## I/O Backend
lib/kernel/advfs_io_netbsd.c wraps bread()/bwrite() into advfs_io_ops_t.
NEVER call bread() directly from vfsops or vnops. Always use advfs_io_ops_t.

## Module Files
  advfs-bsd/module/advfs_vfsops.c     -- mount, unmount, root, statvfs, sync
  advfs-bsd/module/advfs_vnops.c      -- all VOP_* operations
  advfs-bsd/module/advfs_journal.c    -- in-kernel journal replay (reuses ods_log.h)
  advfs-bsd/module/advfs_node.c       -- advfs_node alloc/free, vnode lifecycle
  advfs-bsd/module/advfs_subr.c       -- misc helpers
  lib/kernel/advfs_io_netbsd.c -- bread/bwrite I/O backend

## Locking Hierarchy (never violate)
  1. mount lock (advfs_mount.am_lock)   -- outermost
  2. node lock (an_lock)                -- per vnode
  Never acquire mount lock while holding a node lock.

## Build and Test on VM
  # copy to shared dir, build as LKM
  cp -r advfs-bsd/module lib/kernel ~/research/advfs/shared/
  ssh -p 2222 -i ~/.ssh/netbsd_vm root@localhost "cd /mnt/shared/advfs && make"
  ssh -p 2222 -i ~/.ssh/netbsd_vm root@localhost "modload advfs.kmod"

  # mount test image
  cp tests/images/test_clean.img ~/research/advfs/shared/
  ssh -p 2222 -i ~/.ssh/netbsd_vm root@localhost \
    "vnconfig vnd0 /mnt/shared/test_clean.img && mount -t advfs /dev/vnd0 /mnt/advfs"

## Stage Gates
  Stage 4a (RO): make -C tests/advfs-tests run-p0  (generic/001-050)
  Stage 4b (RW): make -C tests/advfs-tests run-p1 + fsstress 60s + advfsdb verify
