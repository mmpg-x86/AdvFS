# Fix: NULL Pointer Crash in advfs_log_init After Extended Mount Cycling

**Purpose:** Fix kernel panic (NULL pointer dereference at RIP 0x0) in
`advfs_log_init` that occurs after sustained mount/write/umount cycling
(>50 cycles). This is the Phase 3 overnight gate blocker.

**Usage:** `Read planning/kernel_impl/46_fix_log_init_crash_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/fix-log-init-crash main
# Targeted fix. Never commit to main.
```

## The Crash

```
BUG: kernel NULL pointer dereference, address: 0000000000000000
RIP: 0010:0x0
Call Trace:
  advfs_log_init+0x857/0x9c0 [advfs]
  advfs_fill_super.cold+0x1026/0x16b4 [advfs]
  get_tree_bdev_flags+0x324/0x610
  vfs_get_tree+0x8b/0x2f0
```

**Reproduction:** Mount a 64M image RW, write to hello.txt, sync, umount.
Repeat >50 times. Kernel panics during mount (not umount). PID is the
`mount` process. The crash is a `call *%reg` where the register is 0x0.

**Key registers:**
- `R14 = 0x0` — the NULL function pointer being called
- `RBP = 0x200` (512) — `ADVFS_LOG_DEFAULT_PGS`
- `RCX = 0x2000` (8192) — `ADVFS_PGSZ`
- `RSI = 0x40000` (262144) — byte offset (512 * 512)
- Crash at offset `+0x857` in `advfs_log_init` (~2.4KB function)

## Root Cause Analysis

Two interacting bugs in `advfs_log.c`:

### Bug A: `advfs_log_shutdown` clean marker corrupted by `make_pg_safe`

`advfs_log_shutdown` (line 458-486) writes a clean marker to page 0:

```c
pg->hdr.pgSafe = ADVFS_LOG_DIRTY;   /* line 477 — wants DIRTY */
pg->hdr.curLastRec = -1;            /* line 478 — empty = clean */
advfs_log_write_page(sbi, 0, pg);   /* line 481 */
```

But `advfs_log_write_page` (line 95-108) calls `advfs_log_make_pg_safe`
(line 100) which **overwrites `pgSafe` to `ADVFS_LOG_CLEAN`** (line 35)
and stamps `thisPageLSN` into every 512-byte sector.

The shutdown code intends to write a page with `pgSafe = DIRTY` and
`curLastRec = -1` as the clean marker. But what actually lands on disk
is `pgSafe = CLEAN` with LSN-stamped sectors — a page that looks like
a valid log page to `log_pg_is_valid`, not like a clean marker.

### Bug B: `advfs_log_find_tail` clean detection reads raw page but checks wrong fields

`find_tail` (line 114-166) reads page 0 with a raw `io.read` (not
`advfs_log_read_page` which would call `restore_pg`). It checks:

```c
if (rc == ADVFS_E_OK &&
    pg->hdr.curLastRec == (int16_t)-1 &&
    pg->hdr.pgType == ADVFS_PGT_FTXLOG) {
    /* Clean log — start fresh */
```

But on disk, the page has been through `make_pg_safe`:
- `curLastRec` is at byte offset 20-21 of the header
- Sector 0 (bytes 0-511) is NOT modified by `make_pg_safe` (only sectors 1-15 get LSN stamps)
- So `curLastRec` at offset 20 should still be -1... **unless** the page was subsequently overwritten by a log record write on a later mount

Actually the real problem is: after `make_pg_safe` runs, the page on
disk has `pgSafe = CLEAN`. The `log_pg_is_valid` function treats it as
a valid log page. On the NEXT mount, if `find_tail` doesn't catch it
as a clean marker (because `curLastRec` check is correct but some other
condition fails), the dirty-log scan path runs, which tries to scan all
512 pages, finds accumulated pages from previous sessions...

### Bug C: The actual NULL pointer

At offset +0x857, `advfs_log_init` is in the **allocation path** (step 2,
lines 377-444). This path fires when the RBMT cell 3 check at line 360-374
fails to find a valid log extent.

**Why would it fail on a subsequent mount?** Because:
1. First mount: allocates log, writes RBMT cell 3 (line 430: `sbi->io.write`)
2. Subsequent mounts: reads RBMT cell 3 (line 354: `advfs_bmt_read_page`)
3. After N mounts, if the RBMT page was corrupted by any other write
   (SBM, BMT, or a wild write from the safe-page LSN stamping), the
   `advfs_mcell_find_rec` call at line 360 returns NULL → falls through
   to the allocation path at line 377
4. The allocation path calls `advfs_extent_alloc` (line 389) which may
   fail or return a block overlapping reserved metadata
5. Then calls `sbi->io.write` at line 430 to update RBMT — but if the
   SBM is exhausted (leaked blocks), `advfs_extent_alloc` returned an
   error and `log_blk = 0`, the code falls through to the `log_pgs == 0`
   check at line 397 → `j->active = false; return 0;`
6. But the function then jumps to `init_state` (line 446) where
   `j->active = true` is set... wait, no — if `log_pgs == 0` the
   function returns early at line 401.

**Let me re-examine.** The allocation path at line 388-395 tries several
sizes. If ALL fail, `log_pgs == 0` → returns with `j->active = false`.
No crash here. But if ONE succeeds with a bad block, and then the RBMT
write at line 430 calls `sbi->io.write` which is... should be non-NULL
for RW mount.

**The most likely scenario:** After many mounts, the RBMT read succeeds
but `advfs_mcell_find_rec` returns a valid-looking but stale pointer
from a previous log allocation that was partially overwritten. The code
reads garbage for `xxr->firstXtnt.xCnt` and `bsXA[0].vdBlk`, which
appear as `0` or invalid → falls through to allocation path → tries
to allocate new log pages → calls `advfs_extent_alloc` with SBM under
pressure → something goes wrong.

## Investigation Steps (DO THESE FIRST)

Before writing a fix, add diagnostic printk to identify the exact crash
path. This is ~10 lines of debug, not a fix:

### Step 1: Add printk at the start of each path in advfs_log_init

```c
/* At line 360, after finding RBMT cell 3: */
printk(KERN_DEBUG "advfs: log_init: RBMT cell 3 xCnt=%u vdBlk=%u\n",
    xxr ? ADVFS_R16(xxr->firstXtnt.xCnt) : 0,
    xxr ? ADVFS_R32(xxr->firstXtnt.bsXA[0].vdBlk) : 0);

/* At line 371, before goto init_state: */
printk(KERN_DEBUG "advfs: log_init: existing log at blk %u, %u pages\n",
    j->log_blk, j->log_pg_count);

/* At line 377, entering allocation path: */
printk(KERN_DEBUG "advfs: log_init: no existing log — entering alloc path\n");

/* At line 397, if allocation failed: */
printk(KERN_DEBUG "advfs: log_init: alloc failed, WAL disabled\n");

/* At line 441, after successful allocation: */
printk(KERN_DEBUG "advfs: log_init: NEW log allocated at blk %u, %u pages\n",
    log_blk, log_pgs);

/* At line 446, init_state entry: */
printk(KERN_DEBUG "advfs: log_init: init_state: next_lsn will be set by find_tail\n");
```

### Step 2: Add printk in advfs_log_find_tail

```c
/* At line 132, clean marker check: */
printk(KERN_DEBUG "advfs: find_tail: page 0: curLastRec=%d pgType=%u pgSafe=%u LSN=%u\n",
    (int)pg->hdr.curLastRec, pg->hdr.pgType, pg->hdr.pgSafe,
    pg->hdr.thisPageLSN.num);
```

### Step 3: Add printk in advfs_log_shutdown

```c
/* At line 475, before writing marker: */
printk(KERN_DEBUG "advfs: log_shutdown: writing clean marker, next_lsn=%u\n",
    j->next_lsn);
```

### Step 4: Reproduce

```bash
# Build with debug printk
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

# Run 60 cycles (crash was >50)
mkfs_advfs -s 64m -d diagtest -f default /tmp/diag_test.img
LOOPDEV=$(sudo losetup --find --show /tmp/diag_test.img)
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

for i in $(seq 1 60); do
    sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test 2>/dev/null || {
        echo "CRASH at cycle $i"
        sudo dmesg | grep 'advfs.*log_init\|advfs.*find_tail\|advfs.*log_shutdown\|BUG:' | tail -30
        break
    }
    echo "cycle-$i" | sudo tee /mnt/advfs-test/hello.txt > /dev/null 2>&1
    sync
    sudo umount /mnt/advfs-test
done

# Capture dmesg log_init trace
sudo dmesg | grep 'advfs.*log_init\|advfs.*find_tail\|advfs.*log_shutdown' | tail -60
```

This tells us:
1. Is the allocation path firing on subsequent mounts? (Should NOT be)
2. What does page 0 look like when read by find_tail? (Should be clean marker)
3. What LSN values are accumulating across mounts?

### Step 5: Apply the Fix Based on Findings

Based on what the diagnostics show, apply ONE of these fixes:

---

## Likely Fix A: Bypass `make_pg_safe` for Clean Marker

If the problem is that `make_pg_safe` corrupts the clean marker, write
the shutdown marker directly via `io.write` without going through
`advfs_log_write_page`:

```c
void advfs_log_shutdown(struct advfs_sb_info *sbi)
{
    struct advfs_journal *j = &sbi->journal;
    advfs_log_pg_t *pg;

    if (!j->active)
        return;

    pg = kzalloc(sizeof(*pg), GFP_KERNEL);
    if (!pg)
        return;

    pg->hdr.thisPageLSN.num = j->next_lsn;
    pg->hdr.pgType = ADVFS_PGT_FTXLOG;
    pg->hdr.pgSafe = ADVFS_LOG_DIRTY;
    pg->hdr.curLastRec = -1;
    pg->trlr.pgType = ADVFS_PGT_FTXLOG;

    /* Write DIRECTLY — do NOT call advfs_log_write_page which runs
     * make_pg_safe and overwrites pgSafe to CLEAN + stamps sector LSNs.
     * The clean marker must have pgSafe=DIRTY so find_tail's raw read
     * doesn't confuse it with a valid log page. */
    {
        uint64_t off = (uint64_t)j->log_blk * ADVFS_PGSZ;
        if (sbi->io.write)
            sbi->io.write(sbi->io.ctx, off, pg, sizeof(*pg));
    }

    if (sbi->io.flush)
        sbi->io.flush(sbi->io.ctx);

    kfree(pg);
    j->active = false;
}
```

AND update `advfs_log_find_tail` to check `pgSafe == ADVFS_LOG_DIRTY`
as part of the clean marker detection:

```c
if (rc == ADVFS_E_OK &&
    pg->hdr.curLastRec == (int16_t)-1 &&
    pg->hdr.pgType == ADVFS_PGT_FTXLOG &&
    pg->hdr.pgSafe == ADVFS_LOG_DIRTY) {  /* ADD THIS */
    /* Clean log — start fresh */
```

## Likely Fix B: Defensive NULL Check in Allocation Path

If the crash is because the allocation path fires when it shouldn't
(RBMT corruption), add defensive checks:

```c
/* At line 430, before RBMT write: */
if (!sbi->io.write) {
    kfree(rbmt2);
    j->active = false;
    return -EIO;
}
```

AND add a guard to prevent re-allocation when log already exists:

```c
/* At line 377, before entering allocation: */
if (j->log_blk != 0 && j->log_pg_count != 0) {
    printk(KERN_WARNING "advfs: log_init: log extent found but "
        "check failed — using existing at blk %u\n", j->log_blk);
    goto init_state;
}
```

## Likely Fix C: `advfs_log_find_tail` Returns Without Setting `next_lsn`

Check if there's a code path where `find_tail` returns 0 (success) but
`j->next_lsn` is still 0 (uninitialized). If `next_lsn == 0`, the
shutdown marker writes `thisPageLSN.num = 0`, which may cause
`find_tail` on next mount to misread the page.

Add at the end of `advfs_log_find_tail`, before every return:
```c
if (j->next_lsn == 0)
    j->next_lsn = 1;  /* never allow LSN 0 */
```

---

## Apply ALL THREE fixes — they're defensive and complementary

The crash may be from any of these causes depending on the exact mount
cycle count and disk state. All three fixes are small (~5 lines each)
and make the code more robust.

## Files to Modify

| File | Changes |
|------|---------|
| `advfs_log.c` | Fix shutdown to bypass make_pg_safe, fix find_tail clean detection, add defensive checks in alloc path, guard next_lsn == 0 |

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

# THE REPRODUCER: 200 mount cycles (crash was at >50)
mkfs_advfs -s 64m -d cycletest -f default /tmp/fix_test.img
LOOPDEV=$(sudo losetup --find --show /tmp/fix_test.img)
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

FAILURES=0
for i in $(seq 1 200); do
    sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); echo "FAIL mount $i"; break; }
    echo "cycle-$i" | sudo tee /mnt/advfs-test/hello.txt > /dev/null 2>&1
    sync
    sudo umount /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); echo "FAIL umount $i"; }
    [ $((i % 25)) -eq 0 ] && echo "  Cycle $i OK"
done
echo "200 cycles: $FAILURES failures"

advfsdb /tmp/fix_test.img verify
sudo losetup -d "$LOOPDEV"
rm -f /tmp/fix_test.img

# Full regression
cd ~/fs_research/tests/linux-module
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. **200 mount cycles: 0 failures, 0 panics**
2. advfsdb verify clean
3. All existing tests pass
4. Zero KASAN/LOCKDEP/UBSAN
5. dmesg shows clean log_init/log_shutdown cycle on every mount

## Commit

```
kernel: fix NULL pointer crash in advfs_log_init after >50 mount cycles

Three interacting bugs in the log lifecycle:

A. advfs_log_shutdown writes clean marker via advfs_log_write_page which
   calls make_pg_safe, overwriting pgSafe from DIRTY to CLEAN. The clean
   marker becomes indistinguishable from a valid log page on next mount.
   Fix: write clean marker directly via io.write, bypassing make_pg_safe.

B. advfs_log_find_tail clean marker detection doesn't check pgSafe field.
   A marker page with pgSafe=CLEAN (from bug A) passes the check but may
   cause find_tail to fall through to the dirty-log scan path.
   Fix: require pgSafe=DIRTY as part of clean marker signature.

C. No defensive guard when allocation path fires on a mount where the log
   extent already exists but RBMT check failed (stale data).
   Fix: if log_blk and log_pg_count are already set, skip allocation.

Also: guard against next_lsn==0 which produces invalid LSN values.

Serial log from crash:
  BUG: kernel NULL pointer dereference, address: 0000000000000000
  RIP: 0010:0x0
  Call Trace: advfs_log_init+0x857/0x9c0 [advfs]

```

## What NOT To Do

- Do NOT change the safe-page protocol
- Do NOT change the log record format
- Do NOT change recovery logic
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
