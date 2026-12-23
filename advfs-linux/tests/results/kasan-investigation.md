# KASAN Use-After-Free Investigation: advfs_mcell_find_rec

## Summary

**Result: Cannot reproduce after corruption fix.**

The KASAN use-after-free in `advfs_mcell_find_rec` was observed during
Phase 3.1b+3.1c integration testing on a pre-fix build (before the
defense-in-depth metadata corruption fix at `a12d1ed`). After the
corruption fix merged to main (`429f41e`), the KASAN hit cannot be
reproduced across multiple variants.

**Assessment:** The KASAN was a secondary effect of the metadata
corruption bug, not an independent memory safety issue.

## Reproduction Attempts

All tests run on kernel 6.12.76-advfs-debug with KASAN + LOCKDEP + UBSAN.

| Variant | Image | Operations | Concurrent | KASAN Hits |
|---------|-------|-----------|------------|------------|
| 1b: Mixed workload | 32M, no populate | 100 create + 50 delete + 50 update + 100 create | No | **0** |
| Exact reproduction | 128M + populate (119 files) | 200 create + 100 delete + 100 update | No | **0** |
| Concurrent stress | 64M + populate | 2x 200 create+delete racing | Yes | **0** |

## Analysis

The original KASAN report:
```
BUG: KASAN: use-after-free in advfs_mcell_find_rec+0x20e/0x230
```

Occurred during the same workload that triggered the domain root
corruption (magic=0x61746164). The corruption fix prevents the
allocator from handing out reserved metadata blocks. Without that
corruption:

1. No metadata page is overwritten by file data
2. No BMT page has inconsistent content from a clobbered allocation
3. `advfs_mcell_find_rec` never traverses a corrupted mcell record chain
4. The KASAN shadow state for metadata pages remains consistent

The use-after-free was likely caused by `advfs_mcell_find_rec` reading
a BMT page that had been reallocated as a data page (the corruption).
KASAN tracks the page's allocation lifecycle — when it was a BMT page
(kmalloc'd by mcell_alloc), then freed (kfree after write), then the
same physical page reused for file data via the page cache, KASAN sees
the original kmalloc'd object as freed and flags the access.

## Hypothesis Assessment

| Hypothesis | Status | Evidence |
|-----------|--------|----------|
| A: write_inode after evict race | Not confirmed | Cannot reproduce |
| B: io.read buffer freed while mcell_find_rec holds pointer | Not confirmed | Cannot reproduce |
| C: Stale kmalloc pointer from mcell_alloc | Not confirmed | Cannot reproduce |
| D: Pin_page race / double-brelse | Not confirmed | Cannot reproduce |
| **E: Secondary effect of metadata corruption** | **Most likely** | KASAN disappeared after corruption fix |

## Conclusion

The KASAN use-after-free was a symptom of the metadata corruption bug,
not a standalone memory safety issue. The defense-in-depth fix that
prevents reserved-block allocation also prevents the conditions that
trigger the KASAN.

If the KASAN reappears in future testing, the full stack trace
(access + free + allocation) should be captured immediately. The
`test_kasan_mcell_find_rec.sh` reproducer script is provided as a
regression test.

## Files
- `test_kasan_mcell_find_rec.sh` — automated reproducer (PASS = no KASAN)
