# AdvFS Linux Module — Phase 2 Locking Design

**Checkpoint:** DP-2.L (Concurrency Engineer review gate)
**Date:** 2026-03-31
**Status:** APPROVED (R2) — Concurrency Engineer + Btrfs Reviewer sign-off after fixes below
**Reviewers:** Concurrency Engineer (concurrency), XFS Reviewer (XFS patterns), Btrfs Reviewer (Btrfs deadlocks)

---

## 1. Lock Inventory

### 1.1 Phase 1 Locks (existing on main)

| Name | Type | Scope | Protects | Can sleep? | Source |
|------|------|-------|----------|------------|--------|
| `sb->s_umount` | rwsem | VFS per-sb | mount/umount/remount | yes | kernel VFS |
| `inode->i_rwsem` | rwsem | VFS per-inode | read/write/readdir/truncate | yes | kernel VFS |
| `sbi->scratch_lock` | mutex | per-sb | `scratch_buf` (8K shared BMT buffer) | yes | advfs_internal.h:119 |
| folio lock | bit spinlock | VFS per-page | page cache read/write | sleeps via wait | kernel MM |
| buffer_head lock | spinlock | per-bh | block layer I/O state | no | kernel block |

Phase 1 has no per-inode AdvFS lock. The extent array in `advfs_inode_info`
is immutable after `unlock_new_inode()` (memory barrier via `smp_mb()`).

### 1.2 Phase 2 New Locks

| Name | Type | Scope | Protects | Can sleep? | Rationale |
|------|------|-------|----------|------------|-----------|
| `sbi->journal_lock` | mutex | per-sb | journal log buffer, head/tail pointers, LSN generation | yes | Serializes log record writes. Not held during I/O — only during buffer append. |
| `sbi->alloc_lock` | mutex | per-sb | SBM rb-tree, mcell free list, tag dir free list | yes | Single allocator for Phase 2. Protects ALL allocation resources including tag dir. Partitioned per-volume in Phase 5. (tagdir_lock merged per Btrfs Reviewer review.) |
| `ii->ai_extent_seq` | seqcount_t | per-inode | extent map array (`xt[]`, `xt_count`) | readers: no; writers: yes | Lockless reads for `get_block`/`readahead`. **Write-side MUST be under `alloc_lock`** — seqcount does NOT provide writer mutual exclusion (Concurrency Engineer I2-2.1). |

**Not added (and why):**
- Per-directory lock: VFS `i_rwsem` on the parent directory already serializes
  create/unlink/rename within a single directory. No AdvFS-specific dir lock needed.
- Per-BMT-page lock: BMT page writes are protected by `alloc_lock` (mcell alloc)
  or `journal_lock` (metadata update). No separate per-page lock.
- `sbi->s_lock`: Originally planned in Phase 1 review but not needed. Domain
  metadata is read-only after mount in Phase 1. Phase 2 uses `journal_lock`
  for mutable domain state.

---

## 2. Lock Ordering

Outermost (level 1) acquired first. Never acquire a lower-numbered lock
while holding a higher-numbered one.

```
Level  Lock                     Type         Protects
─────  ───────────────────────  ───────────  ──────────────────────────
  1    sb->s_umount             rwsem        mount/umount (VFS)
  2    inode->i_rwsem           rwsem        file data, dir entries (VFS)
  3    sbi->journal_lock        mutex        journal log buffer + LSN
  4    sbi->alloc_lock          mutex        SBM + mcell + tag dir free lists
  5    ii->ai_extent_seq        seqcount_t   per-inode extent map (*)
  6    sbi->scratch_lock        mutex        shared 8K metadata buffer
  7    folio lock               bit lock     page cache (VFS/MM)
  8    buffer_head lock         spinlock     block I/O state

(*) seqcount_t is NOT tracked by LOCKDEP. Writer mutual exclusion
    provided by alloc_lock (level 4). Verify ordering manually.
```

### Derived Rules

**R1:** Never acquire `journal_lock` while holding `alloc_lock` or below.
Journal reservation MUST precede allocation. (Prevents log-full deadlock.)

**R2:** Never acquire `i_rwsem` while holding `journal_lock` or below.
VFS acquires `i_rwsem` before calling filesystem. (Prevents VFS deadlock.)

**R3:** `scratch_lock` is level 7 — only used for cold-path metadata reads
(mount, iget). Never held during hot-path I/O (read_folio, writeback).

**R4:** `ai_extent_seq` (level 5) is a seqcount — readers never block.
**Writers MUST hold `alloc_lock` (level 4)** for mutual exclusion. The
seqcount protects readers from writers but does NOT protect writers from
each other. Two concurrent `write_seqcount_begin()` calls corrupt the
counter. (Concurrency Engineer I2-2.1 — P0 finding)

**R5:** iomap callbacks (`iomap_begin`) run under `i_rwsem` (level 2).
Inside iomap_begin, we may acquire `alloc_lock` (level 4) for extent
allocation. This is safe: 2 < 4.

**R6:** writeback (`iomap_writepages`) runs WITHOUT `i_rwsem`. It holds
only the folio lock (level 7). It must NOT acquire any lock above level 7.
Extent lookups in writeback use the seqcount (lockless).

**R7:** `page_mkwrite` MUST NOT acquire `alloc_lock`. Self-deadlock
possible via copy_from_user page fault in write path that already holds
`alloc_lock`. (Concurrency Engineer I3-3.5)

**R8:** Do NOT implement `launder_folio`. Would deadlock with
`journal_lock` during reclaim-driven eviction. (Concurrency Engineer I3-3.4)

---

## 3. Operation Lock Sequences

### 3.1 write(2) — overwrite existing extent

```
VFS:     i_rwsem (shared)
  iomap:   iomap_begin()
             ai_extent_seq read (lockless, may retry)
             → extent found → return IOMAP_MAPPED
           iomap_end()
  page:    folio lock → copy data → mark dirty
VFS:     release i_rwsem
```

No FS locks acquired. Entirely in VFS + page cache + seqcount read.

### 3.2 write(2) — extend file (allocate new extent)

```
VFS:     i_rwsem (shared)
  iomap:   iomap_begin()
             ai_extent_seq read → extent NOT found (hole or past EOF)
             handle = journal_start(est_bytes)  /* reserves log space, may block */
             alloc_lock → sbm_alloc() + mcell_update()
                          write_seqcount_begin(ai_extent_seq)
                            update xt[] array
                          write_seqcount_end(ai_extent_seq)
                        release alloc_lock
             journal_append(handle, redo records)
             → return IOMAP_MAPPED (new extent)
           iomap_end()
             journal_stop(handle)  /* commits transaction */
  page:    folio lock → copy data → mark dirty
VFS:     release i_rwsem
```

Lock sequence: `i_rwsem(2) → journal_handle(3) → alloc_lock(4) → ai_extent_seq(5)`.
Monotonically increasing. `alloc_lock` provides writer mutual exclusion for
the seqcount (R4). Safe.

**Journal handle model (per Btrfs Reviewer/Concurrency Engineer):** `journal_start()` reserves log
space and returns a handle. The handle owns the reservation across lock
releases — `journal_lock` is only held for short critical sections inside
`journal_start`/`journal_append`/`journal_stop`. This allows concurrent
metadata operations to interleave journal records (identified by txn ID).

### 3.3 create(2) — create new file

```
VFS:     i_rwsem on parent dir (exclusive)
  advfs:   handle = journal_start(create_log_bytes)
           alloc_lock → tagdir_alloc + mcell_alloc + sbm_alloc
           release alloc_lock
           write BSR_XTNTS + BMTR_FS_STAT (buffer dirty)
           write dir entry to parent page (buffer dirty)
           journal_append(handle, redo records)
           journal_stop(handle)
           instantiate new inode → d_instantiate()
VFS:     release parent i_rwsem
```

Sequence: `i_rwsem(2) → journal_handle(3) → alloc_lock(4)`. Safe.
Tag directory, mcell, and SBM allocation all under single `alloc_lock`
(tagdir_lock merged per Btrfs Reviewer review — no benefit to separate locks
when every create needs all three resources).

### 3.4 unlink(2) — remove file

```
VFS:     i_rwsem on parent dir (exclusive)
  advfs:   handle = journal_start(unlink_log_bytes)
           remove dir entry from parent page (buffer dirty)
           update nlink in BMTR_FS_STAT (buffer dirty)
           if nlink == 0:
             alloc_lock → copy extent array, add to deferred-delete list
             release alloc_lock
           journal_append(handle, redo records)
           journal_stop(handle)
VFS:     release parent i_rwsem
```

SBM deallocation deferred to background worker (Section 3.10). The
extent array is *copied* into the deferred-delete entry at unlink time
so the worker doesn't need the inode. No extent lock needed during unlink.

### 3.5 rename(2) — move file between directories

```
VFS:     lock_rename(old_dir, new_dir)  ← VFS orders i_rwsem on both dirs
  advfs:   handle = journal_start(rename_log_bytes)
           remove entry from old dir page
           add entry to new dir page
           update nlink on old/new dirs if needed
           journal_append(handle, redo records)
           journal_stop(handle)
VFS:     unlock_rename(old_dir, new_dir)
```

We rely on VFS `lock_rename()` for the two-directory ordering problem.
Inside the filesystem callback, we only acquire `journal_handle` (level 3).
No alloc_lock needed (no allocation during rename). Safe.

### 3.6 truncate / ftruncate

```
VFS:     i_rwsem (exclusive)
  advfs:   filemap_write_and_wait_range(mapping, 0, LLONG_MAX)
           /* All in-flight writeback must complete before modifying extents.
            * Required for Section 3.8 writeback safety argument. (Concurrency Engineer I2-2.5) */
           handle = journal_start(truncate_log_bytes)
           alloc_lock:
             sbm_free(released extents)
             write_seqcount_begin(ai_extent_seq)
               trim xt[] array to new size
             write_seqcount_end(ai_extent_seq)
           release alloc_lock
           /* i_size update after extent trim is safe because truncate holds
            * exclusive i_rwsem, preventing concurrent reads. */
           update i_size, BMTR_FS_STAT
           journal_append(handle, redo: extent trim + SBM free)
           journal_stop(handle)
VFS:     release i_rwsem
```

Sequence: `i_rwsem(2) → journal_handle(3) → alloc_lock(4) → ai_extent_seq(5)`.
SBM free and extent trim both under `alloc_lock`, in the same journal
transaction. No crash-consistency window. (Concurrency Engineer I1-1.3)

### 3.7 fsync(2)

```
VFS:     i_rwsem (shared? depends on kernel version)
  advfs:   file_write_and_wait_range() — flush dirty data pages
           journal_lock → journal_flush_to(ii->hi_flush_lsn)
           release journal_lock
VFS:     release i_rwsem
```

### 3.8 writeback (background)

```
kthread: no i_rwsem held
  iomap:   iomap_writepages()
             folio lock (level 8)
             iomap_begin():
               ai_extent_seq read (lockless) → must succeed (page was dirtied
               because extent exists; extent immutable until truncate which
               holds exclusive i_rwsem, preventing concurrent writeback)
             bio submission
```

No FS mutex acquired. Extent lookup is lockless via seqcount. This is
critical: writeback must not block on any FS lock to avoid deadlock with
memory reclaim.

### 3.9 journal commit (background thread)

```
kthread: journal_commit_work()
  journal_lock → write checkpoint record to log pages
  sync_dirty_buffer(log_bh) — flush log to disk
  advance tail pointer, reclaim log space
  release journal_lock
  wake any threads blocked in journal_reserve()
```

The commit thread acquires only `journal_lock`. It never acquires
`alloc_lock` or `i_rwsem`. This is essential — if the
commit thread needed `alloc_lock`, and a create operation held `alloc_lock`
while blocked in `journal_reserve()`, we'd deadlock.

### 3.10 deferred delete worker (background)

When `unlink` drops nlink to 0, the extent array is **copied** into a
deferred-delete work item at unlink time (under `alloc_lock`). The worker
runs later without any inode reference:

```
kthread: advfs_deferred_delete_work()
  for each entry in deferred_delete_list:
    handle = journal_start(free_log_bytes)
    alloc_lock → sbm_free(copied extent array) + mcell_free + tagdir_free
    release alloc_lock
    journal_append(handle, redo: SBM clear + mcell free + tag free)
    journal_stop(handle)
```

Lock sequence: `journal_handle(3) → alloc_lock(4)`. Safe.

**Key design:** The worker does NOT hold `i_rwsem` — the inode is already
gone. The copied extent array (snapshot from unlink time) provides the
block list. This avoids inode lifetime issues and prevents the worker
from blocking VFS operations on other inodes.

---

## 4. The Journal Reservation Problem

### The Deadlock

```
Thread A (create):            Thread B (journal commit):
  alloc_lock.lock()
  journal_reserve()           journal_lock.lock()
    → log full, blocks          write checkpoint
    → waiting for space         → done, wake waiters
                                journal_lock.unlock()
  journal_lock.lock()           ← Thread A unblocked
  ...
```

If Thread B needed `alloc_lock` (e.g., to abort a half-done allocation),
Thread A holds `alloc_lock` and waits for B, B waits for A → deadlock.

### The Solution: Two-Phase Reservation (jbd2 model)

**Rule: `journal_reserve()` MUST be called BEFORE acquiring `alloc_lock`.**

The lock ordering (journal_lock=3 < alloc_lock=4) enforces this structurally.
Any code that acquires `alloc_lock` first and then calls `journal_reserve()`
will be caught by LOCKDEP.

Implementation:

```c
/* CORRECT: journal first, then allocate */
handle = advfs_journal_start(sb, ADVFS_JTYPE_CREATE);  /* may block */
if (IS_ERR(handle))
    return PTR_ERR(handle);

mutex_lock(&sbi->alloc_lock);
err = advfs_mcell_alloc(...);
mutex_unlock(&sbi->alloc_lock);

advfs_journal_append(handle, redo_records);
advfs_journal_stop(handle);                             /* commit */
```

```c
/* WRONG: alloc first, then journal — LOCKDEP will catch this */
mutex_lock(&sbi->alloc_lock);
handle = advfs_journal_start(sb, ...);  /* LOCKDEP: level 3 under level 4! */
```

### Log-Full Blocking

When `journal_reserve()` finds insufficient log space:
1. Sets `sbi->journal_blocked = true`
2. Wakes the journal commit kthread
3. Sleeps on `sbi->journal_wait` (waitqueue)
4. Commit thread flushes log, advances tail, wakes waiters
5. `journal_reserve()` retries

No FS lock is held by the blocked thread. Safe.

---

## 5. The iomap Locking Model

### Callback Contexts

| iomap caller | `i_rwsem` held? | folio lock? | Safe to acquire |
|-------------|-----------------|-------------|-----------------|
| Buffered write (`iomap_file_buffered_write`) | shared | no (iomap_begin); yes (during copy) | journal_lock, alloc_lock, ai_extent_seq, scratch_lock |
| Direct I/O (`iomap_dio_rw`) | exclusive | no | same as buffered |
| writeback (`iomap_writepages`) | **no** | **yes** | **NOTHING above folio lock (level 7)** |
| `page_mkwrite` | mmap_lock (read) | yes | ai_extent_seq (read, lockless) |

### Critical Constraint

**writeback iomap_begin MUST NOT acquire any FS mutex.** It runs without
`i_rwsem`, holding only the folio lock. If it acquires `alloc_lock` (level 4),
and another thread holds `alloc_lock` while allocating pages (triggering
reclaim → writeback), we deadlock:

```
Thread A:                    kworker (writeback):
  alloc_lock.lock()            iomap_begin()
  kmalloc(GFP_NOFS)             alloc_lock.lock()  ← DEADLOCK
    → reclaim → writeback        → blocked
    → iomap_begin()
```

**Solution:** writeback iomap_begin does only lockless extent lookup
(seqcount read). The extent map must be valid because: the page was
dirtied when the extent existed, and extent removal (truncate) holds
exclusive `i_rwsem` which prevents concurrent writeback on the same inode.

---

## 6. Extent Map Synchronization

### Phase 1: Immutable (current)

Extent array `ii->xt[ADVFS_BMT_XTNTS]` populated once in `advfs_fill_inode()`.
Memory barrier via `unlock_new_inode()` → `smp_mb()`. All subsequent reads
are safe without any lock.

### Phase 2: Mutable (seqcount_t)

```c
/* Container struct for RCU-safe extent array replacement (Concurrency Engineer I2-2.2) */
struct advfs_extent_array {
    struct rcu_head      rcu;
    uint32_t             count;
    advfs_extent_t       xt[];    /* flexible array member */
};

struct advfs_inode_info {
    ...
    seqcount_t                  ai_extent_seq;
    struct advfs_extent_array  *extents;  /* RCU-protected, heap */
    ...
};
```

**Reader (get_block, readahead, writeback iomap_begin):**

```c
unsigned seq;
uint32_t vdblk;
struct advfs_extent_array *ea;

rcu_read_lock();  /* prevent kfree_rcu from freeing old array mid-read */
do {
    seq = read_seqcount_begin(&ii->ai_extent_seq);
    ea = rcu_dereference(ii->extents);
    vdblk = advfs_extent_lookup(ea->xt, ea->count, fob);
} while (read_seqcount_retry(&ii->ai_extent_seq, seq));
rcu_read_unlock();
```

Two layers of protection (both required):
- **seqcount:** detects logical inconsistency (reader sees partial update
  of count + array pointer) → retry.
- **rcu_read_lock:** prevents memory safety violation (writer calls
  `kfree_rcu(old_ea)` → RCU grace period cannot complete while any reader
  holds `rcu_read_lock()` → old array not freed during read).

On `PREEMPT_FULL` kernels, the seqcount reader CAN be preempted between
`read_seqcount_begin` and `retry`. Without `rcu_read_lock`, the grace
period completes during preemption and the old array is freed → UAF.

**Writer (extent allocation/truncation — under alloc_lock):**

```c
mutex_lock(&sbi->alloc_lock);  /* writer mutual exclusion (R4) */
/* allocate blocks from SBM, build new extent array */
new_ea = kmalloc(struct_size(new_ea, xt, new_count), GFP_NOFS);
/* ... populate new_ea->xt[] ... */
new_ea->count = new_count;

write_seqcount_begin(&ii->ai_extent_seq);
old_ea = ii->extents;
rcu_assign_pointer(ii->extents, new_ea);  /* compiler barrier + store ordering */
write_seqcount_end(&ii->ai_extent_seq);

kfree_rcu(old_ea, rcu);  /* RCU-free old array after grace period */
mutex_unlock(&sbi->alloc_lock);
```

`alloc_lock` provides writer mutual exclusion — seqcount only protects
readers from writers, NOT writers from each other (Concurrency Engineer I2-2.1, P0).
The container struct `advfs_extent_array` embeds `rcu_head` for safe
deferred freeing (Concurrency Engineer I2-2.2) and keeps `count` + `xt[]` together.
`kfree_rcu` prevents use-after-free if a reader is preempted mid-lookup.

---

## 7. SBM Allocation Scalability

### Phase 2: Single Allocator

```
sbi->alloc_lock (mutex)
  └── protects:
      ├── sbm_tree (rb-tree indexing free clusters)
      ├── bmt_free_list (mcell allocation)
      └── extent map updates (via ai_extent_seq writes)
```

One mutex per mount. Acceptable for single-volume, moderate-concurrency
workloads. fio random-write on 4 threads will serialize on alloc_lock.

### Phase 5: Per-Volume Partitioned Allocators

```
sbi->alloc_lock          removed (or kept for cross-volume ops)
vd[i]->vd_alloc_lock     per-volume mutex
  └── protects:
      ├── vd[i]->sbm_tree
      └── vd[i]->bmt_free_list

Allocation path:
  1. Choose target volume (lock-free: round-robin or least-full)
  2. vd[target]->vd_alloc_lock.lock()
  3. sbm_alloc() on target volume
  4. vd[target]->vd_alloc_lock.unlock()
```

Volume selection is read-only (no lock). Per-volume lock eliminates
cross-volume contention. N volumes = N-way parallelism for allocations.

**Lock ordering:** All `vd_alloc_lock` instances are at the SAME level
(level 4). Never hold two simultaneously. If cross-volume move is needed
(storage migration), acquire in vdIndex order.

---

## 8. Known Deadlock Risks

### Risk 1: rename — two-directory locking

**Risk:** `rename(dir_a/file, dir_b/file)` needs exclusive `i_rwsem` on both
parent directories. Concurrent `rename(dir_b/x, dir_a/y)` reverses the order.

**Mitigation:** VFS `lock_rename()` / `unlock_rename()` handles this. It uses
inode address comparison to impose a total order. We rely on VFS entirely.
No AdvFS-specific ordering needed.

**Testing:** xfstests generic/024, generic/068 (concurrent rename stress).

### Risk 2: fsync triggers writeback under journal_lock

**Risk:** `fsync → journal_flush → sync_dirty_buffer → bio submit`. If the
buffer's page triggers memory reclaim → writeback → iomap_begin, and
iomap_begin needs journal_lock → deadlock.

**Mitigation:** writeback iomap_begin never acquires `journal_lock` (only
lockless seqcount read). The journal commit thread uses `GFP_NOIO` for its
own allocations to avoid triggering block-layer reclaim.

**Testing:** `fstress` under memory pressure (cgroup memory limit).

### Risk 3: Memory reclaim re-enters filesystem

**Risk:** Any `kmalloc(GFP_KERNEL)` in the write path can trigger reclaim →
`shrinker → evict_inode → truncate_inode_pages → writeback → iomap_begin`.
If we hold any FS lock during the `kmalloc`, and iomap_begin needs that lock
→ deadlock.

**Mitigation:** All allocations in the write path use `GFP_NOFS`. The
`mapping_set_gfp_mask(~__GFP_FS)` on file inodes (already set in Phase 1)
prevents page-cache allocations from re-entering the filesystem.

**Testing:** KASAN + `fault_injection/fail_page_alloc` under load.

### Risk 4: scratch_lock + iget during mount

**Risk:** `fill_super` holds `scratch_lock` for RBMT reads, then calls
`advfs_iget()` which also needs `scratch_lock` inside `fill_inode`.

**Mitigation:** `fill_super` releases `scratch_lock` before calling
`advfs_iget()`. Verified in Phase 1 code (advfs_super.c:279 unlock,
advfs_iget call at line 342).

**Phase 2 change:** Replace `scratch_lock` with per-call heap allocation
or mempool. `scratch_lock` should not exist in Phase 2 hot paths.

### Risk 5: alloc_lock held during journal_reserve

**Risk:** Caller holds `alloc_lock`, calls `journal_reserve()` which blocks
on full log. Commit thread can't reclaim log space if it needs `alloc_lock`.

**Mitigation:** Lock ordering enforces `journal_lock(3) < alloc_lock(4)`.
`journal_reserve()` acquires `journal_lock` internally. LOCKDEP catches
any caller that holds `alloc_lock` first. The commit thread never acquires
`alloc_lock`.

---

## Appendix: Tru64 → Linux Lock Mapping

| Tru64 (18 levels) | Linux Phase 2 | Notes |
|--------------------|---------------|-------|
| domainT.mutex (1) | sb->s_umount (1) | VFS manages mount lock |
| domainT.lsnLock (4) | sbi->journal_lock (3) | LSN generation inside journal |
| bfSetT.dirLock (8) | sbi->alloc_lock (4) | Tag dir ops merged into alloc_lock |
| bfAccessT.bfIoLock (11) | — (not needed) | VFS writeback handles I/O ordering |
| bfAccessT.xtntMap_lk (13) | ii->ai_extent_seq (5) | seqcount replaces ftxLk |
| (no equivalent) | sbi->scratch_lock (6) | Phase 1 shared buffer; Phase 2 → mempool |
| fsContext.file_lock (17) | inode->i_rwsem (2) | VFS provides file-level locking |

The 18-level Tru64 hierarchy collapses to 8 levels in Linux because the
VFS provides most of the upper-level locking (mount, inode, folio) and
the block layer provides the lower-level locking (buffer_head, bio).

---

## Appendix B: Linux Kernel Module Lock Hierarchy (Phase 3+ / Stage 11)

*Added 2026-04-10. Source: `sys/advfs_linux/advfs_internal.h`, verified
against commits through R6 review round (kernel/fix-enospc-cascade).*

The Phase 2 design (above) was written before the Linux kernel module
existed. The actual implementation evolved during Phases 3-4. This
appendix documents the **current** lock hierarchy as implemented in the
Stage 11 Linux module.

### Lock Hierarchy (DP-2.L, as implemented)

Acquire in ascending level order. Never acquire a lower-level lock while
holding a higher-level one.

```
Level  Lock              Scope        Protects
-----  ----------------  -----------  ------------------------------------------
  5    domain_lock       per-sb       Phase 4.3: online volume add/remove
  4    sbm_lock          per-volume   SBM rb-tree + on-disk SBM page writes
  4    bmt_alloc_lock    per-volume   BMT cell free list during alloc/free
  3    ftx_lock          per-sb       FTX slot alloc/free only (NOT held across txn)
  3    log_lock          per-sb       Journal record write + commit (held across commit)
  2    xt_lock           per-inode    Extent array mutations (RCU readers don't block)
  2    tagdir_lock       per-sb       Tag directory page I/O during tag alloc/free
  1    inode_lock        per-inode    VFS inode/directory operations (i_rwsem)
```

### Key Differences from Phase 2 Design

| Phase 2 Design | Phase 3+ Implementation | Notes |
|-----------------|------------------------|-------|
| `sbi->alloc_lock` (single) | `vol->sbm_lock` + `vol->bmt_alloc_lock` (per-vol) | Partitioned early (Phase 3.1d) |
| `ii->ai_extent_seq` (seqcount) | `ii->xt_lock` (mutex) + RCU | Concurrency Engineer P0: seqcount lacked writer exclusion |
| `sbi->journal_lock` | `sbi->journal.log_lock` | Moved inside journal struct |
| no scratch_lock in hot path | `sbi->scratch_lock` remains | Still used for BMT page reads |
| `domain_lock` reserved | `domain_lock` reserved | Used in Phase 4.3 online volume ops |

### Forbidden Patterns

- **Hold level 4, acquire level 3:** `bmt_alloc_lock` must be released
  before `ftx_done` (which acquires `log_lock`). See B2 fix (Concurrency Engineer R2).
- **Hold level 3, acquire level 4:** `ftx_start` must be called before
  `bmt_alloc_lock`. See R2-1 fix (Concurrency Engineer R2).
- **Two level-4 locks simultaneously:** `sbm_lock` and `bmt_alloc_lock`
  are peers; never hold both. If needed, acquire in vdIndex order.
- **`ftx_lock` across transaction:** `ftx_lock` protects only the 4-line
  `alloc_slot`/`free_slot` critical section. Never held during pin, done,
  or fail operations.

### Mutex vs. RCU Usage

| Lock | RCU-compatible? | Notes |
|------|----------------|-------|
| `xt_lock` | Yes — readers use `rcu_read_lock()` + `rcu_dereference(ii->xt)` | Writers hold `xt_lock`, use `rcu_assign_pointer()` |
| `sbm_lock` | No — tree mutations not RCU-safe | All SBM access serialized by mutex |
| `tagdir_lock` | No — pin_page requires exclusive access | Tag dir page shared buffer |
| `ftx_lock` | No | Microsecond hold times, not worth RCU |

### R5/R6 Review Additions

**C15 (ARM64 ordering):** Guard variable protocol between `advfs_unlink`
and `advfs_evict_inode` uses `smp_store_release(&ii->tag.num, 0)` (store
side) paired with `smp_load_acquire(&ii->tag.num)` (load side). The
`mcid.cell` plain store is ordered before `tag.num` by the release
barrier. See `advfs_dir.c:1759-1760`, `advfs_inode.c:101`.

**D1 (buffer cache coherence):** `release_pins_clean()` in `advfs_ftx.c`
calls `clear_buffer_uptodate()` before `brelse()` on all pinned
buffer_heads during `ftx_fail`. This prevents stale in-memory data from
surviving an aborted transaction whose undo callbacks wrote via `io.write`
(bypassing the buffer cache).
