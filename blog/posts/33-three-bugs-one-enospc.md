# Three Bugs, One ENOSPC: How a Filesystem Can Fail Before Its First File

*Post #33 in the AdvFS Research series*

---

You just ran mkfs. You mount the filesystem. You type `echo hello > testfile`.
And the kernel says: **ENOSPC**. No space left on device. On a fresh, empty,
128 MB filesystem.

This is the story of how three bugs -- one in mkfs, one in the kernel
allocator, and one in the FTX transaction engine -- conspired to produce the
most baffling ENOSPC we've seen in this project. Each bug was invisible until
the one before it was fixed. Classic cascading failure.

## The Setup

Our AdvFS Linux kernel module had reached a milestone: mount worked, readdir
worked, the journal replayed correctly. Time to test writes. The simplest
possible write test:

```bash
mkfs_advfs -s 128m -d testdom -f default /tmp/test.img
mount -t advfs /dev/loop0 /mnt/advfs
echo hello > /mnt/advfs/testfile
```

Result: `No space left on device`. With 128 MB of free space.

## Bug 1: The `goto` That Ate 60% of Free Space (Kernel)

**File:** `advfs_alloc.c` (SBM bitmap allocator)
**Category:** Control flow error in kernel code

The SBM (Storage Bitmap) is AdvFS's free-space bitmap. Each bit represents one
8K page. At mount time, the kernel scans the entire SBM to build an in-memory
rb-tree of free runs -- contiguous sequences of unallocated pages.

The scan loop processes SBM pages word-by-word, bit-by-bit. When it hits the
end of the volume capacity, it does a `goto done_scan` to exit the nested
loops. But after the loop, there's critical trailing code that flushes the
*last* free run into the rb-tree:

```c
for (p = 0; p < vol->sbm_pg_count; p++) {
    for (w = 0; w < SBM_LONGS_PG; w++) {
        for (b = 0; b < 32; b++, cluster++) {
            if (cluster >= max_clusters)
                goto done_scan;  // <-- jumps past the flush!
            // ... accumulate free runs ...
        }
    }
}

/* Flush trailing free run */
if (in_run) {
    // insert last free run into rb-tree
}
done_scan:          // <-- label was AFTER the flush
    vol->total_clusters = cluster;
```

The `done_scan` label was *after* the trailing flush code. So when the scan
hit `max_clusters` (which it always does -- you always reach the end of the
volume), the last free run was silently dropped.

On our 128 MB image, the SBM had two free regions:
- Run 1: pages 160-6527 (6368 pages, ~50 MB) -- between metadata and SBM
- Run 2: pages 6544-16383 (9840 pages, ~77 MB) -- after SBM to end of volume

Only run 1 made it into the rb-tree. Run 2 -- 60% of the filesystem's free
space -- vanished. The `df` output showed 6368 free clusters instead of 16208.

**The fix:** Move the `done_scan:` label to *before* the trailing flush:

```c
done_scan:
    /* Flush trailing free run (must execute even when the inner
     * loop hits max_clusters and gotos here) */
    if (in_run) {
        // insert last free run into rb-tree
    }
out:
    vol->total_clusters = cluster;
```

Two labels, clear intent. The `goto` from the inner loop lands at `done_scan`,
which executes the flush, then falls through to `out`.

**Lesson:** When `goto` exits nested loops, audit every line between the target
label and the end of the function. Trailing cleanup code is easily orphaned.

## Bug 2: The Directory That Couldn't Find Its Own Free Space (mkfs)

**File:** `tools/mkfs/main.c` (userspace mkfs)
**Category:** On-disk format error in userspace tool

With bug 1 fixed, we had 16208 free clusters. Plenty of space. Still ENOSPC.

The strace told us `openat(O_CREAT)` failed, not `write()`. File creation
couldn't even *start*. We added diagnostic printk to trace the call chain:

```
ftx_start -> tag_alloc (ok) -> mcell_alloc (ok) -> dir_add_entry -> ENOSPC
```

`dir_add_entry` scans directory pages for free space. The root directory had
one page with two entries (`.` and `..`), occupying 40 bytes out of 8172 usable
bytes. Over 99% free. Yet the scan found nothing.

The problem was in how mkfs wrote the root directory page. AdvFS directories
use a record-based format: each entry has a header (`tag_num`, `size`,
`namecount`, then name bytes). Free space is represented as a *free entry* --
a record with `tag_num = 0`, `size = free_region_size`, `namecount = 0`.

mkfs wrote the `.` and `..` entries correctly, then... stopped. The remaining
8140 bytes were all zeros. And zero bytes are not the same as a free entry.

The directory iterator walks entries by reading the `size` field at each
position to know how far to advance. At the end of `..`, it reads the next
potential entry at offset 40. The `size` field is zero. An entry with size
zero is invalid (minimum entry is 12 bytes), so the iterator stops. It never
discovers the 8140 bytes of free space.

**The fix:** After writing `.` and `..`, mkfs now writes a free-space entry:

```c
{
    uint32_t free_space = ADVFS_DIR_USABLE_SZ - off_in_pg;
    uint32_t tag_zero = 0;
    uint16_t fsz  = ADVFS_W16((uint16_t)free_space);
    uint16_t fnc  = 0;

    memcpy(&page[off_in_pg + 0], &tag_zero, 4);  /* tag_num = 0 */
    memcpy(&page[off_in_pg + 4], &fsz, 2);       /* size */
    memcpy(&page[off_in_pg + 6], &fnc, 2);       /* namecount = 0 */
}
```

Eight bytes that make the difference between a functional directory and one
that can never accept a new file.

**Lesson:** Zero-initialized is not the same as properly formatted. When a data
structure uses sentinel values or record-based iteration, every region of the
structure must be explicitly initialized with valid records -- including free
space.

## Bug 3: The 4K Buffer Serving an 8K Filesystem (Kernel)

**File:** `advfs_ftx.c` (FTX transaction engine)
**Category:** Architecture mismatch in kernel code

With bugs 1 and 2 fixed, file creation succeeded. `dmesg` showed no errors.
And then KASAN lit up:

```
BUG: KASAN: slab-out-of-bounds in advfs_dir_add_entry+0xb31
Write of size 8140 at addr ffff...
```

A `memset(ep, 0, 8140)` was writing past the end of a 4K buffer.

The root cause: AdvFS pages are 8K (`ADVFS_PGSZ = 8192`), but on x86_64 with
`PAGE_SIZE = 4096`, the kernel's block layer uses 4K blocks. Our
`sb_set_blocksize(sb, min(ADVFS_PGSZ, PAGE_SIZE))` correctly set 4K blocks.
But the FTX transaction engine's `pin_page` function was handing out raw
`buffer_head` pointers:

```c
bh = __bread(bdev, advfs_blk_to_lin(blk, sb), sb->s_blocksize);
// Returns 4K buffer... but callers treat it as 8K
```

Every caller did something like:

```c
bh = advfs_ftx_pin_page(sbi, &handle, bdev, blk);
tdir = (advfs_tdir_pg_t *)bh->b_data;  // Cast 4K buffer to 8K struct
// Write to tdir->fields_past_4K... BOOM
```

This is the kind of bug that works perfectly on architectures where PAGE_SIZE
equals the filesystem's page size (Alpha, ia64 -- the platforms Tru64 ran on),
then explodes on x86_64.

**The fix:** A three-part rework of the FTX pin mechanism:

1. **`advfs_ftx_pin_page`** now detects when `ADVFS_PGSZ > s_blocksize`,
   pins *both* 4K blocks, and merges them into a single 8K kmalloc'd buffer.

2. **New `advfs_ftx_pin_buf(handle, bh)`** returns the merged 8K buffer if
   one exists, otherwise `bh->b_data`. All 13 callers across 4 files were
   updated.

3. **Commit path** copies the merged buffer back into both buffer_heads and
   marks both dirty.

```c
// Pin: read both halves, merge
bh  = __bread(bdev, lin_blk, 4096);
bh2 = __bread(bdev, lin_blk + 1, 4096);
merged = kmalloc(8192, GFP_NOFS);
memcpy(merged, bh->b_data, 4096);
memcpy(merged + 4096, bh2->b_data, 4096);

// Commit: split back
memcpy(bh->b_data, merged, 4096);
memcpy(bh2->b_data, merged + 4096, 4096);
mark_buffer_dirty(bh);
mark_buffer_dirty(bh2);
```

**Lesson:** When porting a filesystem from an architecture where page size
matched the FS block size, *every* buffer I/O path must be audited for the
smaller page size case. The `buffer_head` abstraction doesn't protect you --
it happily gives you a buffer smaller than what you asked for (clamped to
`s_blocksize`).

## The Cascade

What made this debugging session memorable was the perfect cascade:

1. **Bug 1 masked bug 2.** With only 6368 free clusters (from the lost run),
   we initially suspected the allocator. We found and fixed the goto bug.

2. **Bug 2 was invisible until bug 1 was fixed.** With correct free space
   counts, we could confirm the allocator had blocks to give -- the problem
   was the directory layer. Adding diagnostic printk revealed the empty
   scan.

3. **Bug 3 was invisible until bug 2 was fixed.** With the free-space entry
   in place, `dir_add_entry` finally found space and tried to write an
   8K entry into a 4K buffer. KASAN caught it on the first attempt.

Each fix peeled back a layer to reveal the next bug. Without KASAN, bug 3
would have silently corrupted memory -- the write happened to land in an
adjacent slab allocation, and the test would have "worked" on non-debug
kernels.

## What We Got Right

- **KASAN debug kernel.** Building with `CONFIG_KASAN=y` turned a silent
  memory corruption into an immediate, pinpointed crash. Worth every
  cycle of overhead.

- **Diagnostic printk discipline.** We added targeted printk, found the bug,
  then removed all diagnostic output before committing. The final commit
  has zero debug printk statements.

- **Two-phase debugging.** For each bug, we first confirmed the *symptom*
  (strace for ENOSPC, Python script to validate SBM on disk, dmesg for
  KASAN), then traced the *cause* through the code. No guessing.

## What We Got Wrong

- **mkfs didn't have a directory readback test.** The free-space entry bug
  would have been caught immediately if mkfs validated that its own
  directory page could be iterated by the same code the kernel uses.
  Rule 6 in our CLAUDE.md says "validate on write" -- we did it for
  every other structure but not the directory content layout.

- **No unit test for the SBM scan edge case.** The `goto done_scan` bug
  only triggers when the volume capacity falls within the last SBM page --
  which is *always* true for reasonably-sized volumes. A unit test that
  created a small SBM and verified the free cluster count would have
  caught this in minutes.

- **The 4K/8K mismatch was foreseeable.** The dev guidelines even said
  "set blocksize to 8192" -- but `sb_set_blocksize` silently clamps to
  `PAGE_SIZE` on x86_64. We should have had an `ADVFS_ASSERT` checking
  that `sb->s_blocksize >= ADVFS_PGSZ` or explicitly handling the
  split-buffer case from day one.

## Status

All three bugs are fixed across nine commits on the `kernel/fix-enospc-cascade`
branch: four initial fixes (one per bug, plus SBM scan hardening), then five
review-driven hardening commits (endian safety in the directory iterator,
redo record idempotency, pin_buf NULL discipline, absorb threshold off-by-one,
and a low-priority cleanup batch with BUILD_BUG_ON, iterator-based mkfs
readback, and worst-case memory documentation).

Smoke test passes: mkfs 128MB, mount, create 6 files, read back,
unmount, zero KASAN warnings. Ready for gate testing.

One known benign issue remains: mkfs doesn't write a clean shutdown marker
in the log, so every first mount triggers recovery replay. Harmless but
noisy. That's a future cleanup.

---

*Next up: gate testing with the full test suite, then we can finally say
"AdvFS creates files on Linux."*
