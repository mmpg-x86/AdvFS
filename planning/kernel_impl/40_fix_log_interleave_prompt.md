# Fix: Log Record Interleaving (Ext4 Reviewer R2 Finding)

**Purpose:** Hold log_lock across the entire root FTX commit to prevent
record interleaving between concurrent transactions.

**Usage:** `Read planning/kernel_impl/40_fix_log_interleave_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/fix-log-interleave main
# Small fix. Never commit to main.
```

## The Bug

`advfs_ftx_done` (root commit path) writes redo/undo records and a
commit marker to the operational log. Each call to `advfs_log_write_record`
independently acquires and releases `log_lock`:

```c
/* Current (BROKEN under concurrency): */
for (i = 0; i < slot->nr_records; i++) {
    advfs_log_write_record(sbi, ...);  /* lock → write → unlock */
}
advfs_log_write_commit(sbi, ...);      /* lock → write → unlock */
```

Two concurrent `ftx_done` calls (e.g., parallel `write_inode` during
writeback for different inodes) interleave records on disk:

```
Thread A rec 0 → Thread B rec 0 → Thread A rec 1 → Thread A COMMIT → Thread B COMMIT
```

The recovery scanner (`advfs_log_scan_all`) groups records by position,
assuming contiguity. With interleaving, Thread B's record gets
misassigned to Thread A's transaction → wrong redo/undo on recovery.

**Found by:** Ext4 Reviewer R2 review (`sys/advfs_linux/58_review_ext4_r2_recovery.md`)

**Impact:** Only triggers under concurrent `ftx_done` calls. Single-threaded
tests pass. Phase 3.4 fsstress (4 threads) will trigger it.

## The Fix (Option 1 — ~15 lines)

Hold `log_lock` across the entire commit sequence: all records + commit
marker + flush. This serializes concurrent commits but the critical
section is short (~32KB of writes, <1ms on SSD).

### Step 1: Add `_locked` variants of log write functions

In `sys/advfs_linux/advfs_log.c`, refactor `advfs_log_write_record`:

```c
/* Internal: write record with log_lock already held */
static int advfs_log_write_record_locked(struct advfs_sb_info *sbi,
    uint32_t txn_id, uint32_t agent_id,
    const void *data, uint32_t data_len, bool is_redo)
{
    /* Same body as advfs_log_write_record, but WITHOUT the
     * mutex_lock/mutex_unlock of j->log_lock.
     * Move the page allocation, record packing, and page write
     * logic into this function. */
}

/* Public: acquires log_lock internally (for non-FTX callers, if any) */
int advfs_log_write_record(struct advfs_sb_info *sbi,
    uint32_t txn_id, uint32_t agent_id,
    const void *data, uint32_t data_len, bool is_redo,
    bool flush_after)
{
    struct advfs_journal *j = &sbi->journal;
    int err;

    if (!j->active)
        return 0;

    mutex_lock(&j->log_lock);
    err = advfs_log_write_record_locked(sbi, txn_id, agent_id,
        data, data_len, is_redo);
    if (!err && flush_after && sbi->io.flush)
        sbi->io.flush(sbi->io.ctx);
    mutex_unlock(&j->log_lock);
    return err;
}

/* Internal: write commit marker with log_lock already held */
static int advfs_log_write_commit_locked(struct advfs_sb_info *sbi,
    uint32_t txn_id)
{
    uint32_t commit_data[2] = { txn_id, 0xFFFFFFFFU };

    return advfs_log_write_record_locked(sbi, txn_id, 0,
        commit_data, sizeof(commit_data), true);
}
```

### Step 2: Hold log_lock across root commit in advfs_ftx.c

In `advfs_ftx_done`, the root commit path (the block that currently
calls `advfs_log_write_record` in a loop):

```c
/* ROOT COMMIT — hold log_lock across all writes */
{
    struct advfs_journal *j = &sbi->journal;

    if (j->active) {
        mutex_lock(&j->log_lock);

        /* Write all redo records */
        for (i = 0; i < slot->nr_records; i++) {
            struct advfs_ftx_rec *rec = &slot->records[i];
            if (rec->redo_data) {
                err = advfs_log_write_record_locked(sbi,
                    slot->txn_id, rec->agent_id,
                    rec->redo_data, rec->redo_len, true);
                if (err) break;
            }
            if (rec->undo_data) {
                err = advfs_log_write_record_locked(sbi,
                    slot->txn_id, rec->agent_id,
                    rec->undo_data, rec->undo_len, false);
                if (err) break;
            }
        }

        /* Write commit marker */
        if (!err)
            err = advfs_log_write_commit_locked(sbi, slot->txn_id);

        /* WAL flush while lock held (Transaction Reviewer R2 S1) */
        if (!err && sbi->io.flush)
            sbi->io.flush(sbi->io.ctx);

        mutex_unlock(&j->log_lock);

        if (err) {
            release_pins_clean(slot);
            free_records(slot);
            mutex_lock(&sbi->ftx.ftx_lock);
            free_slot(&sbi->ftx, slot);
            mutex_unlock(&sbi->ftx.ftx_lock);
            return -EIO;
        }
    }
}
```

### Step 3: Export _locked variants if needed

If `advfs_log_write_record_locked` and `advfs_log_write_commit_locked`
are needed by `advfs_ftx.c` (separate translation unit), either:
- Make them non-static and declare in `advfs_internal.h`, OR
- Add a new function `advfs_log_commit_transaction(sbi, records, nr_records, txn_id)` that takes the full batch and handles locking internally

The batch approach is cleaner:

```c
/* In advfs_log.c: */
int advfs_log_commit_transaction(struct advfs_sb_info *sbi,
    uint32_t txn_id,
    const struct advfs_ftx_rec *records, uint32_t nr_records)
{
    struct advfs_journal *j = &sbi->journal;
    int err = 0;
    uint32_t i;

    if (!j->active)
        return 0;

    mutex_lock(&j->log_lock);

    for (i = 0; i < nr_records && !err; i++) {
        if (records[i].redo_data)
            err = advfs_log_write_record_locked(sbi, txn_id,
                records[i].agent_id,
                records[i].redo_data, records[i].redo_len, true);
        if (!err && records[i].undo_data)
            err = advfs_log_write_record_locked(sbi, txn_id,
                records[i].agent_id,
                records[i].undo_data, records[i].undo_len, false);
    }

    if (!err)
        err = advfs_log_write_commit_locked(sbi, txn_id);

    if (!err && sbi->io.flush)
        sbi->io.flush(sbi->io.ctx);

    mutex_unlock(&j->log_lock);
    return err;
}
```

Then in `advfs_ftx_done`:
```c
err = advfs_log_commit_transaction(sbi, slot->txn_id,
    slot->records, slot->nr_records);
```

One function call replaces the loop. Clean, testable, and the lock
scope is entirely within `advfs_log.c`.

---

## Files to Modify

| File | Changes |
|------|---------|
| `advfs_log.c` | Add `advfs_log_write_record_locked` (static), `advfs_log_write_commit_locked` (static), `advfs_log_commit_transaction` (public). Refactor existing `advfs_log_write_record` to call the locked variant. |
| `advfs_ftx.c` | Replace the record-writing loop in root `ftx_done` with single call to `advfs_log_commit_transaction`. |
| `advfs_internal.h` | Declare `advfs_log_commit_transaction`. |

## Safety Rules

1. **log_lock held for the minimum necessary:** all records + commit + flush.
   Do NOT hold it across pin release or root-done callbacks.
2. **GFP_NOFS:** The log page `kmalloc` inside `write_record_locked` uses
   GFP_NOFS. If you pre-allocate the page buffer before taking the lock,
   that's even better (avoids allocation under lock).
3. **Error handling:** If any record write fails mid-loop, unlock and
   propagate error. The partial records in the log without a commit marker
   will be ignored by recovery (uncommitted = skipped).

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module
# Single-threaded (should still pass):
./test_write_overwrite.sh
./test_create_file.sh
./test_create_many.sh

# Concurrent (the real test — if fsstress available):
# fsstress -d /mnt -n 5000 -p 4 -l 0 & sleep 30; kill %1; sync
# Or: two parallel write loops

# Recovery tests:
./test_recovery_clean_mount.sh
./test_recovery_synced_survives.sh

# Full regression
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. All existing tests pass (no regression)
2. Zero LOCKDEP (log_lock is still level 4, same ordering)
3. Concurrent writers don't corrupt the log (verify with fsstress if available)

## Commit

```
kernel: hold log_lock across entire FTX commit to prevent record interleaving

advfs_log_write_record acquires/releases log_lock per record. Two
concurrent ftx_done calls interleave records on disk. Recovery scanner
groups by position, misassigning records to wrong transactions.

Fix: add advfs_log_commit_transaction() that writes all records +
commit marker + flush under a single log_lock hold. ftx_done calls
this instead of the per-record loop.

Found by: Ext4 Reviewer R2 review of recovery engine.
Impact: concurrent ftx_done (fsstress 4-thread). Single-thread safe.

```

## What NOT To Do

- Do NOT change the on-disk log record format (that's Option 2, Phase 4)
- Do NOT change recovery scanner logic (contiguity assumption is now correct)
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
