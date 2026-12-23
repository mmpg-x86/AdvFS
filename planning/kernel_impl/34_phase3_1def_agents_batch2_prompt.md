# Phase 3.1d+3.1e+3.1f — BMT, SBM, and Extent Agent Migration (Batch 2)

**Purpose:** Migrate BMT mcell alloc/free, SBM alloc/free, and extent updates
from Phase 2 journal / bare io.write to FTX operational transactions.

**Usage:** `Read planning/kernel_impl/34_phase3_1def_agents_batch2_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/ftx-agents-batch2 main
# ALL work on this branch. Never commit to main.
```

## Context

Phase 3.1a-c are merged: FTX core engine, Tru64 operational logger with
safe-page protocol, and first agent (FTA_FS_UPDATE_V1 for write_inode).

The KASAN investigation is complete and the corruption fix (reserved-block
guard + evict_inode SBM free) is merged. The dual-path BMT race (RC1) will
be eliminated by THIS batch — once `advfs_mcell_alloc` uses `ftx_pin_page`
instead of `io.read/io.write`, all BMT access goes through buffer_head.

**Remaining Phase 2 journal callers (all in advfs_dir.c):**

| Line | Function | Journal calls | This batch? |
|------|----------|---------------|-------------|
| 245 | `advfs_tag_alloc` | 3 | No (3.1g) |
| 291 | `advfs_tag_free` | 3 | No (3.1g) |
| 435 | `advfs_mcell_alloc` BMT write | 3 | **YES (3.1d)** |
| 533 | `advfs_dir_add_entry` | 3 | No (3.1g) |
| 596 | `advfs_dir_remove_entry` | 3 | No (3.1g) |

**Bare io.write callers (advfs_alloc.c):**

| Line | Function | This batch? |
|------|----------|-------------|
| 124 | `sbm_write_page` | **YES (3.1e)** |

## Required Reading

1. **`planning/kernel_impl/10_ftx_design.md`** — sections 3, 4, 6, 9
2. **`sys/advfs_linux/advfs_ftx.c`** — FTX core API
3. **`sys/advfs_linux/advfs_inode.c`** — how 3.1c migrated write_inode
4. **`sys/advfs_linux/advfs_dir.c:307-446`** — `advfs_mcell_alloc`
5. **`sys/advfs_linux/advfs_alloc.c:276-387`** — `advfs_extent_alloc/free`
6. **`sys/advfs_linux/advfs_internal.h`** — current FTX structures

## The Migration Pattern

**Before (Phase 2):**
```c
buf = kmalloc(PAGE_SIZE, GFP_NOFS);
io->read(ctx, offset, buf, PAGE_SIZE);
/* modify buf */
advfs_journal_start(sbi, &txn);
advfs_journal_log_page(&txn, offset, buf, PAGE_SIZE);
advfs_journal_commit(sbi, &txn);
io->write(ctx, offset, buf, PAGE_SIZE);
kfree(buf);
```

**After (FTX):**
```c
advfs_ftx_start(sbi, parent, &handle);
bh = advfs_ftx_pin_page(&handle, blk);
/* modify bh->b_data in place */
advfs_ftx_mark_dirty(&handle, bh);
advfs_ftx_done(sbi, &handle, AGENT_ID, &redo, redo_len, &undo, undo_len);
```

---

## Sub-task 3.1d: BMT Agent — FTA_BS_BMT_ALLOC_MCELL_V1 (7)

### Caller: `advfs_mcell_alloc()` in `advfs_dir.c:307-446`

Current flow: lock bmt_alloc_lock → scan BMT pages via io->read →
take free cell → journal_start/log_page/commit → io.write → unlock.

**Migration:** Replace io.read scan with pin_page once target found.
Replace journal calls with ftx_done. Add parent handle parameter.

**THIS FIXES RC1:** `advfs_mcell_alloc` switches from io.read/io.write
(copy semantics) to ftx_pin_page (buffer_head in-place). No more
dual-path race with write_inode on the same BMT page.

**Redo record:**
```c
struct ftx_mcell_rec {
    uint32_t version;           /* 1 */
    uint32_t bmt_page;
    uint32_t cell;
    uint32_t prev_free_cell;    /* undo: restore free list */
    uint32_t prev_free_count;
};  /* 20 bytes */
```

Also register stubs for agents 5, 6, 8 (not called yet).

---

## Sub-task 3.1e: SBM Agents (33, 36)

### Caller: `advfs_extent_alloc()` in `advfs_alloc.c:276-316`

Current: bare `sbm_write_page` → `io.write` under `sbm_lock`. No journal.

**Lock ordering challenge:** `sbm_lock` is level 5, `log_lock` (inside
ftx_done) is level 4. Cannot call ftx_done under sbm_lock.

**Solution:** Separate rb-tree update (under sbm_lock) from on-disk SBM
write (under FTX):

```c
int advfs_extent_alloc(sbi, parent, count, vdblk_out)
{
    /* Step 1: rb-tree update under sbm_lock (in-memory only) */
    mutex_lock(&sbi->sbm_lock);
    fr = find_best_fit(...);
    start = fr->start;
    /* update rb-tree */
    mutex_unlock(&sbi->sbm_lock);

    /* Step 2: SBM page write under FTX (sbm_lock NOT held) */
    advfs_ftx_start(sbi, parent, &handle);
    bh = advfs_ftx_pin_page(&handle, sbi->sbm_blk + pg_idx);
    /* set bits in bh->b_data */
    advfs_ftx_mark_dirty(&handle, bh);
    advfs_ftx_done(sbi, &handle, FTA_BS_SBM_ALLOC_BITS_V1, ...);

    /* If ftx_done fails: restore rb-tree */
}
```

**Redo record:**
```c
struct ftx_sbm_rec {
    uint32_t version;           /* 1 */
    uint32_t vd_index;          /* 1 (single volume) */
    uint32_t start_cluster;
    uint32_t count;
    uint32_t _reserved[2];     /* Phase 4 COW */
};  /* 24 bytes */
```

Same pattern for `advfs_extent_free` with agent 36 (redo clears, undo sets).

---

## Sub-task 3.1f: Extent Agent — FTA_BS_XTNT_UPD_REC_V1 (17)

Currently write_inode persists both BMTR_FS_STAT (agent 44) and BSR_XTNTS
in one transaction. Split: agent 44 for stats, agent 17 for extents as a
child transaction.

**Redo record:**
```c
struct ftx_xtnt_rec {
    uint32_t version;           /* 1 */
    uint32_t tag_num;
    uint16_t old_xcnt;
    uint16_t new_xcnt;
    advfs_extent_t old_xt[2];   /* 16 bytes */
    advfs_extent_t new_xt[2];   /* 16 bytes */
    uint32_t _reserved[2];     /* Phase 4 COW */
};  /* 48 bytes */
```

Also register stubs for agents 18, 19 (multi-extent, not called yet).

---

## Function Signature Changes

```c
int advfs_extent_alloc(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent,  /* NEW */
    uint32_t count, uint32_t *vdblk_out);

int advfs_extent_free(struct advfs_sb_info *sbi,
    struct advfs_ftx_handle *parent,  /* NEW */
    uint32_t vdblk, uint32_t count);

int advfs_mcell_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent,  /* NEW */
    advfs_tag_t tag, advfs_mcell_id_t *mcid_out);
```

Callers without a parent pass NULL (starts own root transaction).
Update callers in advfs_iomap.c, advfs_dir.c, advfs_inode.c.

## Files to Modify

| File | Changes |
|------|---------|
| `advfs_alloc.c` | Refactor extent_alloc/free lock ordering, add SBM agent callbacks |
| `advfs_dir.c` | Refactor mcell_alloc to use pin_page + ftx_done |
| `advfs_inode.c` | Split write_inode: agent 44 for stats, child txn agent 17 for extents |
| `advfs_ftx.c` | Register agents 5-8, 17-19, 33, 36 |
| `advfs_internal.h` | Add record structs, update function signatures |
| `advfs_iomap.c` | Update extent_alloc call signature |

## Safety Rules

1. Lock ordering: sbm_lock(5) released BEFORE ftx_done (log_lock level 4)
2. Undo on FTX failure: restore rb-tree
3. Idempotent redo: absolute values, not deltas
4. GFP_NOFS everywhere
5. brelse every pin on all paths
6. Record version = 1

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module
./test_write_overwrite.sh
./test_write_append.sh
./test_extend_file.sh
./test_create_file.sh
./test_create_many.sh
./test_unlink.sh
./test_fill_disk.sh
./test_kasan_mcell_find_rec.sh
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. All Phase 2 tests pass — no regressions
2. Zero KASAN (RC1 eliminated)
3. Zero LOCKDEP (sbm_lock / log_lock ordering correct)
4. advfsdb verify clean after stress
5. test_kasan_mcell_find_rec.sh PASS

## Commit Strategy

On `kernel/ftx-agents-batch2`:

1. `kernel: register BMT agents (5-8), migrate advfs_mcell_alloc to FTX`
2. `kernel: register SBM agents (33,36), refactor extent_alloc lock ordering`
3. `kernel: register extent agents (17-19), split write_inode extent update`
4. `kernel: update extent_alloc/free/mcell_alloc signatures for FTX handle`

## What NOT To Do

- Do NOT migrate dir_add_entry, dir_remove_entry, tag_alloc, tag_free (3.1g)
- Do NOT delete advfs_journal.c
- Do NOT implement recovery (3.2)
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
