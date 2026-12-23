# Fix: Journal Log Lifecycle — Crash After ~100 Mount Cycles

**Purpose:** Fix kernel panic caused by journal log state accumulating
across mount sessions. The log tail advances but never resets, causing
log wrap → stale page reads → panic around mount cycle 80-100.

**Usage:** `Read planning/kernel_impl/42_fix_log_lifecycle_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/fix-log-lifecycle main
# Targeted fix. Never commit to main.
```

## The Bug

The module panics around mount cycle 80-100 during repeated
mount → write → sync → umount cycles on the same image.

**Reproduction:** Mount a 64M populated image RW, write to hello.txt,
sync, umount. Repeat 100 times. Kernel panics around cycle 80-100.

## Root Cause

Three interacting bugs in `advfs_log.c`:

### Bug A: `next_lsn` resets to 1 on every mount

Line 421 of `advfs_log_init`:
```c
init_state:
    mutex_init(&j->log_lock);
    j->next_lsn = 1;       /* ← WRONG: should continue from last LSN */
    j->tail_pg = 0;
    j->active = true;
```

Each mount session starts LSNs from 1. After mount 2, log page 0 has
LSN=1 (from mount 2) while page 5 has LSN=5 (from mount 1). The
safe-page protocol stamps `thisPageLSN` into every 512-byte sector.
When `advfs_log_find_tail` checks sector LSN consistency, the
non-monotonic LSNs cause false "valid" detections on stale pages.

### Bug B: `advfs_log_find_tail` doesn't handle accumulated pages

`find_tail` scans from page 0 forward, looking for the first invalid
page. After 80 mounts, pages 0-400 all have valid headers from
previous sessions. `find_tail` returns `tail_pg = 401` (or wraps to 0
if all 512 pages look valid). New writes go to page 401+, eventually
wrapping past 512 → writing beyond the log extent → **corruption or
unmapped I/O → panic**.

### Bug C: `advfs_log_shutdown` doesn't invalidate old pages

`shutdown` writes a single clean marker page at `tail_pg`. All pages
before `tail_pg` from the current and previous sessions remain "valid"
on disk. On next mount, `find_tail` sees them and positions the tail
after ALL of them, not just after the current session's pages.

## The Fix

**On clean shutdown: reset the log to pristine state.** After writing
the checkpoint marker, zero page 0 to invalidate the log. On next mount,
`find_tail` immediately returns `tail_pg = 0`.

**On mount: if the log is clean, start fresh.** If the first page
is the clean marker (`curLastRec == -1`), set `tail_pg = 0` and
`next_lsn` from the marker's LSN + 1. Don't scan further.

**On mount: if the log is dirty, scan for highest LSN.** Recovery
needs this anyway. Set `next_lsn` = highest LSN found + 1.

### Fix 1: `advfs_log_shutdown` — invalidate log on clean unmount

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

    /*
     * Write an EMPTY page at index 0 to invalidate the entire log.
     * On next mount, find_tail sees curLastRec=-1 at page 0 → tail=0.
     * This replaces the old approach of writing at tail_pg, which left
     * stale valid pages from previous sessions.
     */
    pg->hdr.thisPageLSN.num = j->next_lsn;
    pg->hdr.pgType = ADVFS_PGT_FTXLOG;
    pg->hdr.pgSafe = ADVFS_LOG_DIRTY;
    pg->hdr.curLastRec = -1;    /* empty = clean */
    pg->trlr.pgType = ADVFS_PGT_FTXLOG;

    advfs_log_write_page(sbi, 0, pg);  /* write to PAGE 0, not tail_pg */

    if (sbi->io.flush)
        sbi->io.flush(sbi->io.ctx);

    kfree(pg);
    j->active = false;
}
```

### Fix 2: `advfs_log_find_tail` — detect clean log immediately

```c
int advfs_log_find_tail(struct advfs_sb_info *sbi, uint32_t *tail_out)
{
    struct advfs_journal *j = &sbi->journal;
    advfs_log_pg_t *pg;
    uint32_t p;
    uint32_t highest_lsn = 0;

    pg = kmalloc(sizeof(*pg), GFP_KERNEL);
    if (!pg)
        return -ENOMEM;

    /* Check page 0 first — clean shutdown writes marker here */
    {
        uint64_t off = (uint64_t)j->log_blk * ADVFS_PGSZ;
        int rc = sbi->io.read(sbi->io.ctx, off, pg, sizeof(*pg));

        if (rc == ADVFS_E_OK && pg->hdr.curLastRec == (int16_t)-1) {
            /* Clean log — start fresh */
            *tail_out = 0;
            j->next_lsn = pg->hdr.thisPageLSN.num + 1;
            if (j->next_lsn == 0)
                j->next_lsn = 1;  /* guard overflow */
            kfree(pg);
            return 0;
        }
    }

    /* Dirty log — scan for actual tail and highest LSN */
    for (p = 0; p < j->log_pg_count; p++) {
        uint64_t off = (uint64_t)(j->log_blk + p) * ADVFS_PGSZ;
        int rc = sbi->io.read(sbi->io.ctx, off, pg, sizeof(*pg));

        if (rc != ADVFS_E_OK || !log_pg_is_valid(pg)) {
            *tail_out = p;
            j->next_lsn = highest_lsn + 1;
            kfree(pg);
            return 0;
        }

        if (pg->hdr.thisPageLSN.num > highest_lsn)
            highest_lsn = pg->hdr.thisPageLSN.num;
    }

    /* All pages valid (full log) — tail wraps to 0 */
    *tail_out = 0;
    j->next_lsn = highest_lsn + 1;
    kfree(pg);
    return 0;
}
```

### Fix 3: `advfs_log_init` — remove hardcoded `next_lsn = 1`

```c
init_state:
    mutex_init(&j->log_lock);
    /* next_lsn is set by advfs_log_find_tail — do NOT reset here */
    j->tail_pg = 0;
    j->active = true;

    return advfs_log_find_tail(sbi, &j->tail_pg);
```

Remove the `j->next_lsn = 1;` line. Let `find_tail` set it based on
what's actually in the log.

---

## Files to Modify

| File | Changes |
|------|---------|
| `advfs_log.c` | Fix `advfs_log_shutdown` (write to page 0), fix `advfs_log_find_tail` (detect clean, track highest LSN), fix `advfs_log_init` (remove next_lsn=1) |

No new files. No header changes. ~30 lines changed.

## Safety

1. **Clean shutdown writes to page 0** — this means page 0 is always
   either a clean marker or the first record page. Simple, predictable.
2. **`next_lsn` continuity** — across mount cycles, LSNs monotonically
   increase. Safe-page protocol works correctly because sector LSNs
   are always from the current or most recent session.
3. **Dirty log scan** — for recovery (3.2), `find_tail` still scans all
   pages and tracks highest LSN. Recovery sets `next_lsn` correctly.
4. **No log format change** — same page structure, same safe-page protocol.

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module

# THE REPRODUCER: 100+ mount-write-umount cycles
# Must NOT panic. This was the bug.
mkfs_advfs -s 64m -d cycletest -f default /tmp/lifecycle_test.img
LOOPDEV=$(sudo losetup --find --show /tmp/lifecycle_test.img)
sudo rmmod advfs 2>/dev/null; sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko

FAILURES=0
for i in $(seq 1 150); do
    sudo mount -t advfs "$LOOPDEV" /mnt/advfs-test 2>/dev/null || { FAILURES=$((FAILURES+1)); continue; }
    echo "cycle-$i" | sudo tee /mnt/advfs-test/hello.txt > /dev/null 2>&1
    sync
    sudo umount /mnt/advfs-test 2>/dev/null || FAILURES=$((FAILURES+1))
    [ $((i % 25)) -eq 0 ] && echo "  Cycle $i OK"
done
echo "150 cycles: $FAILURES failures (was: panic at ~85)"

advfsdb /tmp/lifecycle_test.img verify
sudo losetup -d "$LOOPDEV"
rm -f /tmp/lifecycle_test.img

# Full regression
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. **150 mount-write-umount cycles: 0 failures, 0 panics** (was: panic at ~85)
2. advfsdb verify clean after 150 cycles
3. All existing tests pass
4. Zero KASAN/LOCKDEP/UBSAN

## Commit

```
kernel: fix journal log lifecycle — panic after ~100 mount cycles

Three bugs in advfs_log.c caused kernel panic around mount cycle 80-100:

1. next_lsn reset to 1 on every mount — non-monotonic LSNs break
   safe-page protocol validation across sessions
2. advfs_log_find_tail didn't handle accumulated pages from previous
   mount sessions — tail advanced past log extent on wrap
3. advfs_log_shutdown wrote clean marker at tail_pg, not page 0 —
   stale valid pages from previous sessions confused find_tail

Fix: shutdown writes clean marker to page 0 (invalidates entire log).
find_tail detects clean marker at page 0 → tail=0, next_lsn from
marker. On dirty log, scan tracks highest LSN for continuity.

```

---

## Blog Post: Post 25

Write `blog/posts/25-the-hundred-mount-crash.md` with the title:

**"The Hundred-Mount Crash: What Six AI Kernel Reviewers and an AI Army Missed"**

This is the story of a bug that survived:
- A 14-section FTX design document reviewed by 6 AI kernel-reviewer personas
- 15 FTX agent implementations, each with redo/undo callbacks
- A Tru64-compatible operational logger with safe-page protocol
- A 4-pass crash recovery engine
- A KASAN investigation that found and fixed a completely different bug
- A log interleaving fix that Ext4 Reviewer spotted in R2 review
- 73 test scripts including 100x mount-cycle tests
- Multiple full E2E integration gate runs

...and was finally caught by a simple loop: mount, write, umount, repeat
100 times.

### The Story Arc

**Act 1: The Setup.** We built a real transactional filesystem. Phase 2
gave us write support, SBM allocation, directory mutation, and a physical
journal. Phase 3 replaced the journal with an operational FTX system —
15 agents, nested transactions, atomic create/unlink/rename. Six kernel
maintainers (XFS Reviewer, Iomap Reviewer, Ext4 Reviewer, Transaction Reviewer, Btrfs Reviewer, Concurrency Engineer) reviewed
every line across 60+ review documents. We found and fixed a KASAN
use-after-free, a metadata corruption bug, a log record interleaving
race, and a UBSAN shift overflow. The codebase felt bulletproof.

**Act 2: The Hubris.** We ran our test suite. P1: 17/27 pass (same
baseline). Write tests: pass. Journal tests: pass. Recovery tests: pass.
Concurrent tests: ready to run. We were one gate away from declaring
Phase 3 complete.

**Act 3: The Crash.** Test engineer runs the standard 100x mount-cycle
stress test — the SAME test that's been passing since Phase 2.2. Cycle
20: fine. Cycle 50: fine. Cycle 80: fine. Cycle 87: **kernel panic. VM
reboots.**

The test that caught it wasn't clever. It wasn't concurrent. It wasn't
a crash-recovery scenario. It was the dumbest possible test: mount,
write "hello", sync, umount. Do it 100 times.

**Act 4: The Investigation.** The log lifecycle had three interacting bugs
that only manifested after ~80 mount sessions on the same image:

1. **`next_lsn = 1` on every mount.** The LSN counter — the heartbeat of
   the entire transaction system, the number that the safe-page protocol
   stamps into every 512-byte sector for torn-write detection — reset to
   1 on every mount. Mount 1 writes LSN 1-5. Mount 2 writes LSN 1-3.
   Mount 80 writes LSN 1-2. The log now has 80 different pages all
   claiming to be "LSN 1" from 80 different sessions.

2. **`find_tail` saw ghost pages.** The tail-finding algorithm scans
   forward from page 0 looking for the first "invalid" page. But ALL
   pages from ALL 80 previous sessions still had valid headers. The tail
   kept advancing: page 5, page 10, page 400... Eventually wrapping past
   the 512-page log extent into unmapped territory. Boom.

3. **Shutdown didn't clean up.** `advfs_log_shutdown` wrote a clean
   marker at `tail_pg` (say, page 402), but pages 0-401 from previous
   sessions were still there. Next mount: "oh look, 402 valid pages,
   my tail must be at 403."

These three bugs were individually benign for 79 mounts. Only when the
accumulated ghost pages filled all 512 slots did the wrap happen, the
unmapped I/O fire, and the kernel go down.

**Act 5: The Lesson.** Six AI kernel reviewers reviewed the log code. They
looked for race conditions (Ext4 Reviewer found one). They looked for lock
ordering (Concurrency Engineer approved it). They looked for crash recovery
correctness (all 6 signed off). They looked for memory safety (Iomap Reviewer
found the KASAN bug).

Nobody asked: "what happens if you mount this image 100 times?"

The bug was invisible to code review because each function was correct
in isolation:
- `advfs_log_init`: initializes state. Looks fine.
- `advfs_log_find_tail`: scans for first invalid page. Looks fine.
- `advfs_log_shutdown`: writes clean marker. Looks fine.
- `next_lsn = 1`: initializes counter. Looks fine.

The bug lived in the INTERACTION between sessions — state that
accumulated on disk across mount cycles, never visible in a single
code review pass. It's the filesystem equivalent of a memory leak:
each mount session "leaks" 5 valid log pages, and after 100 sessions
the "heap" is exhausted.

**The fix is 30 lines:** Shutdown writes to page 0 (not tail_pg).
`find_tail` checks page 0 first — if it's a clean marker, tail=0,
done. `next_lsn` comes from the marker, not hardcoded to 1.

**The meta-lesson:** The most dangerous bugs aren't the ones you test
for. They're the ones that hide behind "looks fine" in code review
and only emerge from the tedious, unimaginative, but absolutely
essential practice of running the same dumb test 100 times in a row.

### Tone

Write it as a developer war story. Self-deprecating but technically
precise. The humor comes from the contrast between the sophistication
of what we built (FTX operational transactions, safe-page torn-write
detection, 4-pass recovery) and the simplicity of what killed it
(mount, write, umount, repeat).

Include the actual code snippets showing the three bugs. Show the fix.
End with something like: "The test that saves your filesystem isn't
the clever one. It's the boring one that refuses to stop at iteration 79."

### Format

Same as previous blog posts. Markdown. ~800-1200 words. Include code
snippets. Reference the review process and how many eyes looked at this
code before the bug was found.

---

## What NOT To Do

- Do NOT change the log page format
- Do NOT change recovery logic (it handles dirty logs correctly)
- Do NOT zero all 512 pages on shutdown (too slow — one page write is enough)
- Do NOT modify lib/advfs/, include/advfs/, tests/, tools/
- Do NOT commit to main
