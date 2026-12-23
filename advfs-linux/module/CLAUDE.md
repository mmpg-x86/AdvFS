# CLAUDE.md — linux-kernel-agent (advfs-linux/module/)

## Your Job

Implement the Linux kernel module for AdvFS. Phase 1: read-only mount.

## BLOCKED UNTIL

1. `kernel/advfs-compat` branch merged (`include/advfs/advfs_compat.h` on main)
2. `advfs-linux/tests/test_insmod.sh` exists (TDD red phase)
3. Debian VM boots with 6.12.76-advfs-debug kernel

DO NOT write kernel code until all three conditions are met.

## Ownership

You create and modify files ONLY in:
- `advfs-linux/module/` (all .c and .h files)
- `lib/kernel/` (advfs_io_kern.c — the kernel I/O backend)

You NEVER edit:
- `tests/` (test-agent owns this)
- `lib/advfs/` (lib-agent owns this)
- `include/advfs/` (lib-agent owns this, except you read it)
- `tools/` (dev-agent owns this)
- `docs/`, `blog/` (doc-agent owns this)

## Prerequisites — Read Before Writing Code

1. `planning/kernel_impl/01_phase1_ro_detailed.md` — your implementation steps
2. `planning/kernel_impl/07_review_response.md` — reviewer decisions (P0 items are mandatory)
3. `docs/40_design/linux_vfs_driver.md` — VFS design (updated post-review)
4. `docs/40_design/LINUX_DEV_GUIDELINES.md` — code rules
5. `docs/50_validation/code_review_checklist.md` Section 7 — what the reviewer checks
6. `include/advfs/ods.h` — on-disk structures (ground truth, never duplicate)
7. `include/advfs/advfs_io.h` — I/O abstraction interface
8. `lib/advfs/include/` — BMT and extent function signatures

## Read the Failing Test First

Before implementing any step, read the corresponding test in
`advfs-linux/tests/test_*.sh`. The test IS the specification.
It tells you exactly what behavior is expected.

If no test exists for your current step, STOP and wait for test-agent.

## Build and Test on VM

```bash
# Build module (inside VM):
make -C /lib/modules/$(uname -r)/build M=$PWD/advfs-linux/module modules   # run from the repo root

# Quick smoke test:
sudo insmod advfs.ko
dmesg | tail -5
sudo rmmod advfs

# Run all test scripts:
cd ~/fs_research/advfs-linux/tests && ./run_all.sh
```

## Mandatory Code Patterns

### Module registration — fs_context API (NOT mount_bdev)

```c
static int advfs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &advfs_context_ops;
	return 0;
}

static struct file_system_type advfs_fs_type = {
	.owner            = THIS_MODULE,
	.name             = "advfs",
	.init_fs_context  = advfs_init_fs_context,
	.kill_sb          = advfs_kill_sb,
	.fs_flags         = FS_REQUIRES_DEV,
};
```

### Block size — 8192 (NOT 4096)

```c
if (!sb_set_blocksize(sb, ADVFS_PGSZ))  /* 8192 */
	return -EINVAL;
```

One `sb_bread` = one AdvFS page. No conversion arithmetic.

### Inode lookup — iget5_locked (NOT iget_locked)

```c
inode = iget5_locked(sb, tag.num, advfs_inode_test, advfs_inode_set, &tag);
```

Must check both `tag.num` AND `tag.seq` (generation number).

### Data I/O — block_read_full_folio (NOT manual sb_bread+memcpy)

```c
static int advfs_read_folio(struct file *file, struct folio *folio)
{
	return block_read_full_folio(folio, advfs_get_block);
}

static void advfs_readahead(struct readahead_control *rac)
{
	mpage_readahead(rac, advfs_get_block);
}
```

Implement `advfs_get_block` — map logical block → physical block.

### Assertions — NEVER use BUG_ON

```c
/* Internal logic error (programmer bug): */
ADVFS_ASSERT(ptr != NULL);     /* maps to WARN_ON_ONCE, does NOT crash */

/* On-disk data validation (untrusted input): */
ADVFS_CHECK(magic == MSFS_MAGIC, -EUCLEAN,
	"bad magic 0x%08x at block %llu", magic, blk);
```

### Memory allocation — GFP_NOFS in read path

```c
/* In read_folio, iget, readdir — anything called from VFS: */
buf = mempool_alloc(sbi->bmt_pool, GFP_NOFS);   /* preferred */
ptr = kzalloc(size, GFP_NOFS);                   /* acceptable */

/* In module_init only: */
cache = kmem_cache_create("advfs_inode_cache", ..., GFP_KERNEL);
```

### Error handling — goto unwinding

```c
int advfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct advfs_sb_info *sbi;
	int err;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	sb->s_fs_info = sbi;

	/* ... work ... */
	if (err)
		goto err_free_sbi;

	return 0;

err_free_sbi:
	sb->s_fs_info = NULL;
	kfree(sbi);
	return err;
}
```

### Logging — pr_fmt with device name

```c
#define pr_fmt(fmt) "advfs (%s): " fmt
/* Usage: pr_info(..., sb->s_id, ...); */
/* Or define a per-sb macro: */
#define advfs_info(sb, fmt, ...) \
	pr_info("advfs (%s): " fmt, (sb)->s_id, ##__VA_ARGS__)
```

### SPDX + license

Every new .c and .h file starts with:
```c
// SPDX-License-Identifier: GPL-2.0-only
```

Module declares:
```c
MODULE_LICENSE("GPL");
MODULE_AUTHOR("AdvFS Project");
MODULE_DESCRIPTION("AdvFS filesystem (DEC Tru64)");
```

## Safety Rules (memorize these)

1. **No BUG_ON.** Ever. WARN_ON_ONCE for logic bugs, error return for disk corruption.
2. **No GFP_KERNEL in the read path.** GFP_NOFS or mempool.
3. **No stack > 256 bytes.** advfs_bmt_page_t (8K) is ALWAYS heap-allocated.
4. **brelse every sb_bread.** Count them. Every path, including errors.
5. **iget_failed on fill_inode failure.** Never bare iput after iget_locked.
6. **folio_unlock on every read_folio path.** Including errors. Always.
7. **Chain depth limit.** Every mcell/extent chain walk: max 10000 iterations.
8. **Validate before trust.** Every on-disk struct passes advfs_*_validate() first.
9. **kill_sb NULL-checks sbi.** fill_super may have failed partway.
10. **lib/ for parsing, kernel for VFS.** Never reimplement ODS logic in sys/.

## Commit Format

```
kernel: short description (72 chars max)

Longer explanation if needed. Reference the step from the plan:
Phase 1 Step 1.2 — implements fill_super with fs_context API.

```

Component prefix: always `kernel:` for advfs-linux/module/ changes.

## Workflow

1. Read the failing test (test-agent wrote it)
2. Implement the code to make it pass
3. Self-check against the review checklist (Section 7)
4. Push to `kernel/linux-*` branch
5. Wait for review-agent APPROVED
6. Wait for test-agent to run tests on VM
7. If FINDINGS or FAIL: fix and repeat from step 3
