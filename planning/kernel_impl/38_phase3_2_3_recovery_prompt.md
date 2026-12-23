# Phase 3.2 + 3.3 — Recovery Engine + Dirty Mount Detection

**Purpose:** Implement FTX crash recovery (undo incomplete transactions,
redo committed ones) and dirty mount detection. After this, the filesystem
can survive crashes without corruption.

**Usage:** `Read planning/kernel_impl/38_phase3_2_3_recovery_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/ftx-recovery main
# ALL work on this branch. Never commit to main.
```

## Context

Phase 3.1 is complete: 15 FTX agents registered, all VFS ops atomic,
Phase 2 journal deleted, operational log with safe-page protocol active.
Module is 4,548 lines.

**What's missing:** If the system crashes, the log contains committed and
uncommitted transactions interleaved. Currently `advfs_log_init` calls
`advfs_log_find_tail` to find where to append, but does NOT replay
committed transactions or undo incomplete ones. A crash mid-create leaves:
- SBM bits allocated (committed child txn) but no dir entry (uncommitted parent)
- Orphan tags, orphan mcells, leaked SBM blocks

**Your task:** Implement the 4-pass recovery engine and dirty mount detection.

## Required Reading

1. **`planning/kernel_impl/10_ftx_design.md`** — section 5 (recovery passes),
   section 13 (risks)
2. **`src/sys/external/gpl2/msfs/dist/bs/ftx_recovery.c`** — OG 1,796 lines.
   Study the pass structure. You are NOT porting line-by-line — write a clean
   Linux implementation.
3. **`sys/advfs_linux/advfs_log.c`** — current log I/O: `advfs_log_find_tail`,
   `advfs_log_write_record`, `advfs_log_write_page`, safe-page protocol
4. **`sys/advfs_linux/advfs_ftx.c`** — FTX core: agent registration table,
   redo/undo callback signatures
5. **`sys/advfs_linux/advfs_super.c`** — `advfs_fill_super` where recovery
   must be called

## The Log Format (already on disk)

Each log page (`advfs_log_pg_t`, 8192 bytes) contains:
- Header (32B): `thisPageLSN`, `pgType=FTXLOG`, `pgSafe`, `curLastRec`
- Data (8088B): packed records — each has `advfs_log_rec_hdr_t` (48B) + payload
- Trailer (72B): `lsnOverwriteVal[15]`, `pgType`

Each record's payload (written by `advfs_log_write_record`) contains:
```
word[0] = agent_id
word[1] = is_redo (1) or is_undo (0)
word[2..N] = agent-specific redo/undo data
```

Commit records (written by `advfs_log_write_commit`) contain:
```
word[0] = txn_id
word[1] = 0xFFFFFFFF (commit sentinel)
```
These have `agent_id = 0` in the record payload.

The log is circular: `j->tail_pg` wraps modulo `j->log_pg_count`.

Clean shutdown writes a page with `curLastRec = -1` (empty) at the tail.

---

## Recovery Architecture

Recovery runs in `advfs_fill_super`, AFTER SBM and FTX init but BEFORE
the root inode is looked up. This ensures metadata is consistent before
any VFS operation occurs.

```
advfs_fill_super:
  sb_set_blocksize
  advfs_io_kern_init
  read RBMT / discover BMT / tagdir / SBM
  advfs_sbm_init        ← rebuild free-run tree from bitmap
  advfs_ftx_init        ← init transaction slots
  register agents       ← all 15 agents
  advfs_log_init        ← discover log extent, find tail
  ┌─────────────────────────────────────────┐
  │ advfs_recovery(sbi)   ← NEW (3.2)      │
  │   if (log_needs_replay(sbi)):           │
  │     pass 0: undo incomplete txns        │
  │     pass 1: redo META_META (unused)     │
  │     pass 2: redo META                   │
  │     pass 3: redo DATA                   │
  │     advfs_log_checkpoint(sbi)           │
  │     advfs_sbm_rescan(sbi)  ← rebuild   │
  └─────────────────────────────────────────┘
  look up root inode
  d_make_root
```

---

## What to Implement

### New file: `sys/advfs_linux/advfs_recovery.c` (~800-1000 lines)

#### 1. Log Scanning

```c
/* Scan the entire log, collecting transaction records.
 * Returns arrays of redo records and undo records, grouped by txn_id.
 * Also identifies which txn_ids have commit records (completed). */
struct advfs_log_scan {
    /* Per-transaction state */
    struct advfs_txn_scan {
        uint32_t txn_id;
        bool     committed;     /* has a commit record */

        /* Redo records (in log order) */
        struct advfs_rec_entry {
            uint32_t agent_id;
            void    *data;      /* heap copy of record payload */
            uint32_t data_len;
        }        *redos;
        uint32_t  nr_redos;

        /* Undo records (in log order — will be walked in reverse) */
        struct advfs_rec_entry *undos;
        uint32_t  nr_undos;
    }           *txns;
    uint32_t     nr_txns;
    uint32_t     highest_lsn;   /* for next_lsn after recovery */
};

int advfs_log_scan_all(struct advfs_sb_info *sbi,
    struct advfs_log_scan *scan_out);

void advfs_log_scan_free(struct advfs_log_scan *scan);
```

The scan reads every valid log page from `0` to `log_pg_count-1`,
parses each record, and groups them by `txn_id`. A transaction is
committed if it has a record with `agent_id=0` and `data[1]=0xFFFFFFFF`.

**Torn page detection:** If `advfs_log_read_page` returns `-EUCLEAN`
(torn page — safe-page LSN mismatch), stop scanning. That's the log tail.

**Clean shutdown detection:** If the first page has `curLastRec == -1`,
the log was cleanly shut down. No recovery needed.

#### 2. Pass 0: Undo Incomplete Transactions

```c
/* Walk uncommitted transactions in REVERSE log order.
 * For each: call the agent's undo_fn for every undo record. */
int advfs_recovery_undo_pass(struct advfs_sb_info *sbi,
    struct advfs_log_scan *scan);
```

For each transaction in `scan->txns` where `committed == false`:
- Walk its `undos` array in REVERSE order (last undo first)
- For each undo record: look up `agent_id` in `sbi->ftx.agents[]`
- Call `agent->undo_fn(sb, undo_data, undo_len)`
- The undo_fn reads the target metadata page, restores the old values, writes back

**Important:** Undo callbacks must be able to handle the case where the
metadata page was NEVER modified (crash happened before the write). The
undo must be a no-op if the page is already in the old state. This is
guaranteed by the idempotency contract: agents store absolute values.

#### 3. Passes 1-3: Redo Committed Transactions

```c
/* Walk committed transactions in FORWARD log order.
 * Pass 1 (META_META): agent IDs 1 (BFS_CREATE) — unused for now
 * Pass 2 (META): agent IDs 5-42 (BMT, extent, SBM, tagdir)
 * Pass 3 (DATA): agent IDs 43-47 (dir entries, BMTR_FS_STAT) */
int advfs_recovery_redo_pass(struct advfs_sb_info *sbi,
    struct advfs_log_scan *scan, int pass);
```

Pass classification per design doc section 5:

| Pass | Agent IDs | Operations |
|------|-----------|-----------|
| 1 (META_META) | 1 | Fileset creation (not used yet) |
| 2 (META) | 5-42 | BMT alloc/free, SBM alloc/free, extent update, tag write |
| 3 (DATA) | 43-47 | Dir insert/remove, BMTR_FS_STAT update, link |

For each committed transaction, for each redo record whose agent_id
matches the current pass:
- Look up `agent_id` in `sbi->ftx.agents[]`
- Call `agent->redo_fn(sb, redo_data, redo_len)`
- The redo_fn reads the target metadata page, applies the new values, writes back

**Redo must be idempotent:** If the metadata page already has the new
values (because the original write succeeded before the crash), redo
is a no-op. Same values written again. `Redo(Redo(x)) == Redo(x)`.

#### 4. Post-Recovery Cleanup

```c
/* After all passes: checkpoint the log and rebuild in-memory state. */
int advfs_recovery_finalize(struct advfs_sb_info *sbi);
```

1. Write a checkpoint/clean marker to the log (same as `advfs_log_shutdown`)
2. Flush to disk
3. **Rebuild SBM free-run tree** — the undo/redo passes may have changed SBM
   bits. The in-memory rb-tree (built by `advfs_sbm_init` before recovery)
   is now stale. Either:
   - Call `advfs_sbm_destroy` + `advfs_sbm_init` to rescan from disk, OR
   - Track SBM changes during recovery and update the tree incrementally
   - Recommend: full rescan (simpler, recovery is a one-time cost)

#### 5. Top-Level Entry Point

```c
/* Called from advfs_fill_super after log_init.
 * Returns 0 if no recovery needed or recovery succeeded.
 * Returns -EUCLEAN if recovery fails (refuse mount). */
int advfs_recovery(struct advfs_sb_info *sbi);
```

```c
int advfs_recovery(struct advfs_sb_info *sbi)
{
    struct advfs_log_scan scan = { };
    int err;

    if (!sbi->journal.active)
        return 0;  /* no log = no recovery */

    /* Check clean shutdown */
    if (advfs_log_is_clean_shutdown(sbi))
        return 0;

    printk(KERN_INFO "advfs: dirty mount detected, starting recovery\n");

    /* Scan log */
    err = advfs_log_scan_all(sbi, &scan);
    if (err) goto fail;

    if (scan.nr_txns == 0) {
        advfs_log_scan_free(&scan);
        return 0;
    }

    printk(KERN_INFO "advfs: recovery: %u transactions found, "
        "%u committed\n", scan.nr_txns,
        count_committed(&scan));

    /* Pass 0: undo incomplete */
    err = advfs_recovery_undo_pass(sbi, &scan);
    if (err) {
        printk(KERN_ERR "advfs: undo pass failed: %d\n", err);
        goto fail;
    }

    /* Passes 1-3: redo committed */
    for (int pass = 1; pass <= 3; pass++) {
        err = advfs_recovery_redo_pass(sbi, &scan, pass);
        if (err) {
            printk(KERN_ERR "advfs: redo pass %d failed: %d\n",
                pass, err);
            goto fail;
        }
    }

    /* Finalize */
    err = advfs_recovery_finalize(sbi);
    if (err) goto fail;

    /* Update LSN counter */
    sbi->journal.next_lsn = scan.highest_lsn + 1;

    printk(KERN_INFO "advfs: recovery complete\n");
    advfs_log_scan_free(&scan);
    return 0;

fail:
    printk(KERN_ERR "advfs: recovery failed, mounting read-only\n");
    advfs_log_scan_free(&scan);
    /* Per design doc: WARN + SB_RDONLY, not panic */
    return -EUCLEAN;
}
```

---

### Sub-task 3.3: Dirty Mount Detection (~50 lines in advfs_super.c)

#### Clean Shutdown Marker

`advfs_log_shutdown` (already implemented) writes a page with
`curLastRec = -1` at the tail. On next mount, if the tail page has
`curLastRec == -1`, the log is clean — no recovery needed.

```c
static bool advfs_log_is_clean_shutdown(struct advfs_sb_info *sbi)
{
    struct advfs_journal *j = &sbi->journal;
    advfs_log_pg_t *pg;
    bool clean = false;

    if (!j->active || j->log_pg_count == 0)
        return true;  /* no log = trivially clean */

    pg = kmalloc(sizeof(*pg), GFP_KERNEL);
    if (!pg)
        return false;  /* assume dirty on alloc failure */

    /* Check the tail page (found by advfs_log_find_tail) */
    if (advfs_log_read_page(sbi, j->tail_pg, pg) == 0) {
        if (pg->hdr.curLastRec == (int16_t)-1)
            clean = true;
    }

    /* Also check page 0 — may have been zeroed on clean unmount */
    if (!clean) {
        if (advfs_log_read_page(sbi, 0, pg) == 0) {
            if (pg->hdr.curLastRec == (int16_t)-1 &&
                pg->hdr.thisPageLSN.num == 0)
                clean = true;  /* freshly initialized log */
        }
    }

    kfree(pg);
    return clean;
}
```

#### Wire Into fill_super

In `advfs_fill_super`, after `advfs_log_init`:

```c
/* Recovery: replay log if dirty mount */
if (!sb_rdonly(sb)) {
    err = advfs_recovery(sbi);
    if (err == -EUCLEAN) {
        advfs_warn(sb, "recovery failed, mounting read-only\n");
        sb->s_flags |= SB_RDONLY;
        err = 0;  /* allow RO mount */
    }
    if (err)
        goto err_log_destroy;
} else {
    /* RO mount of dirty fs: warn but allow */
    if (!advfs_log_is_clean_shutdown(sbi))
        advfs_warn(sb, "dirty filesystem, mounted read-only "
            "without recovery\n");
}
```

---

## Edge Cases to Handle

### 1. Interleaved Transactions

The log may contain records from multiple concurrent root transactions:
```
Page 0: [txn_1 redo_A] [txn_2 redo_A] [txn_1 redo_B]
Page 1: [txn_2 redo_B] [txn_1 COMMIT] [txn_2 redo_C]
Page 2: [txn_2 COMMIT]
```

Both txn_1 and txn_2 are committed. Recovery must redo both. The scan
groups records by txn_id, not by page.

### 2. Crash During Recovery

If the system crashes DURING recovery (redo pass), the next mount re-runs
recovery. This is safe because all redo callbacks are idempotent.

### 3. Log Wraps Around

The log is circular. A transaction may span the wrap point:
```
Page 510: [txn_5 redo_A]
Page 511: [txn_5 redo_B]
Page 0:   [txn_5 COMMIT]   ← wrapped
```

The scan must handle wrap: iterate from page 0 to log_pg_count-1 and
use LSN ordering (not page ordering) to reconstruct the timeline.

Actually — since `advfs_log_write_record` writes one record per page
and advances `tail_pg`, the LSN increases monotonically. Torn page
detection (safe-page protocol) handles the boundary. The scan reads
ALL pages and sorts by LSN.

### 4. Log-Full During Recovery

Per design doc: `WARN + SB_RDONLY`. Do NOT panic. Do NOT write to the
log during recovery (redo/undo callbacks write directly to metadata pages
via `io.write`, not through FTX).

### 5. Unknown Agent ID

If a log record references an agent_id not in the registration table:
- WARN_ON_ONCE, skip the record
- Do NOT fail recovery — other transactions may still be recoverable

---

## Files to Create

| File | Est. Lines | Content |
|------|-----------|---------|
| `sys/advfs_linux/advfs_recovery.c` | ~800-1000 | Log scan, undo pass, redo passes, finalize, clean detection |

## Files to Modify

| File | Changes |
|------|---------|
| `advfs_super.c` | Call `advfs_recovery(sbi)` after `advfs_log_init`. Handle EUCLEAN → SB_RDONLY. |
| `advfs_log.c` | Add `advfs_log_is_clean_shutdown`. May need to export `advfs_log_read_page` if not already. |
| `advfs_internal.h` | Add `advfs_recovery` declaration, scan structs. |
| `Kbuild` | Add `advfs_recovery.o` |

---

## Safety Rules

1. **Recovery callbacks use `io.write`, NOT FTX.** Recovery runs before
   FTX is available for new transactions. Redo/undo callbacks read the
   metadata page via `io.read`, modify, write via `io.write`. No pin_page.
2. **Idempotent everything.** Crash during recovery = re-run recovery.
3. **No BUG_ON.** WARN + skip on corrupt records, unknown agents, I/O errors.
4. **GFP_KERNEL in recovery** (runs at mount time, not in write context).
5. **Bounded scan.** Max `log_pg_count` pages. Max 1000 transactions.
6. **SBM rescan after recovery.** The rb-tree must reflect post-recovery state.
7. **EUCLEAN → SB_RDONLY, not mount failure.** User can still mount RO and
   run fsck offline.

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module

# Basic: clean mount still works (no recovery triggered)
./test_write_overwrite.sh
./test_create_file.sh
./test_create_many.sh

# Journal tests: clean umount, stress
./test_journal_clean_umount.sh
./test_journal_metadata_stress.sh

# Crash recovery:
./test_crash_write.sh --smoke    # clean umount path
# For real crash: test_crash_write.sh --setup → kill VM → --verify

# Full regression
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:|advfs.*recovery'
```

## Gate 3.2-3.3

1. Clean mount: no recovery triggered, all existing tests pass
2. Dirty mount detection: dmesg shows "dirty mount detected" on crash
3. Recovery replay: committed transactions redone, uncommitted undone
4. advfsdb verify clean after recovery
5. `test_crash_write --verify`: synced data survives crash
6. Zero KASAN/LOCKDEP/UBSAN
7. No Phase 1/Phase 2/Phase 3.1 regressions
8. Recovery failure → SB_RDONLY (not panic)

## Commit Strategy

On `kernel/ftx-recovery`:

1. `kernel: add log scan and transaction grouping`
2. `kernel: implement undo pass for incomplete transactions`
3. `kernel: implement 3-pass redo for committed transactions`
4. `kernel: add dirty mount detection and wire recovery into fill_super`
5. `kernel: add SBM rescan after recovery`

## What NOT To Do

- Do NOT implement operational FTX nesting recovery (all our agents are depth-1 children under a root — no deep nesting recovery needed yet)
- Do NOT implement the full OG 3-pass META_META/META/DATA separation if all agents are depth-1 — a single forward redo pass may suffice for Phase 3. Add pass separation when nested transactions are deeper.
- Do NOT modify agent redo/undo callbacks (they're already correct)
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
