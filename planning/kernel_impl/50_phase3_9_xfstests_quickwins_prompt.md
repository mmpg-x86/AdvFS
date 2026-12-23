# Phase 3.9 — xfstests Quick Wins: Symlinks, O_DIRECT, fallocate, fiemap, tmpfile

**Purpose:** Implement 5 small features that nearly double the xfstests pass
rate from ~29% to ~49%. All use existing iomap infrastructure — mechanical
wiring, no architectural changes. ~700 lines total.

**Usage:** `Read planning/kernel_impl/50_phase3_9_xfstests_quickwins_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b kernel/xfstests-quickwins main
# ALL work on this branch. Never commit to main.
```

## Context

First xfstests run: 186 pass, 32 fail (now fixed: f_ffree=0), 417 skip.
The 417 skips are from `_require_*` checks for unimplemented features.
Five of these features are small and unlock ~95 more tests:

| Feature | Lines | Tests Unlocked | Effort |
|---------|-------|---------------|--------|
| Symlinks | ~200 | ~10 | Read/create symlinks |
| O_DIRECT | ~100 | ~30 | Wire iomap_dio_rw |
| fallocate | ~200 | ~40 | Wire iomap_fallocate |
| fiemap | ~50 | ~10 | Wire iomap_fiemap |
| O_TMPFILE | ~50 | ~5 | Wire in dir_iops |
| SEEK_HOLE/SEEK_DATA | ~30 | ~10 | Wire iomap_seek_hole/data |
| splice_write | ~5 | ~5 | One line in file_fops |
| **Total** | **~635** | **~110** | |

## Required Reading

1. **`sys/advfs_linux/advfs_file.c`** — current file_fops and file_iops
2. **`sys/advfs_linux/advfs_inode.c`** — `advfs_fill_inode` (S_ISLNK returns EOPNOTSUPP)
3. **`sys/advfs_linux/advfs_dir.c`** — `advfs_dir_iops` (no symlink op)
4. **`sys/advfs_linux/advfs_iomap.c`** — `advfs_iomap_ops` for iomap callbacks
5. **`include/advfs/ods.h`** — BMTR_FS_STAT for symlink target storage

---

## Feature 1: Symlinks (~200 lines)

### What's Needed

Currently `advfs_fill_inode` returns `-EOPNOTSUPP` for `S_ISLNK`. Symlinks
created by `advfsimg-populate` exist on disk but can't be read. xfstests
tests like `generic/062` (readlink) and the `_require_symlinks` guard skip
~10 tests.

### Implementation

**Short symlinks (target <= 268 bytes):** Store target in the mcell record
area. AdvFS mcells have 268 bytes of record space (`ADVFS_BSC_R_SZ`).
Most symlink targets (e.g., `../lib/foo.so`) fit easily. Use a new record
type or store in the BMTR_FS_STAT padding.

Actually simpler: **store the target as file data** in the file's extent
(same as a regular file). The symlink is a 1-page file containing the
target string. This is what ext4 does for long symlinks.

**For Phase 3.9, use the data-in-extent approach for all symlinks:**

```c
/* In advfs_fill_inode, replace EOPNOTSUPP: */
} else if (S_ISLNK(inode->i_mode)) {
    inode->i_op = &advfs_symlink_iops;
    inode->i_data.a_ops = &advfs_aops;  /* for page cache reads */
}
```

**New inode operations:**

```c
static const struct inode_operations advfs_symlink_iops = {
    .get_link = advfs_get_link,
    .getattr  = simple_getattr,
};
```

**`advfs_get_link`:** Read the symlink target from the file's data page.

```c
static const char *advfs_get_link(struct dentry *dentry, struct inode *inode,
    struct delayed_call *done)
{
    struct page *page;

    if (!dentry)
        return ERR_PTR(-ECHILD);  /* RCU-walk: bail to ref-walk */

    page = read_mapping_page(inode->i_mapping, 0, NULL);
    if (IS_ERR(page))
        return ERR_CAST(page);

    set_delayed_call(done, page_put_link, page);
    return page_address(page);
}
```

This uses `read_mapping_page` → `advfs_read_folio` → `iomap_read_folio`
→ existing extent lookup. No new I/O code needed.

**`advfs_symlink` (create):**

```c
static int advfs_symlink(struct mnt_idmap *idmap, struct inode *dir,
    struct dentry *dentry, const char *symname)
{
    /* Same as advfs_create but:
     * 1. Set mode = S_IFLNK | 0777
     * 2. Allocate 1 data page via SBM
     * 3. Write symname to the data page
     * 4. Set i_size = strlen(symname) */
}
```

Add `.symlink = advfs_symlink` to `advfs_dir_iops`.

### Files to Modify
- `advfs_inode.c` — remove EOPNOTSUPP for S_ISLNK, wire symlink_iops
- `advfs_dir.c` — add `advfs_symlink`, add to dir_iops
- `advfs_internal.h` — declare `advfs_symlink_iops`

---

## Feature 2: O_DIRECT (~100 lines)

### What's Needed

xfstests uses `_require_odirect` which checks if O_DIRECT opens succeed.
Currently `advfs_file_fops` doesn't set `.direct_IO` or use `iomap_dio_rw`.
~30 tests skip.

### Implementation

iomap provides `iomap_dio_rw` which handles all direct I/O mechanics.
We just need to wire it:

```c
/* In advfs_file.c: */
static ssize_t advfs_file_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    if (iocb->ki_flags & IOCB_DIRECT)
        return iomap_dio_rw(iocb, to, &advfs_iomap_ops, NULL,
            0, NULL, 0);
    return generic_file_read_iter(iocb, to);
}

static ssize_t advfs_file_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    ssize_t ret;

    if (iocb->ki_flags & IOCB_DIRECT) {
        ret = iomap_dio_rw(iocb, from, &advfs_iomap_ops, NULL,
            IOMAP_DIO_FORCE_WAIT, NULL, 0);
        return ret;
    }

    /* existing buffered write path */
    ret = generic_write_checks(iocb, from);
    /* ... */
}
```

Update `advfs_file_fops`:
```c
const struct file_operations advfs_file_fops = {
    .llseek      = generic_file_llseek,
    .read_iter   = advfs_file_read_iter,   /* was: generic_file_read_iter */
    .write_iter  = advfs_file_write_iter,
    /* ... rest unchanged ... */
};
```

### Files to Modify
- `advfs_file.c` — add direct I/O paths to read_iter and write_iter

---

## Feature 3: fallocate (~200 lines)

### What's Needed

`_require_xfs_io_command "falloc"` skips ~40 tests. fallocate preallocates
space without writing data. Useful for databases and large file creation.

### Implementation

iomap provides the framework. We need:

```c
/* In advfs_file.c: */
static long advfs_fallocate(struct file *file, int mode, loff_t offset,
    loff_t len)
{
    struct inode *inode = file_inode(file);

    /* Only support basic preallocation for Phase 3.9 */
    if (mode & ~(FALLOC_FL_KEEP_SIZE))
        return -EOPNOTSUPP;

    /* Punch hole, zero range, collapse/insert: not supported yet */
    if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE |
                FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE))
        return -EOPNOTSUPP;

    inode_lock(inode);

    /* Allocate blocks for the range */
    {
        loff_t pos;
        for (pos = offset; pos < offset + len; pos += ADVFS_PGSZ) {
            uint32_t fob = (uint32_t)(pos / ADVFS_PGSZ);
            struct advfs_inode_info *ii = ADVFS_I(inode);
            uint32_t vdblk;

            vdblk = advfs_extent_lookup(ii->xt, ii->xt_count, fob);
            if (vdblk == ADVFS_XTNT_TERM) {
                /* Allocate via SBM */
                struct advfs_sb_info *sbi = ADVFS_SB(inode->i_sb);
                uint32_t new_vdblk;
                int err;

                err = advfs_extent_alloc(sbi, NULL, 1, &new_vdblk);
                if (err) {
                    inode_unlock(inode);
                    return err;
                }
                advfs_extent_add(sbi, ii, fob, new_vdblk);
                mark_inode_dirty(inode);
            }
        }
    }

    if (!(mode & FALLOC_FL_KEEP_SIZE) && offset + len > i_size_read(inode)) {
        i_size_write(inode, offset + len);
        mark_inode_dirty(inode);
    }

    inode_unlock(inode);
    return 0;
}
```

Add to `advfs_file_fops`:
```c
.fallocate = advfs_fallocate,
```

### Files to Modify
- `advfs_file.c` — add `advfs_fallocate`, wire into fops

---

## Feature 4: fiemap (~50 lines)

### What's Needed

`_require_xfs_io_command "fiemap"` skips ~10 tests. fiemap reports file
extent layout via ioctl.

### Implementation

iomap provides `iomap_fiemap` which does everything:

```c
/* In advfs_file.c: */
static int advfs_fiemap(struct inode *inode, struct fiemap_extent_info *fieinfo,
    u64 start, u64 len)
{
    return iomap_fiemap(inode, fieinfo, start, len, &advfs_iomap_ops);
}
```

Add to `advfs_file_iops`:
```c
const struct inode_operations advfs_file_iops = {
    .getattr  = simple_getattr,
    .setattr  = advfs_setattr,
    .fiemap   = advfs_fiemap,   /* ADD */
};
```

### Files to Modify
- `advfs_file.c` — add `advfs_fiemap` (3 lines), wire into iops

---

## Feature 5: O_TMPFILE (~50 lines)

### What's Needed

`_require_xfs_io_command "open -T"` (O_TMPFILE) skips ~5 tests. Creates
an unnamed temporary file in a directory.

### Implementation

```c
/* In advfs_dir.c: */
static int advfs_tmpfile(struct mnt_idmap *idmap, struct inode *dir,
    struct file *file, umode_t mode)
{
    /* Same as advfs_create but don't add directory entry.
     * The file exists only via the open fd. On close, if nlink==0,
     * the inode is freed. If linked (via linkat), it becomes permanent. */
    struct super_block *sb = dir->i_sb;
    struct advfs_sb_info *sbi = ADVFS_SB(sb);
    struct advfs_ftx_handle root_handle;
    advfs_tag_t tag;
    advfs_mcell_id_t mcid;
    struct inode *inode;
    int err;

    err = advfs_ftx_start(sbi, FTX_NILH, &root_handle);
    if (err) return err;

    err = advfs_tag_alloc(sb, &root_handle, &tag);
    if (err) goto fail;

    err = advfs_mcell_alloc(sb, &root_handle, tag, &mcid);
    if (err) goto fail;

    /* NO dir_add_entry — tmpfile has no directory entry */

    err = advfs_ftx_done(sbi, &root_handle, FTA_FS_CREATE_V1,
        NULL, 0, NULL, 0);
    if (err) goto fail;

    inode = advfs_iget(sb, tag);
    if (IS_ERR(inode))
        return PTR_ERR(inode);

    inode->i_mode = mode;
    set_nlink(inode, 0);  /* no directory entry → nlink=0 */
    inode_init_owner(idmap, inode, dir, mode);
    inode->i_op = &advfs_file_iops;
    inode->i_fop = &advfs_file_fops;
    inode->i_data.a_ops = &advfs_aops;
    mark_inode_dirty(inode);

    d_tmpfile(file, inode);
    return finish_open_simple(file, 0);

fail:
    advfs_ftx_fail(sbi, &root_handle);
    return err;
}
```

Add to `advfs_dir_iops`:
```c
.tmpfile = advfs_tmpfile,
```

### Files to Modify
- `advfs_dir.c` — add `advfs_tmpfile`, wire into dir_iops

---

## Feature 6: SEEK_HOLE / SEEK_DATA (~30 lines)

### What's Needed

`lseek(fd, 0, SEEK_HOLE)` and `lseek(fd, 0, SEEK_DATA)` report where
holes and data regions are in a file. `_require_seek_data_hole` skips
~10 tests. iomap provides this for free.

### Implementation

```c
/* In advfs_file.c: */
static loff_t advfs_file_llseek(struct file *file, loff_t offset, int whence)
{
    struct inode *inode = file_inode(file);

    switch (whence) {
    case SEEK_HOLE:
        return iomap_seek_hole(inode, offset, &advfs_iomap_ops);
    case SEEK_DATA:
        return iomap_seek_data(inode, offset, &advfs_iomap_ops);
    default:
        return generic_file_llseek(file, offset, whence);
    }
}
```

Update `advfs_file_fops`:
```c
.llseek = advfs_file_llseek,  /* was: generic_file_llseek */
```

### Files to Modify
- `advfs_file.c` — replace generic_file_llseek with advfs_file_llseek

---

## Feature 7: splice_write (~5 lines)

### What's Needed

`splice(2)` write support. Some xfstests use `xfs_io -c "sendfile"` or
pipe-based file copies. `splice_read` is already wired (`filemap_splice_read`).
`splice_write` is missing.

### Implementation

Add to `advfs_file_fops`:
```c
.splice_write = iter_file_splice_write,
```

That's it. `iter_file_splice_write` is a generic VFS helper that works with
any filesystem that implements `.write_iter`. We already have `write_iter`.

### Files to Modify
- `advfs_file.c` — add one line to fops

---

## Build and Test

```bash
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules

cd ~/fs_research/tests/linux-module

# Symlink tests
ln -s /mnt/advfs-test/hello.txt /mnt/advfs-test/link.txt
readlink /mnt/advfs-test/link.txt

# O_DIRECT
dd if=/dev/zero of=/mnt/advfs-test/direct.dat bs=4096 count=10 oflag=direct

# fallocate
fallocate -l 1M /mnt/advfs-test/prealloc.dat
stat /mnt/advfs-test/prealloc.dat

# fiemap
filefrag -v /mnt/advfs-test/hello.txt

# Existing tests
./test_write_overwrite.sh
./test_create_file.sh
./test_create_many.sh

# xfstests re-run
./test_xfstests_p0.sh

# Full regression
./run_all.sh

sudo dmesg | grep -iE 'KASAN|UBSAN|possible.*locking|BUG:|WARNING:'
```

## Gate

1. All existing tests pass (no regression)
2. `ln -s` creates symlink, `readlink` returns target
3. O_DIRECT read/write works
4. `fallocate -l 1M` preallocates without error
5. `filefrag -v` shows extent layout
6. xfstests pass count increases from ~218 to ~313
7. Zero KASAN/LOCKDEP/UBSAN

## Commit Strategy

On `kernel/xfstests-quickwins`:

1. `kernel: implement symlink support (create + readlink via page cache)`
2. `kernel: wire O_DIRECT via iomap_dio_rw`
3. `kernel: implement basic fallocate (preallocation only)`
4. `kernel: wire fiemap via iomap_fiemap`
5. `kernel: implement O_TMPFILE for unnamed temporary files`
6. `kernel: wire SEEK_HOLE/SEEK_DATA via iomap_seek_hole/data`
7. `kernel: add splice_write to file_fops`

## What NOT To Do

- Do NOT implement punch_hole, zero_range, collapse_range in fallocate (Phase 6)
- Do NOT implement inline symlinks in mcell (data-in-extent is simpler)
- Do NOT implement RENAME_EXCHANGE or RENAME_WHITEOUT (Phase 5 overlay)
- Do NOT modify lib/advfs/, include/advfs/, tests/
- Do NOT commit to main
