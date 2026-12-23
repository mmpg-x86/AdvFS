# Phase 3.5 — Multi-Extent File Support (BSR_XTRA_XTNTS)

**Purpose:** Remove the single-extent-per-file limitation. Files can now
have multiple non-contiguous extents via chained mcells with BSR_XTRA_XTNTS
records. This is required for real-world use on NVMe where SBM fragmentation
is common.

**Usage:** `Read planning/kernel_impl/45_phase3_5_multi_extent_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/multi-extent main
# ALL work on this branch. Never commit to main.
```

## Context

Currently, each file can only have ONE contiguous extent. The in-memory
cache `ii->xt[ADVFS_BMT_XTNTS]` has 2 slots (one extent + terminator).
If the SBM allocator returns a non-contiguous block, `advfs_iomap_begin`
cannot represent it and the write fails with ENOSPC — even if free space
exists elsewhere on the volume.

This limitation was acceptable on small (64M-256M) loop-backed images
where fragmentation is rare. On real NVMe drives (10GB+) with
create+delete workloads, the SBM fragments within minutes.

**The Tru64 AdvFS format natively supports multi-extent files** via
BSR_XTRA_XTNTS records in chained mcells. Each overflow mcell holds up
to 32 extent entries. Files can have unlimited extents by chaining
multiple overflow mcells.

## Required Reading

1. **`include/advfs/ods.h`** — `advfs_extent_rec_t` (line 368):
   `chainVdIndex` and `chainMCId` fields point to overflow mcells.
   `ADVFS_BSR_XTRA_XTNTS = 5` record type.
2. **OG `bs_ods.h`** — `bsXtraXtntRT`: `blksPerPage`, `xCnt`,
   `bsXA[BMT_XTRA_XTNTS]` (32 entries per overflow mcell)
3. **`sys/advfs_linux/advfs_inode.c:630-640`** — the `chainMCId != 0`
   rejection that must be removed
4. **`sys/advfs_linux/advfs_internal.h:258-260`** — `xt[ADVFS_BMT_XTNTS]`
   fixed array that must become dynamic
5. **`sys/advfs_linux/advfs_iomap.c`** — `advfs_iomap_begin` that returns
   ENOSPC on non-contiguous allocation
6. **`sys/advfs_linux/advfs_inode.c` write_inode** — currently only
   persists the primary 2-entry extent array
7. **`lib/advfs/advfs_extents.c`** — `advfs_extent_walk` already reads
   chained mcells (for advfsdb). The reading path works.
8. **`sys/advfs_linux/advfs_ftx.c`** — agent 19 (`FTA_BS_XTNT_CRE_XTRA_REC_V1`)
   is a stub that needs real redo/undo callbacks

## On-Disk Format: BSR_XTRA_XTNTS

```c
/* Extra extent record — stored in overflow mcells chained from primary */
/* OG: bsXtraXtntRT in bs_ods.h */

/* Entries per overflow mcell (from OG code) */
/* BSC_R_SZ = 268 bytes (mcell record area) */
/* Minus 2x header (8B) + 2x uint16 (4B) = 256 bytes for extents */
/* 256 / sizeof(advfs_extent_t) = 256 / 8 = 32 entries */
#define ADVFS_BMT_XTRA_XTNTS   32

typedef struct advfs_xtra_xt {
    uint16_t       blksPerPage;                    /* always ADVFS_PGSZ_IN_BLKS */
    uint16_t       xCnt;                           /* valid entries in bsXA */
    advfs_extent_t bsXA[ADVFS_BMT_XTRA_XTNTS];    /* 32 extent entries */
} __attribute__((packed)) advfs_xtra_xt_t;
/* was: bsXtraXtntRT */
```

**Chain structure:**
```
Primary mcell (BSR_XTNTS):
  firstXtnt.bsXA[0..1]     ← 2 entries (one extent + terminator)
  chainVdIndex = 1
  chainMCId = {page=P, cell=C}  ← points to first overflow
        │
        ▼
Overflow mcell 1 (BSR_XTRA_XTNTS):
  bsXA[0..31]              ← up to 32 entries
  nextMCId = {page=P2, cell=C2}  ← points to next overflow (or 0,0)
        │
        ▼
Overflow mcell 2 (BSR_XTRA_XTNTS):
  bsXA[0..31]              ← up to 32 more entries
  nextMCId = {0, 0}        ← end of chain
```

Maximum extents per file: 2 (primary) + 32*N (overflow mcells). With
28 cells per BMT page and many BMT pages, this is effectively unlimited.

## What to Implement

### 1. Add `advfs_xtra_xt_t` to ods.h

**NOTE: You own `sys/advfs_linux/` but NOT `include/advfs/`.** Two options:

**Option A:** Define `advfs_xtra_xt_t` and `ADVFS_BMT_XTRA_XTNTS` in
`sys/advfs_linux/advfs_internal.h` (you own this). This is a kernel-only
definition. Userspace tools (advfsdb) that read BSR_XTRA_XTNTS have
their own definition.

**Option B:** Ask lib-agent to add it to `include/advfs/ods.h` (shared).

**Go with Option A** — no cross-agent coordination needed. The struct
matches the OG format exactly, so advfsdb can already read these records
(it has its own equivalent definition).

### 2. Dynamic extent array in advfs_inode_info

Replace fixed `xt[2]` with a dynamically-allocated array:

```c
struct advfs_inode_info {
    advfs_tag_t          tag;
    advfs_mcell_id_t     primary_mcid;
    uint16_t             primary_vd;

    /* Dynamic extent array (heap-allocated in fill_inode) */
    uint32_t             xt_count;     /* total valid entries */
    uint32_t             xt_capacity;  /* allocated slots */
    advfs_extent_t      *xt;           /* heap array (kmalloc) */

    struct inode         vfs_inode;    /* MUST be last */
};
```

- `fill_inode`: allocate initial `xt` with `kmalloc(2 * sizeof(...), GFP_NOFS)`
- If chained mcells exist: grow `xt` via `krealloc` as chain is walked
- `evict_inode`: `kfree(ii->xt)` before `clear_inode`

### 3. Read chained extents in fill_inode

Remove the `chainMCId != 0 → EOPNOTSUPP` rejection. Instead:

```c
/* Read primary extent array (2 entries) */
ii->xt_count = ADVFS_R16(xr->firstXtnt.xCnt);
/* ... copy primary extents as before ... */

/* Walk chain if present */
if (xr->chainMCId.page != 0 || xr->chainMCId.cell != 0) {
    uint32_t chain_pg = xr->chainMCId.page;
    uint32_t chain_cell = xr->chainMCId.cell;
    uint32_t depth = 0;

    while ((chain_pg != 0 || chain_cell != 0) &&
           depth < ADVFS_MAX_CHAIN_DEPTH) {
        advfs_bmt_page_t *chain_bmt;
        const advfs_mcell_t *chain_mc;
        const advfs_mcell_rec_t *xtra_hdr;
        const advfs_xtra_xt_t *xtra;

        chain_bmt = kmalloc(sizeof(*chain_bmt), GFP_NOFS);
        if (!chain_bmt) break;

        err = advfs_bmt_read_page(&sbi->io,
            sbi->bmt_blk + chain_pg, chain_bmt);
        if (err != ADVFS_E_OK) { kfree(chain_bmt); break; }

        chain_mc = &chain_bmt->bsMCA[chain_cell];
        xtra_hdr = advfs_mcell_find_rec(chain_mc, ADVFS_BSR_XTRA_XTNTS);
        if (!xtra_hdr) { kfree(chain_bmt); break; }

        xtra = (const advfs_xtra_xt_t *)(xtra_hdr + 1);
        uint16_t xcnt = ADVFS_R16(xtra->xCnt);

        /* Grow xt array */
        uint32_t new_cap = ii->xt_count + xcnt;
        advfs_extent_t *new_xt = krealloc(ii->xt,
            new_cap * sizeof(advfs_extent_t), GFP_NOFS);
        if (!new_xt) { kfree(chain_bmt); break; }
        ii->xt = new_xt;
        ii->xt_capacity = new_cap;

        /* Copy extents (byte-swap from on-disk) */
        for (uint32_t xi = 0; xi < xcnt; xi++) {
            ii->xt[ii->xt_count].bfPage =
                ADVFS_R32(xtra->bsXA[xi].bfPage);
            ii->xt[ii->xt_count].vdBlk =
                ADVFS_R32(xtra->bsXA[xi].vdBlk);
            ii->xt_count++;
        }

        /* Follow chain */
        chain_pg = chain_mc->nextMCId.page;
        chain_cell = chain_mc->nextMCId.cell;
        kfree(chain_bmt);
        depth++;
    }
}
```

### 4. Create overflow mcells on non-contiguous allocation

In `advfs_iomap_begin`, when a new extent can't extend the existing one:

```c
if (vdblk == ADVFS_XTNT_TERM || vdblk == ADVFS_PERM_HOLE_START) {
    if (flags & IOMAP_WRITE) {
        uint32_t new_vdblk;
        err = advfs_extent_alloc(sbi, NULL, 1, &new_vdblk);
        if (err) return err;

        /* Check if contiguous with last extent */
        if (ii->xt_count >= 2) {
            uint32_t last_end_vdblk = ii->xt[ii->xt_count - 2].vdBlk +
                (ii->xt[ii->xt_count - 1].bfPage - ii->xt[ii->xt_count - 2].bfPage);
            if (new_vdblk == last_end_vdblk) {
                /* Contiguous — just extend terminator */
                ii->xt[ii->xt_count - 1].bfPage++;
                goto mapped;
            }
        }

        /* Non-contiguous — add new extent entry */
        err = advfs_extent_add(sbi, ii, fob, new_vdblk);
        if (err) {
            advfs_extent_free(sbi, NULL, new_vdblk, 1);
            return err;
        }

mapped:
        mark_inode_dirty(inode);
        iomap->type = IOMAP_MAPPED;
        iomap->addr = (u64)new_vdblk * ADVFS_PGSZ;
        iomap->offset = (loff_t)fob * ADVFS_PGSZ;
        iomap->length = ADVFS_PGSZ;
        iomap->flags |= IOMAP_F_NEW;
        return 0;
    }
}
```

### 5. `advfs_extent_add` — add extent to in-memory array + create overflow mcell

```c
int advfs_extent_add(struct advfs_sb_info *sbi,
    struct advfs_inode_info *ii,
    uint32_t fob, uint32_t vdblk)
{
    /* Grow xt array: insert new extent before terminator */
    uint32_t new_count = ii->xt_count + 1;
    advfs_extent_t *new_xt = krealloc(ii->xt,
        new_count * sizeof(advfs_extent_t), GFP_NOFS);
    if (!new_xt) return -ENOMEM;

    ii->xt = new_xt;

    /* Shift terminator right, insert new extent before it */
    ii->xt[ii->xt_count] = ii->xt[ii->xt_count - 1]; /* copy terminator */
    ii->xt[ii->xt_count - 1].bfPage = fob;
    ii->xt[ii->xt_count - 1].vdBlk = vdblk;
    ii->xt[ii->xt_count].bfPage = fob + 1; /* new terminator */
    ii->xt_count = new_count;
    ii->xt_capacity = new_count;

    return 0;
}
```

### 6. Persist overflow extents in write_inode

Currently `write_inode` only writes the primary `firstXtnt.bsXA[2]`.
For multi-extent files, it must also create/update BSR_XTRA_XTNTS
overflow mcells.

```c
/* In write_inode, after persisting primary extents: */
if (ii->xt_count > ADVFS_BMT_XTNTS) {
    /* Need overflow mcell(s) */
    err = advfs_persist_overflow_extents(sbi, ii);
    if (err)
        advfs_warn(sb, "tag %u: overflow extent persist failed\n",
            ii->tag.num);
}
```

`advfs_persist_overflow_extents`:
1. Check if chain already exists (read `chainMCId` from primary BSR_XTNTS)
2. If not: allocate a new mcell via `advfs_mcell_alloc`, set `chainMCId`
3. Write BSR_XTRA_XTNTS record with extents [2..33] (up to 32 per mcell)
4. If more than 34 extents: chain another overflow mcell
5. All under FTX (agent 19: `FTA_BS_XTNT_CRE_XTRA_REC_V1`)

### 7. Implement agent 19 redo/undo

Agent 19 (`FTA_BS_XTNT_CRE_XTRA_REC_V1`) currently has stub callbacks.
Implement real ones:

**Redo:** Allocate overflow mcell, write BSR_XTRA_XTNTS record, set
chain link from primary.
**Undo:** Remove overflow mcell, clear chain link, free mcell.

---

## `advfs_extent_lookup` Must Handle Large Arrays

The inline function in `ods_extent.h` already handles arrays of any
size — it's a linear scan. With dynamic `ii->xt[]`, it works as-is.
No change needed. For files with >1000 extents, consider replacing
with binary search (the array is sorted by `bfPage`). This is a
Phase 6 optimization — linear scan is fine for Phase 3.

---

## evict_inode Cleanup

```c
void advfs_evict_inode(struct inode *inode)
{
    struct advfs_inode_info *ii = ADVFS_I(inode);

    truncate_inode_pages_final(&inode->i_data);
    invalidate_inode_buffers(inode);

    /* Free dynamic extent array */
    kfree(ii->xt);
    ii->xt = NULL;
    ii->xt_count = 0;
    ii->xt_capacity = 0;

    clear_inode(inode);
}
```

---

## Files to Modify

| File | Changes |
|------|---------|
| `advfs_internal.h` | Define `advfs_xtra_xt_t`, `ADVFS_BMT_XTRA_XTNTS`. Change `xt[ADVFS_BMT_XTNTS]` to `*xt` + `xt_capacity`. |
| `advfs_inode.c` | `fill_inode`: kmalloc initial xt, read chain. `write_inode`: persist overflow. `evict_inode`: kfree xt. |
| `advfs_iomap.c` | `iomap_begin`: on non-contiguous alloc, call `advfs_extent_add` instead of ENOSPC. |
| `advfs_ftx.c` or agents file | Implement agent 19 real redo/undo callbacks. |
| `advfs_dir.c` | `advfs_create`: primary extent array init with kmalloc. |

## Safety Rules

1. **krealloc under GFP_NOFS** — extent array grows in write context.
2. **kfree in evict_inode** — must happen before clear_inode.
3. **Chain depth limit** — `ADVFS_MAX_CHAIN_DEPTH` (10000) bounds the walk.
4. **advfs_extent_lookup still works** — it takes `(xt, count)` params,
   doesn't care if array is stack or heap.
5. **FTX agent 19** — overflow mcell creation under FTX for crash safety.
6. **Backward compatible** — single-extent files (no chain) still work
   exactly as before. The chain is only created when a second non-contiguous
   extent is needed.

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module

# Basic: existing tests still pass
./test_write_overwrite.sh
./test_write_append.sh
./test_extend_file.sh
./test_create_file.sh

# Multi-extent: fragment SBM then write large file
./test_new_extent.sh    # this test was written for exactly this scenario

# Stress: create+delete cycles fragment SBM, then extend
# (this previously hit ENOSPC due to single-extent limit)

# Full regression
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate 3.5

1. Files with multiple non-contiguous extents work (read + write + persist)
2. `test_new_extent.sh` PASS (fragment SBM, force multi-extent, verify)
3. Large file on fragmented volume doesn't ENOSPC (uses overflow mcells)
4. advfsdb verify clean (SBM consistent with extent map)
5. Single-extent files still work (backward compatible)
6. Zero KASAN/LOCKDEP/UBSAN
7. No regression in any existing test

## Commit Strategy

On `kernel/multi-extent`:

1. `kernel: add advfs_xtra_xt_t and dynamic extent array in inode_info`
2. `kernel: read chained BSR_XTRA_XTNTS in fill_inode`
3. `kernel: add advfs_extent_add for non-contiguous allocation`
4. `kernel: create overflow mcells in write_inode for multi-extent files`
5. `kernel: implement agent 19 (FTA_BS_XTNT_CRE_XTRA_REC_V1) redo/undo`
6. `kernel: free dynamic extent array in evict_inode`

## What NOT To Do

- Do NOT implement extent coalescing (merge adjacent extents). Phase 6.
- Do NOT replace linear scan with rb-tree. Phase 6.
- Do NOT grow BMT (if no free mcells for overflow, return ENOSPC). Phase 4.
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
