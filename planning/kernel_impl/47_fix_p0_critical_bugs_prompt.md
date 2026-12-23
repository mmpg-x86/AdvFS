# Fix All P0 Critical Bugs — 8 Findings From 6-Reviewer Audit

**Purpose:** Fix all 8 P0 (critical) bugs found during the comprehensive
6-reviewer codebase audit. These are crashes, data loss, and buffer
overflows that block NVMe deployment and fsstress testing.

**Usage:** `Read planning/kernel_impl/47_fix_p0_critical_bugs_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/fix-p0-audit main
# Fix all 8 P0s on this branch. Never commit to main.
```

## Context

Six AI kernel reviewers (XFS Reviewer, Iomap Reviewer, Ext4 Reviewer, Transaction Reviewer, Btrfs Reviewer, Concurrency Engineer)
audited the entire ~6,000 line codebase. They found 46 issues total:
8 P0 critical, 12 P1 high, 15 P2 medium, 11 informational.

This prompt fixes all 8 P0s. A separate prompt handles P1s.

---

## C1: NULL Deref in `fill_inode` After Overflow Chain Walk

**File:** `advfs_inode.c:839-914`
**Found by:** Concurrency Engineer

After the S1 stale-pointer fix set `mc = NULL` before the chain walk,
code re-acquires `scratch_lock` and calls `advfs_mcell_find_rec(mc, ...)`
where `mc` is still NULL. Any multi-extent file crashes the kernel.

**Fix:** After re-acquiring `scratch_lock`, re-read the BMT page and
re-derive `mc`:

```c
/* After chain walk, re-acquire lock and re-read BMT page */
mutex_lock(&sbi->scratch_lock);
err = advfs_bmt_read_page(&sbi->io,
    sbi->bmt_blk + ii->primary_mcid.page, sbi->scratch_buf);
if (err != ADVFS_E_OK) {
    mutex_unlock(&sbi->scratch_lock);
    return -EIO;
}
mc = &sbi->scratch_buf->bsMCA[ii->primary_mcid.cell];
/* Now mc is valid — safe to call advfs_mcell_find_rec */
```

---

## C2: Unchecked `ftx_done` Return for Overflow Extent Child

**File:** `advfs_inode.c:657-659`
**Found by:** Iomap Reviewer

`advfs_ftx_done` return value ignored for the overflow extent child
transaction. If the log write fails, error is silently dropped. Root
transaction commits with incomplete overflow data.

**Fix:**

```c
err = advfs_ftx_done(sbi, &xtnt_handle,
    FTA_BS_XTNT_CRE_XTRA_REC_V1, ...);
if (err) {
    advfs_ftx_fail(sbi, &root_handle);
    return err;
}
```

---

## C3: Buffer Overflow in Recovery — `namecount` Not Validated

**File:** `advfs_dir.c:832` (fta_dir_insert_redo)
**Found by:** XFS Reviewer

`r->namecount` is `uint16_t` from on-disk log record (untrusted input).
`memcpy(ep + 8, r->name, r->namecount)` reads past the fixed 256-byte
`r->name` buffer if `namecount > 256`. Corrupt log causes heap overflow.

**Fix:** Add validation at the top of every recovery callback that uses
`namecount`:

```c
if (r->namecount > ADVFS_DIR_MAX_NAME)
    return -EUCLEAN;
if (r->entry_offset + r->entry_size > ADVFS_DIR_USABLE_SZ)
    return -EUCLEAN;
```

Apply to: `fta_dir_insert_redo`, `fta_dir_insert_undo`,
`fta_dir_remove_redo`, `fta_dir_remove_undo`.

---

## C4: Use-After-Free — `krealloc(ii->xt)` Races With Writeback

**File:** `advfs_inode.c:117`, `advfs_iomap.c:29`
**Found by:** XFS Reviewer

`advfs_extent_add` calls `krealloc(ii->xt, ...)` which may free the old
allocation. Writeback's `iomap_begin` (runs WITHOUT `i_rwsem`) reads
`ii->xt` concurrently. If `krealloc` relocates, writeback follows the
freed pointer → use-after-free.

**Fix:** Use RCU-protected pointer swap:

```c
/* In advfs_extent_add: */
advfs_extent_t *old_xt = ii->xt;
advfs_extent_t *new_xt = kmalloc(new_count * sizeof(*new_xt), GFP_NOFS);
if (!new_xt) return -ENOMEM;

memcpy(new_xt, old_xt, ii->xt_count * sizeof(*new_xt));
/* ... insert new extent into new_xt ... */

/* Atomic pointer swap + deferred free */
rcu_assign_pointer(ii->xt, new_xt);
ii->xt_count = new_count;
ii->xt_capacity = new_count;
kfree_rcu_mightsleep(old_xt);
```

And in `advfs_iomap_begin` (read side):

```c
rcu_read_lock();
advfs_extent_t *xt = rcu_dereference(ii->xt);
uint32_t count = READ_ONCE(ii->xt_count);
vdblk = advfs_extent_lookup(xt, count, fob);
rcu_read_unlock();
```

This requires `#include <linux/rcupdate.h>` in `advfs_internal.h`.

---

## C5: `found_vdblk = 0` Used as Pin Target

**File:** `advfs_dir_remove_entry`, `advfs_dir_add_entry`
**Found by:** Btrfs Reviewer

Initializes `found_vdblk = 0`. If `advfs_extent_lookup` returns
`XTNT_TERM` or scan doesn't update the value, `pin_page` is called
with block 0 (reserved boot area).

**Fix:** Initialize to sentinel and validate:

```c
uint32_t found_vdblk = ADVFS_XTNT_TERM;  /* was: 0 */

/* ... after extent_lookup ... */

if (found_vdblk == ADVFS_XTNT_TERM ||
    found_vdblk == ADVFS_PERM_HOLE_START ||
    found_vdblk < ADVFS_MIN_DATA_BLK) {
    kfree(scan_buf);
    return -EUCLEAN;
}
```

Apply to both `advfs_dir_add_entry` and `advfs_dir_remove_entry`.

---

## C6: Extent Array Modified Under Shared `i_rwsem`

**File:** `advfs_iomap.c:45-72`
**Found by:** Transaction Reviewer

`advfs_iomap_begin` modifies `ii->xt[]` under `i_rwsem` held SHARED.
Two concurrent writers to the same file both enter `iomap_begin`, both
allocate blocks, both modify `ii->xt[]` → one allocation lost.

**Fix:** Use a per-inode spinlock or the existing `sbm_lock` to serialize
extent array modifications. Simplest approach — add a per-inode mutex:

```c
/* In advfs_inode_info: */
struct mutex xt_lock;  /* protects xt array modifications */

/* In advfs_iomap_begin, around the extent modification: */
mutex_lock(&ii->xt_lock);
err = advfs_extent_add(sbi, ii, fob, new_vdblk);
mutex_unlock(&ii->xt_lock);
```

Initialize in `advfs_inode_set`:
```c
mutex_init(&ii->xt_lock);
```

The read path (`advfs_extent_lookup`) in writeback doesn't need the
mutex because the RCU fix from C4 protects it.

---

## C7: NULL `ii->xt` Dereference in `iomap_begin`

**File:** `advfs_iomap.c:45-51`
**Found by:** Iomap Reviewer

If `fill_inode` failed to allocate the extent array (kmalloc returned
NULL), `ii->xt` is NULL with `xt_count == 0`. The check
`if (ii->xt_count < 2)` passes for the "empty file" path, which then
accesses `ii->xt[0]` → NULL deref.

**Fix:**

```c
if (!ii->xt || ii->xt_count < 2) {
    /* Empty file or failed extent alloc */
```

Apply everywhere `ii->xt` is accessed: `iomap_begin`, `advfs_dir_page_count`,
`advfs_read_dir_page`, `write_inode` extent persistence.

---

## C8: Integer Underflow in Directory Entry Offset

**File:** `advfs_dir_remove_entry`, `advfs_dir_add_entry`
**Found by:** Btrfs Reviewer

`found_off = it.offset - ADVFS_R16(e->size)` underflows if
`e->size > it.offset` (from corrupt disk). Huge `uint32_t` used as
memcpy offset → heap overflow.

**Fix:**

```c
uint16_t esize = ADVFS_R16(e->size);
if (esize > it.offset) {
    /* Corrupt entry — size larger than position */
    kfree(scan_buf);
    return -EUCLEAN;
}
uint32_t found_off = it.offset - esize;
```

---

## Files to Modify

| File | Fixes |
|------|-------|
| `advfs_inode.c` | C1 (re-read mc), C2 (check ftx_done return), C4 (rcu_assign_pointer) |
| `advfs_iomap.c` | C4 (rcu_read_lock), C6 (xt_lock), C7 (NULL check) |
| `advfs_dir.c` | C3 (namecount validation), C5 (vdblk sentinel), C8 (underflow guard) |
| `advfs_internal.h` | C4 (rcu include), C6 (xt_lock in inode_info) |

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module
./test_write_overwrite.sh
./test_write_append.sh
./test_extend_file.sh
./test_create_file.sh
./test_create_many.sh
./test_new_extent.sh       # multi-extent — C1 regression
./test_ftx_rc1_regression.sh
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. All existing tests pass
2. Multi-extent files work (C1 fixed)
3. Zero KASAN/UBSAN/LOCKDEP
4. advfsdb verify clean after stress

## Commit

One commit for all 8 P0 fixes:

```
kernel: fix 8 P0 critical bugs from 6-reviewer codebase audit

C1: NULL deref in fill_inode after overflow chain walk (Concurrency Engineer)
    — re-read BMT page after re-acquiring scratch_lock
C2: unchecked ftx_done for overflow extent child (Iomap Reviewer)
    — check return, ftx_fail on error
C3: buffer overflow in recovery from corrupt namecount (XFS Reviewer)
    — validate namecount <= 255 in all recovery callbacks
C4: krealloc race with writeback extent lookup (XFS Reviewer)
    — RCU-protected pointer swap + kfree_rcu
C5: found_vdblk=0 pins boot block on corrupt dir (Btrfs Reviewer)
    — initialize to XTNT_TERM, validate before pin
C6: extent array modified under shared i_rwsem (Transaction Reviewer)
    — add per-inode xt_lock mutex
C7: NULL ii->xt deref in iomap_begin (Iomap Reviewer)
    — add NULL check before all xt accesses
C8: integer underflow in dir entry offset (Btrfs Reviewer)
    — validate e->size <= it.offset before subtraction

```

## What NOT To Do

- Do NOT fix P1s (separate prompt)
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
