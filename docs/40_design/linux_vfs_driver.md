# AdvFS Linux VFS Driver Design

*This document covers the kernel module design for a Linux port of AdvFS.
It is distinct from the NetBSD port described in `docs/30_netbsd_port/port_design.md`.*

Source references:
- [`include/advfs/ods.h`](../../include/advfs/ods.h) — on-disk structs and constants
- [`include/advfs/advfs_io.h`](../../include/advfs/advfs_io.h) — I/O abstraction
- [`lib/advfs/include/advfs_bmt.h`](../../lib/advfs/include/advfs_bmt.h) — BMT walker
- [`lib/advfs/include/advfs_extents.h`](../../lib/advfs/include/advfs_extents.h) — extent resolver

---

## §1 Overview

AdvFS stores files as *bitfiles* identified by an `advfs_tag_t` (an 8-byte
`{num, seq}` pair).  Metadata lives in the Bitfile Metadata Table (BMT), a
set of 8192-byte pages each holding 28 mcells.  Each mcell carries typed
records: extent maps (`ADVFS_BSR_XTNTS = 1`), file attributes
(`ADVFS_BSR_ATTR = 2`), volume attributes (`ADVFS_BSR_VD_ATTR = 3`), and
others.  Tag-to-mcell mapping is stored in the tag directory bitfile.

The Linux kernel module's job is narrow: translate Linux VFS calls into
AdvFS BMT lookups using `lib/advfs`, then return data via Linux's own inode
cache, page cache, and dentry cache.

---

## §2 Design Philosophy — Use Linux, Don't Fight It

AdvFS originally ran on Tru64 which had its own VFS layer, inode cache,
buffer cache, and name cache.  We do not port those layers.  Linux already
has all of them.  Our job is to plug into Linux's existing infrastructure,
not replace it.

**What Linux provides — we use it directly:**

```
Facility            Linux mechanism          Our role
──────────────────────────────────────────────────────────────────
Inode cache         iget_locked()            Fill struct inode fields.
                    unlock_new_inode()       Linux caches, evicts, hashes.
                    iget5_locked()           We never write a hash table.

Page cache          read_folio op            Provide one read_folio().
                    address_space_ops        Linux handles caching, reclaim,
                                             readahead. We do not buffer.

Buffer cache        sb_bread() / brelse()    One call per block read.
                                             Linux caches buffer_heads.
                                             We never hold bh after memcpy.

Dentry cache        d_add() / d_make_root()  Return inodes from lookup.
                    d_splice_alias()         Linux caches names. We do not
                                             write a name cache.

Block device        single struct bdev       sb_bread(sb, blk).
                    presented by LVM/dm      We never call submit_bio directly
                                             in Phase 1.
```

**What we own — only what Linux cannot provide:**

```
AdvFS on-disk format parsing    — lib/advfs (BMT walker, extent resolver)
Tag → inode translation         — tagdir lookup
AdvFS-specific inode fields     — struct advfs_inode_info (embedded in inode)
Kernel IO backend               — advfs_io_kern.c (thin sb_bread wrapper)
```

**The volume manager seam — designed in, not implemented:**

Phase 1 uses LVM/dm.  Linux presents a single block device.  AdvFS vdIndex
is hardcoded to 1.  The domain layer does not exist.

Phase 2 (after the talk) can add native AdvFS domain management without
touching `lib/advfs` or the VFS glue.  The seam is `advfs_io_ops_t` — in
Phase 1 it wraps `sb_bread` on one bdev.  In Phase 2 it wraps a volume
manager that resolves `(vdIndex, blk)` to the correct bdev:

```
Phase 1:
  advfs_io_ops_t.read(ctx, off) → sb_bread(sb, off / PAGE_SIZE)
  ctx = { struct super_block *sb }
  Single bdev.  vdIndex ignored.

Phase 2 (optional):
  advfs_io_ops_t.read(ctx, off) → advfs_vol_read(ctx, vdIndex, off)
  ctx = { struct advfs_domain *dom }
  dom->volumes[vdIndex] → struct bdev
  Full AdvFS domain model.  LVM/dm no longer required.
```

`lib/advfs` never changes between phases.  Only the IO context changes.
The `advfs_io_ops_t` abstraction was designed for exactly this transition.

**The `ADVFS_KERNEL` compile-time seam:**

`lib/advfs` must compile in both userspace and kernel.  One define controls
the difference:

```c
#ifdef ADVFS_KERNEL
  #include <linux/types.h>
  #include <linux/kernel.h>
  #define ADVFS_ASSERT(x) BUG_ON(!(x))
#else
  #include <stdint.h>
  #include <assert.h>
  #define ADVFS_ASSERT(x) assert(x)
#endif
```

No malloc.  No stdio.  No POSIX.  `lib/advfs` already follows these rules.
The `ADVFS_KERNEL` define is the only addition needed.

---

## §3 Module Structure

```
sys/advfs_linux/
├── advfs_super.c       — fill_super, kill_sb, struct file_system_type
├── advfs_inode.c       — iget_locked, advfs_fill_inode, advfs_evict_inode
├── advfs_dir.c         — iterate_shared (readdir), lookup
├── advfs_file.c        — generic_file_read_iter, struct file_operations
├── advfs_aops.c        — read_folio, address_space_operations
├── advfs_io_kern.c     — advfs_io_ops_t backend wrapping sb_bread()
├── advfs_inode_info.h  — struct advfs_inode_info (embedded in struct inode)
└── Makefile            — obj-m, ccflags (ADVFS_KERNEL, -I paths)
```

`lib/advfs/` is compiled into the module directly (not a separate .ko).
The Makefile adds `lib/advfs/advfs_bmt.c` and `lib/advfs/advfs_extents.c`
to the `advfs-y` object list alongside the `sys/advfs_linux/` sources.

---

## §4 Superblock Operations and Mount

### 4.1 Registration

```c
static struct file_system_type advfs_fs_type = {
    .owner      = THIS_MODULE,
    .name       = "advfs",
    .mount      = advfs_mount,
    .kill_sb    = kill_block_super,
    .fs_flags   = FS_REQUIRES_DEV,
};

static int __init advfs_init(void) {
    advfs_inode_cachep = kmem_cache_create("advfs_inode_cache",
        sizeof(struct advfs_inode_info), 0,
        SLAB_RECLAIM_ACCOUNT | SLAB_MEM_SPREAD | SLAB_ACCOUNT,
        advfs_init_inode_once);
    return register_filesystem(&advfs_fs_type);
}
module_init(advfs_init);

static void __exit advfs_exit(void) {
    unregister_filesystem(&advfs_fs_type);
    kmem_cache_destroy(advfs_inode_cachep);
}
module_exit(advfs_exit);
```

### 4.2 fill_super

Linux calls `fill_super` after opening the block device.  It must:

1. Set `s_blocksize` to 4096 (= `PAGE_SIZE`; cannot exceed `PAGE_SIZE`).
   Each AdvFS page (8192 bytes, `ADVFS_PGSZ`) spans **two** Linux blocks at
   this block size.  The `advfs_io_kern.c` backend handles the split.
2. Read the fake superblock at block 16 (`MSFS_FAKE_SB_BLK`), confirm
   `MSFS_MAGIC` (0x11081953) at byte 1372 (`MSFS_MAGIC_OFFSET`).
3. Read the RBMT page at block 32 (`MSFS_RESERVED_BLKS`), validate ODS
   version ≤ 4 (`BFD_ODS_LAST_VERSION`).
4. Initialise `advfs_io_ops_t` with the `sb_bread` backend
   (`advfs_io_kern_init(&sbi->io, sb)`).
5. Look up the root tag using the tag directory mcell from the domain
   attributes record (`ADVFS_BSR_DMN_ATTR = 4` in RBMT cell 0).
6. Call `advfs_iget(sb, root_tag)` to instantiate the root inode.
7. Call `d_make_root(root_inode)` and assign to `sb->s_root`.

```c
static int advfs_fill_super(struct super_block *sb, void *data, int silent)
{
    struct advfs_sb_info *sbi;
    struct buffer_head   *bh;
    uint32_t              magic;
    int                   err;

    if (!sb_set_blocksize(sb, PAGE_SIZE))
        return -EINVAL;

    sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
    if (!sbi)
        return -ENOMEM;
    sb->s_fs_info = sbi;

    advfs_io_kern_init(&sbi->io, sb);   /* fill advfs_io_ops_t */

    /* Verify magic at fake superblock (block 16, byte 1372) */
    bh = sb_bread(sb, MSFS_FAKE_SB_BLK * 2);   /* ×2: 4K blocks */
    if (!bh) { err = -EIO; goto err_free; }
    memcpy(&magic, bh->b_data + MSFS_MAGIC_OFFSET, sizeof(magic));
    brelse(bh);
    if (le32_to_cpu(magic) != MSFS_MAGIC) {
        if (!silent)
            pr_err("advfs: bad magic 0x%08x\n", le32_to_cpu(magic));
        err = -EINVAL;
        goto err_free;
    }
    /* ... read RBMT, locate root tag, call advfs_iget ... */
}
```

Note: `MSFS_FAKE_SB_BLK = 16` in AdvFS units.  With `s_blocksize = 4096`
and `ADVFS_PGSZ = 8192`, the Linux block number is `16 * 2 = 32`.

---

## §5 Inode Lifecycle

### 5.1 advfs_inode_info — embedded in struct inode

AdvFS-specific per-inode data is embedded in `struct inode` via the standard
`container_of` pattern.  Linux allocates the combined struct via the inode
slab cache.

```c
/* sys/advfs_linux/advfs_inode_info.h */
struct advfs_inode_info {
    advfs_tag_t       tag;          /* 8 bytes: {num, seq} — inode identity */
    advfs_mcell_id_t  prim_mcell;   /* 4 bytes: primary mcell {page, cell} */
    uint32_t          bmt_blk;      /* AdvFS block number of BMT first page */
    struct inode      vfs_inode;    /* must be last — variable-size end */
};

static inline struct advfs_inode_info *ADVFS_I(struct inode *inode)
{
    return container_of(inode, struct advfs_inode_info, vfs_inode);
}
```

The inode slab `alloc_inode` callback returns `&info->vfs_inode`.

### 5.2 advfs_iget — tag → inode

```c
struct inode *advfs_iget(struct super_block *sb, advfs_tag_t tag)
{
    struct inode          *inode;
    struct advfs_inode_info *info;
    unsigned long          ino;

    ino = tag.num;   /* inode number = tag sequence number */
    inode = iget_locked(sb, ino);
    if (!inode)
        return ERR_PTR(-ENOMEM);
    if (!(inode->i_state & I_NEW))
        return inode;   /* cached — return immediately */

    /* I_NEW: we must fill the inode before unlock_new_inode() */
    info = ADVFS_I(inode);
    info->tag = tag;

    if (advfs_fill_inode(inode) != 0) {
        iget_failed(inode);          /* releases lock, drops inode */
        return ERR_PTR(-EIO);
    }

    unlock_new_inode(inode);
    return inode;
}
```

`advfs_fill_inode` calls `advfs_extent_resolve()` and `advfs_bmt_walk_chain()`
from `lib/advfs` to read the file's primary mcell and populate
`i_size`, `i_mode`, `i_uid`, `i_gid`, `i_atime`, `i_mtime`, `i_ctime`,
`i_nlink`, `i_blocks`, and the appropriate `i_op` / `i_fop` / `i_mapping->a_ops`
pointers.

Page buffers for `advfs_bmt_walk_chain` and `advfs_extent_resolve` are
declared on the stack in `advfs_fill_inode`.  They are 8192 bytes each
(`advfs_bmt_page_t`).  TODO: in the kernel module these must be heap-allocated
via `kmalloc(sizeof(advfs_bmt_page_t), GFP_KERNEL)` — stack allocation of
8192 bytes exceeds the 256-byte kernel stack budget for `lib/` callers.

### 5.3 evict_inode

```c
static void advfs_evict_inode(struct inode *inode)
{
    truncate_inode_pages_final(&inode->i_data);
    clear_inode(inode);
    /* Phase 1: read-only, nothing to write back */
}
```

---

## §6 Directory Operations

### 6.1 lookup

```c
static struct dentry *advfs_lookup(struct inode *dir,
    struct dentry *dentry, unsigned int flags)
{
    advfs_tag_t       tag;
    struct inode     *inode = NULL;
    int               err;

    err = advfs_dir_lookup(dir, dentry->d_name.name,
                           dentry->d_name.len, &tag);
    if (err == -ENOENT)
        return d_splice_alias(NULL, dentry);   /* negative dentry */
    if (err)
        return ERR_PTR(err);

    inode = advfs_iget(dir->i_sb, tag);
    if (IS_ERR(inode))
        return ERR_CAST(inode);

    return d_splice_alias(inode, dentry);
}
```

`advfs_dir_lookup` reads the AdvFS directory bitfile using
`advfs_extent_resolve()` to find its pages, then scans directory entries
(format: `fs_dir.h` from the reference source) for a name match.
We return inodes — Linux caches dentries.  We never maintain a name cache.

### 6.2 iterate_shared (readdir)

```c
static int advfs_readdir(struct file *file, struct dir_context *ctx)
{
    /* Walk directory extent map, read each page, emit dir_emit() calls. */
    /* Linux handles caching of results via getdents(2) infrastructure.  */
}
```

Both operations allocate their `advfs_bmt_page_t` scratch buffers on the
heap (see §5.2 TODO note) before calling `advfs_bmt_walk_chain`.

---

## §7 Address Space Operations

### 7.1 Block size mismatch

`ADVFS_PGSZ = 8192` but Linux `PAGE_SIZE = 4096` on x86_64.  The
`address_space_operations.read_folio` callback receives one `PAGE_SIZE`-sized
folio.  The mapping from Linux page index to AdvFS FOB (file-offset-block):

```
fob = (page->index * PAGE_SIZE) / ADVFS_PGSZ
    = page->index / (ADVFS_PGSZ / PAGE_SIZE)
    = page->index >> 1          (when PAGE_SIZE == 4096)

byte_offset_within_advfs_page = (page->index % 2) * PAGE_SIZE
```

### 7.2 read_folio

```c
static int advfs_read_folio(struct file *file, struct folio *folio)
{
    struct inode          *inode  = folio->mapping->host;
    struct advfs_inode_info *info = ADVFS_I(inode);
    struct advfs_sb_info   *sbi   = ADVFS_SB(inode->i_sb);
    struct super_block     *sb    = inode->i_sb;
    advfs_bmt_page_t       *pg_buf;
    struct buffer_head     *bh;
    uint32_t  fob, vdblk, linux_blk, inner_off;
    int       err;

    fob       = folio->index >> 1;          /* AdvFS FOB */
    inner_off = (folio->index & 1u) * PAGE_SIZE;  /* 0 or 4096 */

    pg_buf = kmalloc(sizeof(*pg_buf), GFP_KERNEL);
    if (!pg_buf) { err = -ENOMEM; goto err_unlock; }

    err = advfs_extent_resolve(&sbi->io, info->bmt_blk,
        info->prim_mcell.page, info->prim_mcell.cell,
        pg_buf, fob, &vdblk);
    kfree(pg_buf);

    if (err == ADVFS_E_NOENT) {
        /* Sparse/hole: zero-fill the page */
        folio_zero_range(folio, 0, PAGE_SIZE);
        folio_mark_uptodate(folio);
        folio_unlock(folio);
        return 0;
    }
    if (err) { err = -EIO; goto err_unlock; }

    /* vdblk is in ADVFS_PGSZ units; convert to 4K Linux blocks */
    linux_blk = vdblk * 2 + (inner_off / PAGE_SIZE);
    bh = sb_bread(sb, linux_blk);
    if (!bh) { err = -EIO; goto err_unlock; }

    memcpy(folio_address(folio), bh->b_data, PAGE_SIZE);
    brelse(bh);              /* release immediately after copy */

    folio_mark_uptodate(folio);
    folio_unlock(folio);
    return 0;

err_unlock:
    folio_unlock(folio);
    return err;
}

static const struct address_space_operations advfs_aops = {
    .read_folio = advfs_read_folio,
};
```

Key discipline: `brelse(bh)` immediately after `memcpy`.  We do not hold
`buffer_head` references.  Linux manages the buffer cache independently.

---

## §8 I/O Backend — advfs_io_kern.c

`advfs_io_kern.c` is the only file in `sys/advfs_linux/` that calls
`sb_bread`.  All `lib/advfs` code reaches the block device through the
`advfs_io_ops_t` pointer filled by `advfs_io_kern_init`.

```c
/* sys/advfs_linux/advfs_io_kern.c */

struct advfs_kern_ctx {
    struct super_block *sb;
};

static int kern_read(void *ctx, uint64_t off, void *buf, size_t len)
{
    struct advfs_kern_ctx *kctx = ctx;
    struct super_block    *sb   = kctx->sb;
    size_t done = 0;

    /*
     * sb->s_blocksize == PAGE_SIZE (4096).
     * Iterate over however many 4K blocks the request spans.
     * lib/advfs always requests exactly sizeof(advfs_bmt_page_t) = 8192
     * bytes aligned to an 8192-byte boundary, so this loop runs twice.
     */
    while (done < len) {
        uint64_t            blk_off  = off + done;
        sector_t            blk_num  = blk_off / sb->s_blocksize;
        size_t              blk_pos  = blk_off % sb->s_blocksize;
        size_t              to_copy  = min(sb->s_blocksize - blk_pos,
                                           len - done);
        struct buffer_head *bh;

        bh = sb_bread(sb, blk_num);
        if (!bh)
            return ADVFS_E_IO;

        memcpy((uint8_t *)buf + done, bh->b_data + blk_pos, to_copy);
        brelse(bh);
        done += to_copy;
    }
    return ADVFS_E_OK;
}

void advfs_io_kern_init(advfs_io_ops_t *io, struct super_block *sb)
{
    static struct advfs_kern_ctx kctx;   /* one per mount; embedded in sbi */
    kctx.sb    = sb;
    io->read   = kern_read;
    io->write  = NULL;   /* Phase 1: read-only */
    io->flush  = NULL;
    io->ctx    = &kctx;
}
```

`advfs_io_ops_t.write` is NULL in Phase 1 (read-only mount).  All callers in
`lib/advfs` check for NULL before writing; `advfs_extents.c` and
`advfs_bmt.c` are already read-only paths.

The `ctx` field in production should be embedded in `struct advfs_sb_info`
rather than declared `static` — the static declaration above is illustrative.
A `static` kern_ctx would break multi-mount.

---

## §9 Kernel Safety Rules

These rules apply to all code in `sys/advfs_linux/` and to `lib/advfs` when
compiled with `ADVFS_KERNEL`.

```
1. No malloc/free — use kmalloc(GFP_KERNEL) / kfree, or the inode slab
   cache via alloc_inode.  Never use vmalloc for hot paths.

2. No stack allocations ≥ 256 bytes in any function callable from VFS
   context.  advfs_bmt_page_t (8192 bytes) is always heap-allocated in
   kernel builds.  See §5.2 and §7.2 for the kmalloc call sites.

3. No sleep in atomic context — all GFP_KERNEL allocations and sb_bread
   calls may sleep.  Never call them while holding a spinlock.

4. Validate every on-disk field before use — call advfs_*_validate()
   from include/advfs/ods_validate.h before trusting any disk-read struct.
   Treat every field as attacker-controlled.

5. brelse() immediately after memcpy — never store struct buffer_head *
   in per-inode or per-sb state.  The buffer cache is Linux's concern.

6. Error paths must unlock — if iget_locked returns I_NEW and
   advfs_fill_inode fails, call iget_failed(inode), not iput(inode).
   Failure to call one or the other leaves the inode locked forever.

7. No direct bio/submit_bio in Phase 1 — use sb_bread exclusively.
   submit_bio is permitted only in Phase 2 when a custom BIO layer is
   needed for multi-volume reads.

8. Use Linux inode cache — never implement your own
   iget_locked() first — if inode is cached, return it immediately.
   Only read from disk if I_NEW flag is set.
   Always call unlock_new_inode() or iget_failed() — never leave locked.
   The inode cache is the primary performance mechanism — trust it.
```

---

## §10 Phase 1 Limitations and Phase 2 Path

| Limitation | Phase 1 | Phase 2 path |
|------------|---------|--------------|
| Multi-volume domains | Not supported — LVM/dm required | Replace `advfs_io_ops_t` ctx with `advfs_domain_t`; add volume table |
| Write support | Read-only mount only | Implement `kern_write` in `advfs_io_kern.c`; enable `advfs_io_ops_t.write` |
| FTX journal replay | Not performed — requires clean unmount | Add replay to `advfs_fill_super`; `lib/userspace/advfs_jrnl.c` (used by `tools/advfs-replay`) does it in userspace |
| Fragmented BMT | `lib/advfs` assumes contiguous BMT pages | See `agents/tasks/lib_bmt_fragmented.json` — fix in `lib/advfs`, not here |
| ODS v3 support | ODS v4 only tested | `BFD_ODS_LAST_VERSION = 4`; v3 differs in domain_root layout |

---

## §11 The Conference Talk Slide

```
"We wrote 400 lines of VFS glue.
 Linux provided the other 50,000."

AdvFS on-disk parsing:    lib/advfs        — 800 lines, zero kernel deps
IO backend:               advfs_io_kern.c  — 60 lines, wraps sb_bread
VFS glue:                 sys/advfs_linux/ — 400 lines, Linux VFS ops
                          ─────────────────────────────────────────────
Inode cache:              iget_locked()     Linux
Page cache:               read_folio        Linux
Buffer cache:             sb_bread()        Linux
Dentry cache:             d_splice_alias()  Linux
Block layer:              LVM/dm            Linux
```
