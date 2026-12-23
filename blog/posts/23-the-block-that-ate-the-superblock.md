# The Block That Ate the Superblock

*Post 23 in the AdvFS series. How an E2E stress test found a metadata
corruption bug that six rounds of expert code review missed, and what
the fix teaches about defense-in-depth in filesystem allocators.*

---

## The Bug Report

```
advfs (loop0): corrupt: domain root validation failed
    (rc=1, magic=0x61746164)
```

0x61746164. In ASCII, that's "atad" — little-endian for "data". Someone
wrote the string "data" into the block that holds the domain root. The
filesystem's superblock equivalent was overwritten by file content.

This showed up in a Phase 3 integration test: create 200 files, delete
100, update the remaining 100. On remount: "Structure needs cleaning."
The filesystem was destroyed.

Six reviewers across twelve rounds had approved every commit in the
write path. Zero KASAN hits. Zero UBSAN hits. Zero LOCKDEP violations.
The code was "clean." And it ate its own superblock.

## How We Found It

We didn't find it by reading code. We found it by running a test:

```bash
for i in $(seq 1 200); do
    sudo touch /mnt/advfs/mix_$i.txt
    echo "data-$i" > /mnt/advfs/mix_$i.txt
done
for i in $(seq 1 2 200); do
    sudo rm /mnt/advfs/mix_$i.txt
done
```

That's it. Create files. Delete half. The filesystem dies.

Simple overwrite tests pass. Single-file extend tests pass. 100x
mount/unmount cycle tests pass. But 200 creates plus 100 deletes?
Corruption.

## The Root Cause: Three Bugs Stacked

### Bug 1: Files never freed their blocks

When you delete a file on AdvFS, `advfs_unlink` removes the directory
entry and drops the link count. The VFS eventually calls `evict_inode`
to clean up the in-memory inode. Our `evict_inode` was:

```c
void advfs_evict_inode(struct inode *inode)
{
    truncate_inode_pages_final(&inode->i_data);
    invalidate_inode_buffers(inode);
    clear_inode(inode);
}
```

Notice what's missing? No call to free the file's disk blocks. Every
delete leaked blocks permanently. The SBM (Storage BitMap) still showed
them as allocated. On a fresh 128MB image, 200 file creates consumed
200+ blocks that were never returned, even after 100 deletes.

### Bug 2: mcell allocator read past the BMT

The BMT (Bitfile Metadata Table) holds per-file metadata cells. Our
mkfs creates 5 BMT pages (140 cells). When we needed cell 141, the
allocator code was:

```c
for (bmt_pg_idx = 0; bmt_pg_idx < 128; bmt_pg_idx++) {
    rc = advfs_bmt_read_page(&sbi->io, sbi->bmt_blk + bmt_pg_idx, bmt);
```

Hardcoded `128`. The BMT only has 5 pages. Pages 5-127 read whatever
happens to be at those disk offsets. If the random data at offset 6
looks like a BMT page with free cells, the allocator writes a real BMT
page there — overwriting whatever was actually at that location.

### Bug 3: No reserved-block protection

The SBM allocator had no concept of "blocks that must never be
allocated." When the free tree ran low (leaked blocks + new allocations
eating up free space), it could return any block marked as free —
including block 16, where the domain root lives.

On a correctly-initialized image, blocks 0-31 (MSFS_RESERVED_BLKS) are
marked allocated in the SBM. But if any bug in the chain (mkfs layout
math, SBM scan boundary, extent_free from a corrupt extent map) puts a
reserved block into the free tree, the allocator hands it out.

XFS Reviewer's analysis (XFS perspective) put it
best: "The allocator has no concept of blocks that must never be
allocated." Every layer in the stack assumed the layer below it would
protect reserved blocks. None of them did.

## The Fix: Defense-in-Depth

Three layers of protection, each independently sufficient:

**Layer 1: The allocator refuses reserved blocks.**

```c
#define ADVFS_MIN_DATA_BLK  (MSFS_RESERVED_BLKS + 128)

if (fr->start < ADVFS_MIN_DATA_BLK)
    return -ENOSPC;
```

Even if the SBM says block 16 is free, the allocator won't return it.

**Layer 2: The free path refuses reserved blocks.**

```c
if (vdblk < ADVFS_MIN_DATA_BLK)
    return -EUCLEAN;
```

Even if a corrupt extent map says to free block 16, it won't happen.

**Layer 3: SBM scan excludes reserved blocks from the free tree.**

```c
if (fr->start < ADVFS_MIN_DATA_BLK) {
    uint32_t skip = ADVFS_MIN_DATA_BLK - fr->start;
    fr->start += skip;
    fr->count -= skip;
}
```

Reserved blocks never enter the free tree in the first place.

Plus the actual leaked-block fix: `evict_inode` now frees SBM blocks
when `i_nlink == 0`. And `mcell_alloc` is bounded by the real BMT page
count instead of a hardcoded 128.

## After the Fix

```
advfsdb verify: OK
Remount: OK
KASAN: 0 (corruption-related)
Domain root: intact
```

The same 200-create + 100-delete workload that destroyed the filesystem
now runs clean. advfsdb verification passes. The image remounts.

## What the Reviews Caught vs. What They Missed

Across six reviewers and twelve rounds, code review caught:

- Buffer_head/iomap folio state conflicts (would have caused hangs)
- Lock ordering violations in the FTX path (would have caused deadlocks)
- Missing endian byte-swap in directory writes (latent on x86_64)
- Journal allocation bootstrap issues
- UBSAN shift-out-of-bounds in SBM bitmap math

Code review did NOT catch:

- `evict_inode` not freeing blocks (the code "looked correct" — it
  cleared the inode, what else is there?)
- `mcell_alloc` reading past BMT extent (128 looked like a reasonable
  limit)
- No reserved-block guard in the allocator (the SBM "should" have them
  marked allocated)

The pattern: review catches **API misuse** and **logic errors in
individual functions**. Review misses **emergent behavior** from the
interaction of multiple correct-looking components. The allocator is
correct. The SBM scanner is correct. The evict path is correct. But
together, under load, with block leaks accumulating across 200
operations, they produce corruption.

## The Lesson (Again)

Post 20 in this series was titled "E2E Testing Is King." This post is
the proof. The writeback persistence bug in that post was a two-line
fix (missing iomap callbacks). This one was a fundamental allocator
design flaw that only manifests under sustained create+delete pressure.

Both were invisible to review. Both were immediately visible to tests.

The filesystem development cycle is: **review for correctness, test for
behavior, fix what tests reveal, review the fixes, test again.** We're
on iteration three of this cycle, and each iteration finds a
qualitatively different class of bug.

Iteration 1: Writes don't persist (missing iomap callbacks).
Iteration 2: i_size not written to disk (missing write_inode).
Iteration 3: Allocator eats the superblock (missing defense-in-depth).

Each was caught by the same test infrastructure. Each was diagnosed
with help from the reviewers. Neither reviews alone nor tests alone
would have caught all three.

## Update: Six Reviewers, Unanimous Approval

We submitted the three-layer fix for review. All six approved.

Iomap Reviewer's review was the sharpest. He identified a deeper issue we
hadn't fixed: the FTX logger's `pin_page` (in-place buffer_head
modification) and the Phase 2 journal's `io.read/io.write` (copy-out,
modify, copy-back) can race on the same BMT page. The copy-back
overwrites in-place changes. He called it "RC1" and marked it NOT
FIXED — but agreed the defense-in-depth guards prevent the corruption
symptom. The structural fix comes in Phase 3 when FTX migration
unifies the I/O path.

XFS Reviewer's original corruption analysis — "the allocator has no concept
of blocks that must never be allocated" — was the key insight. The
fix implements exactly his three-layer recommendation. His R2 review:
"Corruption fix: APPROVED for merge."

And then KASAN spoke up:

```
BUG: KASAN: use-after-free in advfs_mcell_find_rec+0x20e/0x230
```

Fix the corruption, expose the memory safety bug. The stress test that
validates the fix simultaneously reveals the next issue. All six
reviewers agreed: the KASAN hit is a separate bug, not blocking for
the corruption fix merge, but the next item to investigate.

This is the rhythm now. Test finds bug. Review diagnoses root cause.
Fix addresses the symptom AND the structure. Review validates the fix
AND identifies the next layer. Test confirms the fix AND exposes what
was hiding underneath. Each cycle peels back one more layer.

---

*Next: the KASAN use-after-free in `advfs_mcell_find_rec`. One bug
masks another — fix the corruption and the memory safety bug appears.
It's turtles all the way down.*
