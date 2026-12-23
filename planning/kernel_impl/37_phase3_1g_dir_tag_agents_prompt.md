# Phase 3.1g — Directory and Tag Agent Migration (Batch 3, Final)

**Purpose:** Migrate the last 4 Phase 2 journal callers to FTX and delete
`advfs_journal.c`. After this, ALL metadata operations go through the
FTX operational transaction system.

**Usage:** `Read planning/kernel_impl/37_phase3_1g_dir_tag_agents_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/ftx-agents-batch3 main
# ALL work on this branch. Never commit to main.
```

## Context

Phase 3.1a-f are merged. The FTX stack is proven: core engine, Tru64
logger with safe-page protocol, and 11 agents (BMTR_FS_STAT, BMT mcell
alloc, SBM alloc/free, extent update). The RC1 dual-path BMT race is
eliminated. KASAN and LOCKDEP are clean.

**4 callers remain on the Phase 2 physical journal, all in `advfs_dir.c`:**

| Line | Function | Agent to register |
|------|----------|-------------------|
| 245 | `advfs_tag_alloc` — tag dir page write | FTA_BS_TAG_WRITE_V1 (40) |
| 291 | `advfs_tag_free` — tag dir page write | FTA_BS_TAG_WRITE_V1 (40) — same agent, undo is reverse |
| 601 | `advfs_dir_add_entry` — dir page write | FTA_FS_INSERT_V1 (46) |
| 664 | `advfs_dir_remove_entry` — dir page write | FTA_FS_REMOVE_V1 (43) |

After migrating these, `advfs_journal.c` has zero callers and can be deleted.

## Required Reading

1. **`planning/kernel_impl/10_ftx_design.md`** — sections 3, 4, 6
2. **`sys/advfs_linux/advfs_dir.c`** — the 4 call sites listed above
3. **`sys/advfs_linux/advfs_ftx.c`** — FTX API
4. **`sys/advfs_linux/advfs_inode.c`** — how write_inode was migrated (pattern)
5. **`sys/advfs_linux/advfs_alloc.c`** — how SBM agents were migrated (3.1e pattern)

---

## Agent 40: FTA_BS_TAG_WRITE_V1 — Tag Directory Updates

### Callers

**`advfs_tag_alloc`** (line 200-258): Reads tag dir page via `io.read`
into kmalloc buffer, modifies slot (set IN_USE, advance free list),
journals page, writes back via `io.write`.

**`advfs_tag_free`** (line 261-301): Same pattern — reads tag dir page,
clears IN_USE, re-inserts into free list, journals, writes back.

### Migration

Both callers use the same tag dir page and the same agent. The redo/undo
records differ (alloc vs free are inverses).

**Before:**
```c
tdir = kmalloc(sizeof(*tdir), GFP_NOFS);
mutex_lock(&sbi->tagdir_lock);
sbi->io.read(sbi->io.ctx, off, tdir, sizeof(*tdir));
/* modify tdir */
advfs_journal_start(sbi, &txn);
advfs_journal_log_page(&txn, off, tdir, sizeof(*tdir));
advfs_journal_commit(sbi, &txn);
sbi->io.write(sbi->io.ctx, off, tdir, sizeof(*tdir));
mutex_unlock(&sbi->tagdir_lock);
kfree(tdir);
```

**After:**
```c
advfs_ftx_start(sbi, parent, &handle);
mutex_lock(&sbi->tagdir_lock);
bh = advfs_ftx_pin_page(&handle, sbi->tagdir_blk);
tdir = (advfs_tdir_pg_t *)bh->b_data;
/* modify tdir in place */
advfs_ftx_mark_dirty(&handle, bh);
mutex_unlock(&sbi->tagdir_lock);
advfs_ftx_done(sbi, &handle, FTA_BS_TAG_WRITE_V1, &redo, ..., &undo, ...);
```

**Lock ordering:** `tagdir_lock` is level 7 (below `log_lock` level 4).
Must release `tagdir_lock` BEFORE `ftx_done` (which acquires `log_lock`).
Same pattern as the SBM refactor in 3.1e.

**Function signature change:**
```c
int advfs_tag_alloc(struct super_block *sb,
    struct advfs_ftx_handle *parent,  /* NEW */
    advfs_tag_t *tag_out);

void advfs_tag_free(struct super_block *sb,
    struct advfs_ftx_handle *parent,  /* NEW */
    advfs_tag_t *tag);
```

Callers (`advfs_create`, `advfs_unlink`) pass their root handle as parent.

### Redo/Undo Record

```c
struct ftx_tag_rec {
    uint32_t version;           /* 1 */
    uint32_t slot;              /* tag dir slot index */
    advfs_tag_record_t old_val; /* 8 bytes — previous slot state */
    advfs_tag_record_t new_val; /* 8 bytes — new slot state */
};  /* 24 bytes */
```

**Alloc redo:** Set slot to new_val (IN_USE, new seqNo, updated free list head).
**Alloc undo:** Restore slot to old_val (free, old seqNo, old free list head).
**Free redo/undo:** Same struct, reversed old/new.

**Redo callback:**
```c
static int fta_tag_write_redo(struct super_block *sb,
    const void *rec, uint32_t len)
{
    const struct ftx_tag_rec *r = rec;
    /* Read tag dir page, write r->new_val to slot r->slot,
     * update anchor free list head. Write page back. */
}
```

**Undo:** Same but writes `old_val`.

---

## Agent 46: FTA_FS_INSERT_V1 — Directory Entry Add

### Caller

**`advfs_dir_add_entry`** (line 520-611): Reads dir pages via
`advfs_read_dir_page` (which uses `io.read`), finds free slot, writes
entry with byte-swapped fields, journals page, writes back.

### Migration

```c
/* Before: */
advfs_read_dir_page(dir, pg, page_buf);       /* io.read into kmalloc buf */
/* ... find free slot, write entry into page_buf ... */
advfs_journal_start(sbi, &txn);
advfs_journal_log_page(&txn, off, page_buf, ADVFS_PGSZ);
advfs_journal_commit(sbi, &txn);
sbi->io.write(sbi->io.ctx, off, page_buf, ADVFS_PGSZ);

/* After: */
advfs_ftx_start(sbi, parent, &handle);
vdblk = advfs_extent_lookup(dii->xt, dii->xt_count, pg);
bh = advfs_ftx_pin_page(&handle, vdblk);
/* ... find free slot, write entry into bh->b_data ... */
advfs_ftx_mark_dirty(&handle, bh);
advfs_ftx_done(sbi, &handle, FTA_FS_INSERT_V1, &redo, ..., &undo, ...);
```

**Function signature change:**
```c
int advfs_dir_add_entry(struct inode *dir,
    struct advfs_ftx_handle *parent,  /* NEW */
    const char *name, int namelen, advfs_tag_t tag);
```

### Redo/Undo Record

```c
struct ftx_dir_rec {
    uint32_t version;           /* 1 */
    uint32_t dir_tag;           /* parent directory tag.num */
    uint32_t page_idx;          /* directory page index */
    uint32_t entry_offset;      /* byte offset within page */
    uint16_t entry_size;        /* total entry size */
    uint16_t namecount;
    uint32_t child_tag;         /* entry's tag.num */
    uint32_t child_seq;         /* entry's tag.seq */
    char     name[256];         /* name bytes (fixed max, pad with zeros) */
};  /* ~280 bytes max */
```

**NOTE:** Using fixed 256-byte name buffer instead of VLA for simplicity.
Average name is ~12 bytes. The wasted space (~240 bytes) is acceptable
for the operational log (still far smaller than 8K page images).

**Insert redo:** Read dir page, write entry at `entry_offset` with the
given fields. **Insert undo:** Zero the tag_num at `entry_offset` (mark deleted).

---

## Agent 43: FTA_FS_REMOVE_V1 — Directory Entry Remove

### Caller

**`advfs_dir_remove_entry`** (line 619-679): Reads dir pages, finds entry
by name, zeroes `tag_num`, journals page, writes back.

### Migration

Same pattern as insert. Pin the dir page, modify in place, ftx_done.

### Redo/Undo Record

Same `struct ftx_dir_rec`. **Remove redo:** Zero tag_num at offset.
**Remove undo:** Restore the full entry from the undo record (re-insert).

---

## Nesting: The Complete Create Transaction

After 3.1g, `advfs_create` becomes a single atomic FTX transaction:

```
advfs_create:
  ftx_start(ROOT)                             ← new root txn
  ├── advfs_tag_alloc(parent=ROOT)
  │   └── ftx_done(FTA_BS_TAG_WRITE_V1)       ← agent 40
  ├── advfs_mcell_alloc(parent=ROOT)
  │   └── ftx_done(FTA_BS_BMT_ALLOC_MCELL_V1) ← agent 7 (3.1d)
  ├── advfs_dir_add_entry(parent=ROOT)
  │   └── ftx_done(FTA_FS_INSERT_V1)           ← agent 46
  └── ftx_done(ROOT, FTA_FS_CREATE_V1)         ← commits everything
```

All child operations are buffered. Only the root `ftx_done` writes
operational log records and flushes to disk. If ANY step fails,
`ftx_fail` calls undo for each completed child in reverse order:
- Undo dir_add (remove entry) → undo mcell_alloc (free mcell) → undo tag_alloc (free tag)

Similarly, `advfs_unlink`:
```
advfs_unlink:
  ftx_start(ROOT)
  ├── advfs_dir_remove_entry(parent=ROOT)
  │   └── ftx_done(FTA_FS_REMOVE_V1)           ← agent 43
  ├── advfs_tag_free(parent=ROOT)               ← if nlink → 0
  │   └── ftx_done(FTA_BS_TAG_WRITE_V1)        ← agent 40
  └── ftx_done(ROOT, FTA_FS_REMOVE_V1)
```

And `advfs_rename`:
```
advfs_rename:
  ftx_start(ROOT)
  ├── advfs_dir_remove_entry(new_dir, target)   ← if replace
  ├── advfs_dir_add_entry(new_dir, source_name)
  ├── advfs_dir_remove_entry(old_dir, source_name)
  └── ftx_done(ROOT)                            ← all atomic
```

### Wire Root Transactions in VFS Operations

Update `advfs_create`, `advfs_unlink`, `advfs_mkdir`, `advfs_rmdir`,
`advfs_rename`, `advfs_link` to start a root FTX transaction and pass
the handle to all sub-operations:

```c
static int advfs_create(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, umode_t mode, bool excl)
{
    struct advfs_sb_info *sbi = ADVFS_SB(dir->i_sb);
    struct advfs_ftx_handle root_handle;
    advfs_tag_t tag;
    advfs_mcell_id_t mcid;
    int err;

    err = advfs_ftx_start(sbi, NULL, &root_handle);
    if (err) return err;

    err = advfs_tag_alloc(dir->i_sb, &root_handle, &tag);
    if (err) goto fail;

    err = advfs_mcell_alloc(dir->i_sb, &root_handle, tag, &mcid);
    if (err) goto fail;

    err = advfs_dir_add_entry(dir, &root_handle,
        dentry->d_name.name, dentry->d_name.len, tag);
    if (err) goto fail;

    /* ... instantiate inode, mark_inode_dirty ... */

    err = advfs_ftx_done(sbi, &root_handle, FTA_FS_CREATE_V1,
        NULL, 0, NULL, 0);  /* root has no payload — children carry data */
    if (err) goto fail;

    return 0;

fail:
    advfs_ftx_fail(sbi, &root_handle);
    /* ftx_fail calls undo for each completed child, in reverse */
    return err;
}
```

---

## Delete advfs_journal.c

After all 4 callers are migrated, `advfs_journal.c` has zero callers.

1. Remove `advfs_journal.o` from `Kbuild`
2. Remove `advfs_journal_start/log_page/commit/abort` declarations from
   `advfs_internal.h`
3. Remove `advfs_journal_init/destroy/replay` calls from `advfs_super.c`
   (replaced by `advfs_log_init/shutdown` from 3.1b)
4. Remove `struct advfs_txn` and `struct advfs_pj_page` from `advfs_internal.h`
5. Delete `sys/advfs_linux/advfs_journal.c`

**Verify:** `grep -r 'advfs_journal' sys/advfs_linux/` returns zero hits
(excluding archive/ docs).

---

## Also Register: FTA_FS_LINK_V1 (47)

`advfs_link` adds a directory entry + increments nlink. Currently uses
`advfs_dir_add_entry` (which we're migrating to agent 46). The link
operation itself gets agent 47 as the root transaction:

```
advfs_link:
  ftx_start(ROOT, FTA_FS_LINK_V1)
  ├── advfs_dir_add_entry(parent=ROOT)
  │   └── ftx_done(FTA_FS_INSERT_V1)
  └── ftx_done(ROOT, FTA_FS_LINK_V1)
```

Redo: increment nlink. Undo: decrement nlink + remove entry.

---

## Files to Modify

| File | Changes |
|------|---------|
| `advfs_dir.c` | Migrate tag_alloc, tag_free, dir_add_entry, dir_remove_entry to FTX. Add parent handle params. Wire root FTX in create/unlink/mkdir/rmdir/rename/link. Register agents 40, 43, 46, 47 with redo/undo callbacks. |
| `advfs_internal.h` | Add ftx_tag_rec, ftx_dir_rec structs. Update function signatures. Remove advfs_journal_* declarations. Remove struct advfs_txn, struct advfs_pj_page. |
| `advfs_super.c` | Remove advfs_journal_init/destroy/replay calls (already replaced by advfs_log_init/shutdown). |
| `Kbuild` | Remove `advfs_journal.o` |

## Files to Delete

| File | Reason |
|------|--------|
| `advfs_journal.c` | Zero callers after migration. Phase 2 physical journal fully replaced. |

---

## Lock Ordering for Tag Dir and Dir Pages

```
tagdir_lock release → ftx_done (log_lock acquisition)
```

Same pattern as sbm_lock in 3.1e: hold tagdir_lock only for the in-place
buffer modification, release BEFORE calling ftx_done.

For dir pages: no dedicated lock. The VFS holds `dir->i_rwsem` exclusive
during create/unlink/rename. The `ftx_pin_page` holds the buffer_head.

---

## Safety Rules

1. **Lock ordering:** tagdir_lock released before ftx_done
2. **Undo = exact inverse.** Insert undo removes entry. Alloc undo frees tag.
3. **Idempotent redo.** Absolute values.
4. **GFP_NOFS** everywhere
5. **ftx_fail rollback.** If dir_add fails after tag_alloc succeeded, ftx_fail
   must undo the tag_alloc (reverse order).
6. **No dangling advfs_journal references.** grep to verify zero hits after deletion.

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module
# Directory ops — now fully on FTX
./test_create_file.sh
./test_create_many.sh
./test_mkdir.sh
./test_rmdir.sh
./test_unlink.sh
./test_rename.sh
./test_rename_overwrite.sh
./test_link.sh

# Regression — write path still works
./test_write_overwrite.sh
./test_write_append.sh
./test_extend_file.sh

# Stress — mixed workload fully on FTX now
./test_ftx_mixed_dual_path.sh  # should PASS (no more Phase 2 callers)
./test_ftx_rc1_regression.sh
./test_fill_disk.sh

# Full suite
./run_all.sh

# Verify advfs_journal.c is truly dead
grep -r 'advfs_journal' sys/advfs_linux/*.c sys/advfs_linux/*.h | grep -v archive
# Expected: zero hits

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. All Phase 2 + Phase 3 tests pass
2. advfs_journal.c deleted, zero references remain
3. create/unlink/mkdir/rmdir/rename/link all work under FTX
4. ftx_fail rollback works (partial create → clean undo)
5. Zero KASAN/LOCKDEP/UBSAN
6. advfsdb verify clean after stress

## Commit Strategy

On `kernel/ftx-agents-batch3`:

1. `kernel: register tag dir agent (40), migrate tag_alloc and tag_free to FTX`
2. `kernel: register dir entry agents (43, 46, 47), migrate dir_add/remove to FTX`
3. `kernel: wire root FTX transactions in create, unlink, mkdir, rmdir, rename, link`
4. `kernel: delete advfs_journal.c — all callers migrated to FTX`

## What NOT To Do

- Do NOT implement recovery (3.2)
- Do NOT add multi-extent support
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
