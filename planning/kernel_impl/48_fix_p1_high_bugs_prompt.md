# Fix P1 High-Priority Bugs — 12 Findings From 6-Reviewer Audit

**Purpose:** Fix the 12 P1 (high-priority) bugs found during the
comprehensive 6-reviewer codebase audit. These are corrupt-disk exploits,
endian bugs, recovery gaps, and unvalidated on-disk fields.

**Depends on:** P0 fixes (prompt 47) must be merged first. Some P1 fixes
build on the validation patterns established by the P0 fixes.

**Usage:** `Read planning/kernel_impl/48_fix_p1_high_bugs_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/fix-p1-audit main
# Fix all 12 P1s on this branch. Never commit to main.
```

---

## H1: Recovery OOB Read — `clientWordCnt` Unbounded

**File:** `advfs_recovery.c:302`
**Found by:** Concurrency Engineer

`payload_words = rh->clientWordCnt` from on-disk log page, no bounds
check. Corrupt value (e.g., 10000) causes `memcpy` to read 40KB past
the 8K page buffer.

**Fix:**
```c
if (payload_words > ADVFS_DATA_WORDS_PG) {
    WARN_ON_ONCE(1);
    continue;  /* skip corrupt record */
}
```

---

## H2: Recovery OOB Write — `entry_offset` Unbounded

**File:** `advfs_dir.c:818` (fta_dir_insert_redo)
**Found by:** Concurrency Engineer

`ep = page_buf + r->entry_offset` with no bounds check. Corrupt
`entry_offset >= ADVFS_PGSZ` causes write past `page_buf`.

**Fix:** Add at the top of all 4 dir recovery callbacks
(`insert_redo`, `insert_undo`, `remove_redo`, `remove_undo`):

```c
if (r->entry_offset + r->entry_size > ADVFS_DIR_USABLE_SZ)
    return -EUCLEAN;
if (r->namecount > ADVFS_DIR_MAX_NAME)
    return -EUCLEAN;
```

---

## H3: SBM Bitmap Endian — Missing `ADVFS_R32`/`ADVFS_W32`

**File:** `advfs_alloc.c` (7 sites: lines 167, 169, 202, 204, 248, 250, 334)
**Found by:** Iomap Reviewer

`mapInt[]` is on-disk big-endian. All reads should use `ADVFS_R32`,
all writes `ADVFS_W32`. Current code uses raw access. Works on x86_64
(LE) but corrupts bitmap on big-endian.

**Fix:** In `sbm_modify_bits`, `sbm_modify_bits_pinned`, `sbm_recovery_modify`,
and `advfs_sbm_init` scan loop, wrap all `mapInt[]` access:

```c
/* Read: */
uint32_t word = ADVFS_R32(pg->mapInt[word_idx]);

/* Modify: */
word |= mask;  /* or &= ~mask for clear */

/* Write back: */
pg->mapInt[word_idx] = ADVFS_W32(word);
```

---

## H4: SBM Page Index Not Validated Against `sbm_pg_count`

**File:** `advfs_alloc.c` (lines 143, 222, 489, 574)
**Found by:** Iomap Reviewer

`pg_idx = cur / SBM_BITS_PG` never checked against `sbi->sbm_pg_count`.
Corrupt extent record pointing beyond SBM causes read/write to wrong
disk blocks.

**Fix:** Add in every SBM page access function:

```c
if (pg_idx >= sbi->sbm_pg_count) {
    advfs_corrupt(sb, "SBM page %u beyond count %u\n",
        pg_idx, sbi->sbm_pg_count);
    return -EUCLEAN;
}
```

Apply to: `sbm_read_page`, `sbm_write_page`, `sbm_modify_bits`,
`sbm_modify_bits_pinned`.

---

## H5: Integer Overflow in Extent Contiguity Check

**File:** `advfs_iomap.c:55-57`
**Found by:** Iomap Reviewer, XFS Reviewer

`end_vdblk = vdBlk + (bfPage_next - bfPage)` wraps if `vdBlk` near
`UINT32_MAX`. False contiguity match → data written to wrong block.

**Fix:**
```c
uint32_t delta = ii->xt[last + 1].bfPage - ii->xt[last].bfPage;
if (ii->xt[last].vdBlk > UINT32_MAX - delta)
    goto noncontiguous;
uint32_t end_vdblk = ii->xt[last].vdBlk + delta;
```

---

## H6: Chain Depth Limit Exit Is Silent

**File:** `advfs_inode.c:842-843`
**Found by:** Iomap Reviewer

Hitting the 10000-depth limit exits the chain walk silently. Inode is
partially populated with missing extents. Reads return zeros for the
missing range.

**Fix:**
```c
if (depth >= ADVFS_MAX_CHAIN_DEPTH) {
    advfs_corrupt(sb, "tag %u: extent chain exceeded %u depth\n",
        ii->tag.num, ADVFS_MAX_CHAIN_DEPTH);
    kfree(chain_bmt);
    /* Don't fail the iget — partial extents are better than nothing.
     * But log it so fsck can detect. */
    break;
}
```

---

## M1: Recovery Callbacks Ignore `io.write` Failures (10 Sites)

**File:** `advfs_inode.c` (4 sites), `advfs_dir.c` (4 sites), `advfs_log.c` (2 sites)
**Found by:** Iomap Reviewer, Transaction Reviewer

10 `sbi->io.write()` calls in recovery callbacks ignore return values.
If write fails, recovery claims success but metadata is inconsistent.

**Fix:** Check every `io.write` return value. On failure, return `-EIO`.
The recovery engine already handles callback errors by logging a warning
and continuing best-effort (line 438-443).

Pattern for each site:
```c
int wrc = sbi->io.write(sbi->io.ctx, off, buf, sizeof(*buf));
if (wrc != ADVFS_E_OK)
    return -EIO;
```

---

## M2: Agent 19 No-Op Redo — Recovery Gap for Overflow Extents

**File:** `advfs_inode.c:410-425`
**Found by:** Ext4 Reviewer, Transaction Reviewer

Overflow extent agent (19) has no-op callbacks. Crash after commit but
before buffer flush → chain link points to uninitialized mcell. Recovery
replays no-op → corruption persists.

**Fix:** Implement real agent 19 redo/undo:

**Redo:** Read the BSR_XTNTS record from the primary mcell. Verify
`chainMCId` points to a valid mcell. Read the overflow mcell and verify
it contains BSR_XTRA_XTNTS with the expected extents (from the redo
record). If not: rebuild from redo record data.

**Undo:** Clear `chainMCId` in primary BSR_XTNTS. Free the overflow mcell.

This is the most complex P1 fix (~80-100 lines). The redo record must
contain enough data to rebuild the overflow mcell from scratch:

```c
struct ftx_xtnt_overflow_rec {
    uint32_t version;
    uint32_t tag_num;
    uint32_t primary_bmt_page;
    uint32_t primary_cell;
    uint32_t overflow_bmt_page;
    uint32_t overflow_cell;
    uint16_t xcnt;
    uint16_t _pad;
    advfs_extent_t xt[ADVFS_BMT_XTRA_XTNTS]; /* up to 32 extents */
};
```

---

## M3: Recovery Record Allocation Unbounded

**File:** `advfs_recovery.c` (record parsing)
**Found by:** Btrfs Reviewer

`kmalloc(data_len, GFP_KERNEL)` where `data_len` from on-disk log.
Corrupt record with huge `data_len` exhausts memory.

**Fix:**
```c
if (data_len > ADVFS_PGSZ) {
    WARN_ON_ONCE(1);
    continue;  /* skip corrupt record */
}
```

---

## M4: Overflow `xCnt` Not Validated Against Record Payload

**File:** `advfs_inode.c:878`
**Found by:** XFS Reviewer

`xcnt` clamped to max entries but not checked against actual record
byte count. Corrupt `xCnt=32` with small `bCnt` reads garbage.

**Fix:**
```c
uint32_t max_entries = (xtra_hdr->bCnt - sizeof(advfs_mcell_rec_t) -
    offsetof(advfs_xtra_xt_t, bsXA)) / sizeof(advfs_extent_t);
if (xcnt > max_entries)
    xcnt = max_entries;
```

---

## Files to Modify

| File | Fixes |
|------|-------|
| `advfs_recovery.c` | H1 (clientWordCnt bounds), M3 (alloc cap) |
| `advfs_dir.c` | H2 (entry_offset bounds in 4 callbacks) |
| `advfs_alloc.c` | H3 (SBM endian, 7 sites), H4 (page index bounds, 4 sites) |
| `advfs_iomap.c` | H5 (contiguity overflow) |
| `advfs_inode.c` | H6 (chain depth warning), M1 (io.write checks, 4 sites), M2 (agent 19 real callbacks), M4 (xCnt validation) |
| `advfs_log.c` | M1 (io.write checks, 2 sites) |

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module
./test_write_overwrite.sh
./test_create_file.sh
./test_create_many.sh
./test_new_extent.sh
./test_ftx_alloc_free_cycle.sh
./test_recovery_synced_survives.sh
./test_recovery_undo_incomplete.sh
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. All existing tests pass
2. Zero KASAN/UBSAN/LOCKDEP
3. SBM operations correct (H3, H4)
4. Recovery from corrupt log doesn't crash (H1, H2, M3)
5. Agent 19 redo actually rebuilds overflow chain (M2)

## Commit

```
kernel: fix 12 P1 high-priority bugs from 6-reviewer codebase audit

H1: recovery OOB read from unbounded clientWordCnt (Concurrency Engineer)
H2: recovery OOB write from unbounded entry_offset (Concurrency Engineer)
H3: SBM bitmap missing ADVFS_R32/W32 endian — 7 sites (Iomap Reviewer)
H4: SBM page index not validated against sbm_pg_count — 4 sites (Iomap Reviewer)
H5: integer overflow in extent contiguity check (Iomap Reviewer/XFS Reviewer)
H6: chain depth limit exit is silent — no warning (Iomap Reviewer)
M1: recovery io.write failures ignored — 10 sites (Iomap Reviewer/Transaction Reviewer)
M2: agent 19 no-op redo — overflow extents lost on crash (Ext4 Reviewer/Transaction Reviewer)
M3: recovery record allocation unbounded — OOM from corrupt log (Btrfs Reviewer)
M4: overflow xCnt not validated against record payload (XFS Reviewer)

```

## What NOT To Do

- Do NOT fix P2s (tracked, non-blocking)
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
