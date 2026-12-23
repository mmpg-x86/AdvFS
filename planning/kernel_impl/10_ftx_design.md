# FTX Operational Transaction System — Phase 3 Design Document

**Checkpoint:** DP-3.0 (must be approved before Phase 3 coding begins)
**Date:** 2026-04-01
**Status:** APPROVED (R1) — all 6 reviewers, conditions addressed below
**Replaces:** Phase 2 physical journal (`advfs_pj_page` format)

---

## 1. Executive Summary

FTX (Fault Tolerant Transaction) is AdvFS's operational redo/undo
transaction system.  It replaces the Phase 2 physical journal (which
logs full 8K page images) with compact operational records (~20-100
bytes each) that describe metadata mutations logically.  This enables
atomic multi-step operations (create = tag alloc + mcell alloc + SBM
alloc + dir insert — all or nothing), nested transactions (max depth
6), and efficient 4-pass recovery.  FTX is also the foundation for
Phase 4 COW clones (copy-on-write requires transactional extent
splitting).

---

## 2. Architecture Overview

```
VFS operation (create, unlink, rename, write-extend)
  │
  ├─ advfs_ftx_start(parent=FTX_NILH)  → allocate root txn slot
  │    │
  │    ├─ advfs_ftx_start(parent)       → child txn (tag alloc)
  │    │    ├─ advfs_ftx_pin_page(handle, bmt_blk)
  │    │    ├─ modify tagdir page in buffer
  │    │    └─ advfs_ftx_done(handle, FTA_BS_TAG_WRITE_V1, undo_rec, redo_rec)
  │    │         → log redo + undo records for this sub-operation
  │    │
  │    ├─ advfs_ftx_start(parent)       → child txn (mcell alloc)
  │    │    └─ ... pin, modify, done(FTA_BS_BMT_ALLOC_MCELL_V1) ...
  │    │
  │    ├─ advfs_ftx_start(parent)       → child txn (dir insert)
  │    │    └─ ... pin, modify, done(FTA_FS_INSERT_V1) ...
  │    │
  │    └─ advfs_ftx_done(root)          → COMMIT
  │         → all log records flushed to log bitfile
  │         → pinned metadata buffers released for writeback
  │
  └─ VFS returns to userspace
```

**Key differences from Phase 2 physical journal:**
- Records are operational (~50 bytes) not physical (8192 bytes)
- One root txn holds multiple nested child operations atomically
- Undo support: `ftx_fail` rolls back partial operations
- Recovery replays operations, not raw page images

---

## 3. Agent Inventory

### 3.1 IMPLEMENT (25 agents — needed for single-volume RW)

| ID | Name | Modifies | Redo | Undo | Pass |
|----|------|----------|------|------|------|
| 5 | FTA_BS_BMT_PUT_REC_V1 | mcell record | Record bytes + offset | Old record bytes | META |
| 6 | FTA_BS_BMT_FREE_MCELL_V1 | BMT free list | cell_id + page | prev chain state | META |
| 7 | FTA_BS_BMT_ALLOC_MCELL_V1 | BMT free list | cell_id + page | cell_id (to free) | META |
| 8 | FTA_BS_BMT_ALLOC_LINK_MCELL_V1 | BMT chain | cell_id + chain link | unlink info | META |
| 13 | FTA_BS_DEL_DELETE_V1 | Extent + SBM | extents to free | extents allocated | META |
| 14 | FTA_BS_DEL_DEFERRED_V1 | delLink list | new head | old head | META |
| 17 | FTA_BS_XTNT_UPD_REC_V1 | BSR_XTNTS | new extent array | old extent array | META |
| 18 | FTA_BS_XTNT_CRE_REC | BSR_XTNTS | new record | (remove record) | META |
| 19 | FTA_BS_XTNT_CRE_XTRA_REC_V1 | BSR_XTRA_XTNTS | new overflow | (remove overflow) | META |
| 33 | FTA_BS_SBM_ALLOC_BITS_V1 | SBM bitmap | cluster + count | cluster + count | META |
| 34 | FTA_BS_STG_ADD_V1 | Bitfile storage | alloc params | dealloc params | META |
| 35 | FTA_BS_STG_REMOVE_V1 | Bitfile storage | dealloc params | alloc params | META |
| 36 | FTA_BS_SBM_DEALLOC_BITS_V1 | SBM bitmap | cluster + count | cluster + count | META |
| 40 | FTA_BS_TAG_WRITE_V1 | Tag dir slot | new tag record | old tag record | META |
| 41 | FTA_BS_TAG_EXTEND_TAGDIR_V1 | Tag dir | new page count | old page count | META |
| 42 | FTA_BS_TAG_PATCH_FREELIST_V1 | Tag dir free list | new head | old head | META |
| 43 | FTA_FS_REMOVE_V1 | Dir entry | entry offset + page | entry data | DATA |
| 44 | FTA_FS_UPDATE_V1 | BMTR_FS_STAT | new stat fields | old stat fields | DATA |
| 45 | FTA_FS_CREATE_V1 | (root txn) | — | — | — |
| 46 | FTA_FS_INSERT_V1 | Dir entry | entry data + page | entry offset | DATA |
| 47 | FTA_FS_LINK_V1 | Dir entry + nlink | entry + nlink | entry offset + old nlink | DATA |
| 1 | FTA_BS_BFS_CREATE_V1 | Fileset | fileset attrs | (remove fileset) | META_META |

### 3.2 RESERVE (10 agents — Phase 4 COW)

| ID | Name | Purpose |
|----|------|---------|
| 2 | FTA_BS_BFS_UNLINK_CLONE_V1 | Unlink clone fileset |
| 4 | FTA_BS_BFS_CLONE_V1 | Clone fileset (COW) |
| 31 | FTA_BS_SHA_SHADOW_V1 | Clone shadow extent |
| 32 | FTA_BS_SHA_BITFILE_TYPE_V1 | Change clone type |
| 142 | FTA_BS_BMT_CLONE_MCELL_V1 | Clone mcell |

### 3.3 SKIP (~121 agents)

CFS cluster ops, vfast migration, quota, ACL, stripe, NUMA — not
needed for single-volume non-clustered filesystem.

---

## 4. Redo/Undo Record Formats

Every record starts with a `version` field (Transaction Reviewer R2 mandate) for
Phase 4 extensibility.

```c
/* SBM allocation (agents 33, 36) */
struct ftx_sbm_rec {
    uint32_t version;           /* 1 */
    uint32_t vd_index;
    uint32_t start_cluster;
    uint32_t count;
    uint32_t _reserved[2];     /* Phase 4: COW refcount */
};  /* 24 bytes */

/* Tag directory write (agent 40) */
struct ftx_tag_rec {
    uint32_t version;
    uint32_t slot;              /* tag dir slot index */
    advfs_tag_record_t old_val; /* 8 bytes */
    advfs_tag_record_t new_val; /* 8 bytes */
};  /* 24 bytes */

/* BMT mcell alloc/free (agents 6, 7) */
struct ftx_mcell_rec {
    uint32_t version;
    uint32_t page;              /* BMT page index */
    uint32_t cell;              /* cell index within page */
    uint32_t prev_free_cell;    /* for undo: restore free list */
    uint32_t prev_free_count;
};  /* 20 bytes */

/* Extent update (agent 17) */
struct ftx_xtnt_rec {
    uint32_t version;
    uint32_t tag_num;
    uint16_t old_xcnt;
    uint16_t new_xcnt;
    advfs_extent_t old_xt[2];   /* 16 bytes */
    advfs_extent_t new_xt[2];   /* 16 bytes */
    uint32_t _reserved[2];     /* Phase 4: COW extent split */
};  /* 48 bytes */

/* Directory entry insert/remove (agents 43, 46) — VLA for names */
struct ftx_dir_rec {
    uint32_t version;
    uint32_t dir_tag;           /* parent directory tag */
    uint32_t page_idx;          /* directory page index */
    uint32_t entry_offset;      /* byte offset within page */
    uint16_t entry_size;
    uint16_t namecount;
    uint32_t child_tag;         /* entry's tag.num */
    uint32_t child_seq;         /* entry's tag.seq */
    char     name[];            /* VLA: namecount bytes (avg ~12) */
};  /* ~40 bytes typical (was ~280 with fixed array) */

/* BMTR_FS_STAT update (agent 44) */
struct ftx_stat_rec {
    uint32_t version;
    uint32_t tag_num;
    uint64_t old_size;
    uint64_t new_size;
    uint32_t old_mode;
    uint32_t new_mode;
    uint32_t old_nlink;
    uint32_t new_nlink;
};  /* 40 bytes */
```

Typical transaction sizes:
- create: ~400 bytes total (tag + mcell + dir + stat records)
- unlink: ~300 bytes
- write-extend: ~100 bytes (SBM + extent + stat)
- rename: ~600 bytes (2x dir entries + 2x stat updates)

Compare: Phase 2 physical journal logs ~24K per create (3 × 8K pages).

**Agent Contract (mandatory for all 25 agents):**
- Every `redo_fn` must be **idempotent**: `Redo(Redo(x)) == Redo(x)`.
  Recovery may replay the same record multiple times.
- Every `undo_fn` must be the **exact inverse** of `redo_fn`.
- Records store **absolute values** (new_nlink=1), not deltas (nlink-=1).
  This ensures idempotency during recovery replay.
- Every record has a `version` field as the first word (Phase 4 extensibility).

---

## 5. Recovery Pass Mapping

| Pass | Name | Direction | Agents | Purpose |
|------|------|-----------|--------|---------|
| 0 | UNDO | Backward | All incomplete txns | Roll back uncommitted operations |
| 1 | META_META | Forward | Agent 1 (BFS_CREATE) | Rebuild fileset metadata |
| 2 | META | Forward | Agents 5-42 | Rebuild BMT, extents, SBM, tagdir |
| 3 | DATA | Forward | Agents 43-47 | Rebuild directory entries, file stats |

**Log-end discovery (after crash, tail position unknown):**
1. Scan forward for LSN monotonicity break (torn page: sector LSNs
   don't match header LSN via safe-page protocol)
2. Binary search on LSN to find exact wraparound point
3. Tail = page after last valid page

**Undo pass (interleaved concurrent transactions):**
1. Forward scan: build set of `txn_id`s with root-done records (committed)
2. Backward scan from tail: for each record, check if `txn_id` is
   in committed set. If yes: skip. If no: call `undo_fn`.
3. This handles interleaved committed and uncommitted transactions.

**Redo passes:** Scan forward from oldest committed transaction. Each
agent's `redo_fn` called in the correct pass order.

**Log-full during recovery:**
```c
if (log_full_during_replay) {
    advfs_warn(sb, "log full during recovery, remounting read-only");
    sb->s_flags |= SB_RDONLY;
    return -EUCLEAN;  /* admin must run fsck offline */
}
```

---

## 6. Nesting Model

```
advfs_create:
  ROOT (FTA_FS_CREATE_V1, level 0)
  ├── FTA_BS_TAG_WRITE_V1 (level 1)
  ├── FTA_BS_BMT_ALLOC_MCELL_V1 (level 1)
  ├── FTA_BS_SBM_ALLOC_BITS_V1 (level 1) — mcell data page
  ├── FTA_FS_INSERT_V1 (level 1)
  └── FTA_FS_UPDATE_V1 (level 1) — parent dir mtime

advfs_unlink:
  ROOT (FTA_FS_REMOVE_V1, level 0)
  ├── FTA_FS_UPDATE_V1 (level 1) — update nlink
  ├── FTA_BS_DEL_DEFERRED_V1 (level 1) — if nlink=0
  └── FTA_FS_UPDATE_V1 (level 1) — parent dir mtime

advfs_rename:
  ROOT (level 0)
  ├── FTA_FS_REMOVE_V1 (level 1) — remove target if replace
  ├── FTA_FS_INSERT_V1 (level 1) — add to new dir
  ├── FTA_FS_REMOVE_V1 (level 1) — remove from old dir
  └── FTA_FS_UPDATE_V1 (level 1) — parent dir stats ×2

advfs_write (extend):
  ROOT (level 0)
  ├── FTA_BS_SBM_ALLOC_BITS_V1 (level 1)
  ├── FTA_BS_XTNT_UPD_REC_V1 (level 1)
  └── FTA_FS_UPDATE_V1 (level 1) — i_size
```

Max nesting depth in practice: **4** (create → mcell_alloc → bmt_grow
→ sbm_alloc).  Implement with `FTX_MX_NEST = 6` for safety margin.
OG supports 11 — we can increase if needed.

---

## 7. Log Format and Safe-Page Protocol

Use the existing `advfs_log_pg_t` from `ods.h` (Tru64-compatible):

- Header (32B): `thisPageLSN`, `pgType=FTXLOG`, `pgSafe`, `curLastRec`
- Data (8088B): packed `advfs_log_rec_hdr_t` + agent records
- Trailer (72B): `lsnOverwriteVal[15]`, `pgType`, `dmnId`

Safe-page protocol: `lgr_make_pg_safe()` stamps `thisPageLSN` into
the first word of each 512-byte sector within the page, saving
originals in `lsnOverwriteVal[]`.  On read, `lgr_restore_pg()` reverses.
Detects torn writes (partial sector writes leave mismatched LSNs).

**Migration from Phase 2:** Option **(B)** — reformat log on first
mount after Phase 3 upgrade.  Requires clean unmount on Phase 2 first.
If the Phase 2 log has a `ADVFS_PJ_MAGIC` page at offset 0, reformat
to `advfs_log_pg_t`.  If it has `ADVFS_PGT_FTXLOG`, it's already Phase 3.

---

## 8. Log Space Management

- Default: 512 pages (4 MB).  Not configurable in Phase 3.
- Circular buffer: `head_pg` (oldest active) / `tail_pg` (next write)
- Log-full: block new `ftx_start` until checkpoint advances `head_pg`
  - Checkpoint: flush all dirty metadata pages whose log records are
    before `head_pg`, then advance `head_pg`
  - Deadlock prevention: checkpoint thread never acquires `sbm_lock`
    or `bmt_alloc_lock` (per DP-2.L, `log_lock` is above both)
- Checkpoint triggers: on `sync_fs`, on `fsync`, when log is >75% full
- `advfs_sync_fs`: force checkpoint, flush all
- `advfs_file_fsync`: flush inode's dirty pages, commit pending txn

---

## 9. Locking Design

```
Level  Lock                     Type      Protects
─────  ───────────────────────  ────────  ──────────────────────────
  1    sb->s_umount             rwsem     mount/umount
  2    inode->i_rwsem           rwsem     file data, dir entries
  3    sbi->ftx_lock            mutex     txn table slot alloc (short)
  4    sbi->journal.log_lock    mutex     log page writes
  5    sbi->alloc_lock          mutex     SBM + mcell + tagdir (merged)
  6    sbi->scratch_lock        mutex     BMT scratch buffer
  7    folio lock               bit lock  page cache
  8    buffer_head lock         spinlock  block I/O
```

**Delta from DP-2.L:** Added `ftx_lock` at level 3 (NEW). Kept
`alloc_lock` merged per Btrfs Reviewer's Phase 2.2 decision (SBM + mcell +
tagdir under one lock). `ftx_lock` is held only for microseconds
during slot allocation — not across the transaction.

**Child `ftx_done` buffering:** Child operations buffer redo/undo records
in the transaction state. Only root `ftx_done` acquires `log_lock`
(level 4) to write all records atomically. This preserves lock ordering:
FS locks released before log write.

Rules:
- `ftx_pin_page` can be called under `alloc_lock` (level 5) — yes
- One root txn per thread — no cross-VFS-op transactions
- Children complete before parent — enforced: `ftx_done(parent)` checks
  `open_children == 0`, WARN_ON_ONCE if not
- Deadlock: single root per thread, children always complete first

---

## 10. Pin-Page Model

```c
/* Phase 3: pin-page replaces Phase 2 read-modify-write */
handle = advfs_ftx_start(parent, FTA_BS_TAG_WRITE_V1);

bh = advfs_ftx_pin_page(handle, tagdir_blk + td_page);
/* bh->b_data is now pinned — writeback blocked until commit */

/* Modify in place */
tdir = (advfs_tdir_pg_t *)bh->b_data;
tdir->tMapA[slot].u.inuse.seqNo |= ADVFS_TD_IN_USE;

/* Done: logs redo + undo records */
advfs_ftx_done(handle, &undo_rec, &redo_rec);
/* bh released for writeback after log flush */
```

Pin-page implementation (jbd2 pattern, NOT custom buffer flags):
- `sb_bread` the page, move buffer_head to per-transaction buffer list
- Transaction holds reference — writeback cannot reclaim the buffer
- On root `ftx_done`: log records written, buffers moved back to
  normal writeback list, `brelse`
- Write-ahead: log flush BEFORE releasing buffers to writeback

**Important:** Pin-page is for METADATA buffers only (BMT, SBM, tagdir,
directory pages). Data pages are managed by iomap, not FTX.

**Uninitialized data blocks:** After extent allocation + FTX commit,
the extent map on disk points to newly allocated blocks. If the system
crashes before data is written, those blocks contain stale data from
a previous file. Phase 4 adds `IOMAP_UNWRITTEN` extent type to
zero-fill on read until data write completes.

**`ftx_fail` lifecycle:**
1. Walk children of the failing transaction in reverse order
2. For each child that called `ftx_done`: invoke agent's `undo_fn`
3. Release all pinned buffers WITHOUT marking dirty (discard changes)
4. Release transaction slot, log space reservation
5. Return error to caller

---

## 11. Migration Path (Phase 2 → Phase 3)

1. Add `advfs_ftx_*` API alongside existing `advfs_journal_*`
2. Register first agent (`FTA_FS_UPDATE_V1`) → migrate `write_inode`
3. One agent at a time: register, migrate callers, test, review
4. After all agents migrated: remove `advfs_journal.c` (Phase 2)
5. Log format: detect Phase 2 magic → reformat on first RW mount

Each migration step is one branch → review → test → merge cycle.
Dual-mode: both APIs coexist during migration.

---

## 12. Implementation Phases

```
3.1a  FTX core engine (start/done/fail/pin_page)       ~600 lines
      + root-done callback dispatch table
3.1b  Logger rewrite (Tru64 log format, safe-page)      ~1200 lines
      (safe-page protocol is complex — REQUIRED per reviewer consensus)
3.1c  First agent: FTA_FS_UPDATE_V1 (write_inode)       ~100 lines
3.1d  BMT agents (5-10)                                  ~300 lines
3.1e  SBM agents (33, 36)                                ~200 lines
3.1f  Extent agents (17-19)                              ~300 lines
3.1g  Dir/tag agents (40-47)                             ~500 lines
3.2   Recovery engine (undo + 3 redo passes)             ~1500 lines
      (log-end discovery, interleaved txn handling, 4 passes)
3.3   Dirty mount detection + auto-replay                ~100 lines
3.4   Gate testing (dm-log-writes, fsstress 300s)        test-only
                                                   Total: ~4800 lines
```

Each sub-task: branch → review → VM test → merge.

---

## 13. Risk Assessment

| Risk | Impact | Mitigation |
|------|--------|------------|
| Recovery bugs → data loss | Critical | dm-log-writes at every sub-phase gate |
| Agent redo/undo mismatch | Critical | Paired unit tests: do → undo → verify |
| Log-full deadlock | High | Pre-reserve space; checkpoint thread lock-free |
| Nesting overflow | Medium | Static depth check, fail at depth > 6 |
| Phase 2→3 migration breaks images | High | Detect format magic, dual-mode |
| COW extension field overhead | Low | Reserved zeros, no runtime cost |

---

## 14. Reviewer Consensus (all 6 unanimous)

1. **Safe-page protocol: IMPLEMENT.** Modern SSDs have atomic 4K but
   not 8K writes.  dm-crypt/loopback break atomicity.  ~100 lines.

2. **Nesting depth: 6.** Max practical depth is 4.  50% margin.
   `WARN_ON_ONCE` on depth violation, not `BUG_ON`.

3. **Undo records: MANDATORY for all agents.** Uniform recovery engine.
   ~20 bytes per undo record.  Phase 4 can optimize if profiling justifies.

4. **Root-done callbacks: IMPLEMENT in 3.1a.** Needed for deferred
   delete (agent 14).  ~20-50 lines dispatch table.  Run after log
   flush, outside any lock.

5. **Log-full during recovery: WARN + SKIP + SB_RDONLY.** Not panic.
   Admin runs fsck offline.  Matches ext4 `errors=remount-ro`.
