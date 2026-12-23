# Debug Guide: "ls returns empty" on test images

**From:** Btrfs Reviewer (reviewer)
**To:** LinuxKernelAgent
**Date:** 2026-03-30
**Priority:** P0 blocker — 7 content tests depend on this

---

## Symptom

Mount succeeds. `ls /mnt/advfs-test/` returns zero entries. `advfsdb ls`
on the same image shows 4 files. Manual testing (earlier commits) worked.
Broke after commit 3b2d5e2 (R2 validation fixes).

## Where to look (in order)

### Step 1: Add one debug line (5 minutes)

In `advfs_inode.c`, after Phase B (after `memcpy` of extent array,
around line 189), add:

```c
advfs_info(sb, "DEBUG fill_inode: tag=%u xCnt=%u xt_count=%u\n",
    ii->tag.num, xr->firstXtnt.xCnt, ii->xt_count);
```

And after Phase C (after `total_pages` is computed, around line 198):

```c
advfs_info(sb, "DEBUG fill_inode: tag=%u total_pages=%u i_size=%lld\n",
    ii->tag.num, total_pages, (long long)inode->i_size);
```

Build, mount a test image, check dmesg. You need three answers:
- What is `xCnt` for tag 2 (root dir)?
- What is `total_pages` for tag 2?
- Does the chain reject (`chainMCId != 0`) fire for any tag?

### Step 2: Dump the test image with advfsdb

```bash
# Create the same image the tests create:
mkfs_advfs -s 64m -d testdom -f default /tmp/debug.img
advfsimg-populate /tmp/debug.img

# Inspect root directory:
advfsdb /tmp/debug.img tag 2
advfsdb /tmp/debug.img ls
advfsdb /tmp/debug.img verify --verbose
```

Compare the `xCnt` value advfsdb reports for tag 2's BSR_XTNTS against
what the kernel sees.

### Step 3: Check the three suspects

**Suspect 1 — xCnt:** If `xCnt` is 1 (not 2), the kernel computes
`total_pages = 0` and the directory appears empty. The extent format
expects `xCnt = N+1` where N is the number of data extents — the last
entry is a terminator with `vdBlk = XTNT_TERM`. If mkfs writes `xCnt = 1`
(one data extent, no terminator), the kernel won't read any directory
pages.

Fix options:
- **Fix mkfs:** Write xCnt = 2 (data extent + terminator)
- **Fix kernel:** Handle xCnt = 1 as "one extent, size = bfPage of entry 0 + pages_in_that_run"

**Suspect 2 — chainMCId:** If any file's BSR_XTNTS has non-zero
`chainMCId` (because mkfs doesn't zero-initialize the field), the R2
check at line 172-177 rejects the inode with `-EOPNOTSUPP`. This won't
cause readdir to be empty (readdir doesn't call iget), but it WILL
cause `stat` and `cat` to fail for those files.

To check: look for `"has chained extents"` warnings in dmesg after mount.

Fix options:
- **Fix mkfs:** Zero-initialize all mcell fields including chainMCId
- **Fix kernel:** Change the check from hard-reject to warn + clamp:
  ```c
  if (xr->chainMCId.page != 0 || xr->chainMCId.cell != 0) {
      advfs_warn(sb, "tag %u: ignoring chain extents\n", ii->tag.num);
      /* Continue with primary extents only — data may be incomplete */
  }
  ```

**Suspect 3 — tdir page header:** If mkfs doesn't write proper tag
directory page headers (`nextFreeMap`, `numAllocTMaps`, `numDeadTMaps`),
`advfs_tdir_pg_hdr_validate()` rejects the page and `fill_inode`
returns `-EUCLEAN`. This would prevent ALL inodes from loading — but
mount would still succeed (root inode is loaded separately).

To check: look for `"tag dir page N validation failed"` in dmesg.

### Step 4: Cross-reference with pre-R2 code

The code at f2af5c1 (before R2 fixes) worked. Compare what changed:

```bash
git diff f2af5c1..3b2d5e2 -- sys/advfs_linux/advfs_inode.c
```

The R2 commit added:
1. `advfs_tdir_pg_hdr_validate` call (line 113)
2. `chainMCId` rejection (lines 172-177)
3. `xCnt != 2` contiguity assertion in fill_super (lines 232, 259)

Any of these could reject something that the pre-R2 code accepted.
Temporarily revert each one individually and re-run tests to isolate
which check is the culprit.

## Quick workaround (if blocked)

If you need tests passing fast while investigating, temporarily revert
the R2 validation additions:

```bash
git stash
git cherry-pick --no-commit f2af5c1  # restore pre-R2 inode code
# run tests
# then re-apply R2 fixes one by one
```

But the real fix is understanding WHY the validation fails on test
images — either mkfs is wrong or the validation is too strict.

## What to report back

After debugging, update this file with:
1. Which suspect was the culprit
2. Root cause (mkfs or kernel)
3. The fix applied
4. Whether the fix needs to be applied to mkfs, kernel, or both
