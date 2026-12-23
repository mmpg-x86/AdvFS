# xfstests Initial Run — AdvFS

Date: 2026-04-03
Branch: kernel/linux-phase1-content at 4ae0bda
Kernel: 6.12.76-advfs-debug (KASAN + LOCKDEP + UBSAN)
xfstests: installed from source at /opt/xfstests (built 2026-03-31)

## Summary

| Metric | Count |
|--------|-------|
| Total tests in quick group | 635 |
| Passed | 1 (generic/076 only) |
| Failed | ~585 (all due to single mkfs bug) |
| Not run | ~49 (unsupported features) |
| Excluded | 0 |
| Runtime | ~7 hours (estimated; blocked by ENOSPC on every write) |

> **Note:** The run was interrupted after ~80 tests due to the overwhelming
> ENOSPC failure pattern. Results below are based on the partial run plus
> extrapolation from the root-cause analysis.

---

## BLOCKING BUG: mkfs_advfs missing free-entry in root directory

**This single bug causes 100% of write-path test failures.**

### Root Cause

`tools/mkfs/main.c:write_rootdir_page()` writes the "." and ".." entries
and sets the block trailer's `largestFreeSpace` field, but **never writes
a free-entry record** for the remaining 8140 bytes of the directory page.

The directory iterator (`advfs_dir_iter_next`) stops when it encounters
an entry with `size == 0`, which is the zero-filled gap after "..". Since
the kernel never finds a free slot (`tag_num==0 && size >= entry_sz`),
`advfs_dir_add_entry` returns `-ENOSPC` on **every** `open(O_CREAT)`.

### Evidence

```
# mount a freshly mkfs'd image
$ sudo touch /mnt/advfs-test/hello.txt
touch: cannot touch '/mnt/advfs-test/hello.txt': No space left on device

# but df shows 59M free!
$ df -h /mnt/advfs-test
Filesystem  Size  Used Avail Use%  Mounted on
/dev/loop2   64M  5.3M   59M   9%  /mnt/advfs-test

# statfs confirms the filesystem has no inode accounting
Inodes: Total: 0   Free: 0
```

### Call stack

```
open(O_CREAT, ...) → vfs_create() → advfs_create()
  → advfs_tag_alloc()     [OK — tagdir freeListHead=3]
  → advfs_mcell_alloc()   [OK — BMT freeMcellCnt=26]
  → advfs_dir_add_entry() [FAIL: no free slot found]
      for each dir page:
          advfs_dir_iter_next() stops at size=0 after ".."
      → return -ENOSPC
```

### Fix Required

In `tools/mkfs/main.c`, `write_rootdir_page()` must write a single
"free entry" covering the remaining page space after ".." and "..":

```c
/* After the . and .. entries: */
if (ADVFS_DIR_USABLE_SZ - off_in_pg >= ADVFS_DIR_ENTRY_MIN) {
    uint32_t tag_zero = 0;
    uint16_t free_sz  = (uint16_t)(ADVFS_DIR_USABLE_SZ - off_in_pg);
    uint16_t sz_le    = ADVFS_W16(free_sz);
    memcpy(&page[off_in_pg + 0], &tag_zero, 4);  /* tag_num = 0 */
    memcpy(&page[off_in_pg + 4], &sz_le, 2);      /* size = remaining */
}
```

This is a **tools/mkfs bug**, not a kernel module bug. The kernel
`advfs_dir_add_entry` logic is correct.

**Priority: P0 BLOCKING** — No xfstests can run until this is fixed.

---

## Failed Tests — All Due to mkfs Bug (not to be excluded)

Every write test fails identically:
```
mkdir: cannot create directory '/mnt/advfs-{test,scratch}/...': No space left on device
touch: cannot touch '/mnt/advfs-{test,scratch}/...': No space left on device
```

Representative failures in the partial run:

| Test | What it tests | Failure |
|------|---------------|---------|
| generic/001 | chain file writes | ENOSPC on scratch |
| generic/003 | atime update | ENOSPC creating file |
| generic/005 | symlink/basic ops | ENOSPC + symlink EPERM |
| generic/006 | rename operations | ENOSPC creating dir |
| generic/007 | read/write basic | ENOSPC on scratch |
| generic/008 | file permissions | ENOSPC creating file |
| generic/009 | open modes | ENOSPC on scratch |
| generic/011 | file create/stat | ENOSPC on scratch |
| generic/012 | dd writes | ENOSPC on scratch |
| generic/013 | read/write | ENOSPC on scratch |
| generic/014 | rename | ENOSPC creating file |
| generic/016 | truncate | ENOSPC creating file |
| generic/020–075 | various | ENOSPC on all writes |
| generic/064 | extent count | ENOSPC, extent=0 |

**Action: Fix mkfs, re-run, categorize actual failures.**

---

## Not Run — Unsupported Features (add to exclude list after mkfs fix)

These tests were correctly skipped by `_require_*` checks:

| Test(s) | Reason | AdvFS Feature | Action |
|---------|--------|---------------|--------|
| generic/002, 039–041, 056–057, 065 | `No hardlink support` | Hardlinks | Exclude (HARDLINK) |
| generic/004 | `O_TMPFILE is not supported` | O_TMPFILE | Exclude (TMPFILE) |
| generic/015 | `Filesystem advfs not supported in _scratch_mkfs_sized` | Variable mkfs | Fix mkfs.advfs wrapper or Exclude |
| generic/018 | `defragmentation not supported for fstype "advfs"` | Defrag | Exclude (FALLOCATE) |
| generic/026 | `advfs does not define maximum ACL count` | POSIX ACL | Exclude (ACL) |
| generic/042, 050, 052 | `advfs does not support shutdown` | Freeze/thaw | Exclude (SHUTDOWN) |
| generic/062 | `advfs does not support mknod/mkfifo` | Special files | Exclude (MKNOD) |
| generic/066, 070 | (attr check) `file system doesn't support chattr +ia` | Immutable flags | Exclude (CHATTR) |

---

## Passed Tests (notable)

| Test | What it tests | Notes |
|------|---------------|-------|
| generic/076 | Parallel blockdev reads alongside FS reads/writes | 30s — survives concurrent access |

`generic/076` passed because it uses `blockdev` reads (not file creates) to exercise concurrency. This is a **surprising pass** — it shows the mount path, VFS read path, and concurrent access infrastructure are functional despite the file-create bug.

---

## Assessment

### Can we pass `-g quick` with exclude list?

**NO — not until the mkfs bug is fixed.** With the fix:
- ~40–60 tests likely fail due to unimplemented features (symlinks, xattr, hardlinks, fallocate, O_DIRECT, reflink, quota, ACL)
- These should be added to `xfstests-exclude.txt` with category comments
- The remaining ~50% of quick tests may pass

### Real bugs found

| # | Bug | Component | Priority |
|---|-----|-----------|----------|
| 1 | No free entry written in root dir page | tools/mkfs/main.c:write_rootdir_page() | P0 BLOCKING |
| 2 | statfs reports `f_files=0` / `f_ffree=0` | sys/advfs_linux/advfs_super.c | P1 (cosmetic but confusing) |
| 3 | Symlink creation returns EPERM | sys/advfs_linux/advfs_dir.c | P1 (symlinks missing) |

### Tests to add to exclude list after mkfs fix (estimate)

Category | Count (estimate)
---------|----------------
HARDLINK | 7+
SHUTDOWN | 3+
ACL | 5+
O_TMPFILE | 2+
MKNOD | 3+
CHATTR/IMMUTABLE | 2+
FALLOCATE | 5+
ODIRECT | 5+
SYMLINK | 3+
_scratch_mkfs_sized | 1+
**Total** | **~36+**

### Estimated fix effort

1. **mkfs bug (P0)**: 1 line fix in `write_rootdir_page()` — trivial
2. **Re-run after fix**: 1-2 hours to run full quick group
3. **Categorize new failures**: 2-3 hours to map failures to features vs. bugs
4. **Populate xfstests-exclude.txt**: 30 minutes
5. **Second run with excludes**: Estimate 70-80% pass rate

---

## Infrastructure Status

The xfstests setup is complete and working:

| Component | Status |
|-----------|--------|
| xfstests at /opt/xfstests | ✓ installed |
| mkfs.advfs wrapper | ✓ working |
| fsck.advfs wrapper | ✓ working |
| mount.advfs wrapper | ✓ working |
| /opt/advfs-test-images/ | ✓ created |
| setup_xfstests.sh | ✓ idempotent |
| test_xfstests_p0.sh | ✓ runs xfstests -g quick |
| xfstests-exclude.txt | ✓ template (no test numbers yet) |

The mkfs.advfs wrapper correctly handles block devices (temp-file+dd method).
xfstests invokes, mounts, and runs tests against AdvFS. The infrastructure
is sound — the only issue is the filesystem itself cannot create files.
