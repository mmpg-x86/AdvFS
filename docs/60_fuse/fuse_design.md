# AdvFS FUSE Driver Design

**Audience:** AdvFS port contributors.
**Scope:** Design of the AdvFS FUSE read-only driver, planned for Stage 9a,
as a stepping stone toward the NetBSD kernel module (Stage 10).

References to headers are relative to `include/advfs/`; references to
tools are relative to the repository root.

---

## 1. Why FUSE Before the Kernel Module

The primary goal of this project is a full read/write AdvFS kernel module
for NetBSD (Stage 10).  A FUSE read-only driver in Stage 9a serves that
goal in two concrete ways.

### 1.1 Safe Iteration on Complex ODS Logic

The AdvFS on-disk format is intricate: multi-level extent maps, tagged
bitfiles, BMT mcell chains, per-page CRC32C checksums, and a circular
write-ahead log.  Getting the navigation logic correct on real Tru64
images before touching kernel code eliminates an entire class of hard
bugs.

A crash in a userspace FUSE process is a process death — a segfault or
assertion failure with a core dump that can be inspected with `gdb`.  A
crash in the equivalent kernel code is a kernel panic, possibly silent
data corruption, and a reboot cycle.  For the volume of new code in the
navigation layer it is strongly preferable to shake out bugs in userspace
first.

### 1.2 Data Recovery Use Case

Real Tru64 disk images exist — from decommissioned Alpha workstations,
HP-UX systems, and archive media.  Before the kernel module is ready,
users need a way to read those images on a modern system.  A read-only
FUSE mount on NetBSD provides that immediately:

```
$ advfs-fuse -o ro /dev/wd0d /mnt/tru64
$ ls /mnt/tru64
$ cp -r /mnt/tru64/home/user /tmp/recovered/
```

This use case does not require write support, a full VFS implementation,
or kernel privilege.  It requires only correct ODS navigation, which the
existing `ods.h`, `ods_validate.h`, and `advfsdb` walking logic already
provides.

### 1.3 Reuses All Existing Userspace Code

The FUSE driver is not a new codebase.  It is a thin layer on top of
code that already exists and is tested:

- `include/advfs/ods.h` — all on-disk struct definitions
- `include/advfs/ods_validate.h` — per-struct validation functions
- `include/advfs/ods_extent.h` — extent arithmetic
- `include/advfs/ods_dir.h` — directory entry walking
- `include/advfs/ods_log.h` — log page iteration
- `lib/userspace/advfs_dom.c` — RBMT/BMT navigation, tagdir lookup, readdir,
  extent resolution — all of this code is reused directly

The `advfs_io_ops_t` abstraction (`include/advfs/advfs_io.h`) was designed
for exactly this: a `pread()`-backed userspace backend and a
`bread()`-backed kernel backend both satisfy the same interface with no
changes to the ODS layer.

### 1.4 Validates the Abstraction Layer

If the FUSE driver can mount and read a real Tru64 image correctly via
`advfs_io_ops_t`, that is strong evidence that the same ODS logic will
work in the kernel module with only the I/O backend swapped.  The FUSE
driver is therefore a functional test of the kernel module's navigation
code before the kernel module exists.

---

## 2. Architecture

### 2.1 Single-File Driver: `advfs_fuse.c`

The FUSE driver is implemented as a single C file,
`tools/advfs-fuse/advfs_fuse.c`.  This keeps the dependency on the
platform FUSE API (`puffs` on NetBSD) contained in one place.  All ODS
logic is pulled in via the existing `include/advfs/` headers.

```
tools/advfs-fuse/
  advfs_fuse.c     puffs callbacks + main()
  Makefile         links against libpuffs and libpthread (NetBSD)
```

### 2.2 Layering

```
┌──────────────────────────────────────────────────────────────┐
│  advfs_fuse.c  (puffs VOP callbacks)                         │
│  puffs_newinfo(), puffs_node_lookup(), puffs_node_readdir()  │
│  puffs_node_getattr(), puffs_node_read(), puffs_vfs_statvfs()│
└────────────────────────┬─────────────────────────────────────┘
                         │  call advfsdb-style navigation helpers
┌────────────────────────▼─────────────────────────────────────┐
│  ODS navigation layer  (shared with advfsdb)                 │
│  find_record(), lookup_tag_slot(), collect_extents()         │
│  advfs_log_iter_t, advfs_dir_block_validate()                │
└────────────────────────┬─────────────────────────────────────┘
                         │
┌────────────────────────▼─────────────────────────────────────┐
│  advfs_io_ops_t  (include/advfs/advfs_io.h)                  │
│  userspace backend: pread() on image file or block device    │
└──────────────────────────────────────────────────────────────┘
```

The dashed boundary between `advfs_fuse.c` and the ODS navigation layer
is the same boundary that will exist in the kernel module between the
VOP implementations and the BS layer.  Stage 9a validates that this
boundary is well-placed.

### 2.3 Read-Only Operations (Phase 1)

For a useful read-only mount only six VFS/VOP operations are needed:

| puffs callback | Purpose | Key ODS calls |
|---|---|---|
| `puffs_vfs_mount` | open image, read fake-sb, validate | `advfs_domain_root_validate()` |
| `puffs_vfs_statvfs` | fill `struct statvfs` from domain attrs | `BSR_DMN_ATTR.totalBlks` |
| `puffs_node_lookup` | name → node by walking directory pages | `advfs_dir_block_validate()` |
| `puffs_node_getattr` | fill `struct vattr` from BMT BSR_ATTR | `find_record(..., ADVFS_BSR_ATTR)` |
| `puffs_node_readdir` | enumerate directory entries | `put_dir_entry()` / `advfs_dir_block_t` |
| `puffs_node_read` | copy file data pages from extent map | `collect_extents()` + `pread()` |

Write operations (`puffs_node_write`, `puffs_node_create`, etc.) return
`EROFS` in Phase 1.  They are not implemented until after the kernel
module write path is verified.

### 2.4 Node Representation

Each open file or directory is represented by an `advfs_fuse_node_t`:

```c
typedef struct advfs_fuse_node {
    advfs_tag_t      tag;        /* bitfile tag (num + seq) */
    uint32_t         bmt_blk;    /* BMT block holding primary mcell */
    uint32_t         cell;       /* mcell index within BMT page */
    uint32_t         file_size;  /* cached from BSR_ATTR */
    uint32_t         mode;       /* cached from BSR_ATTR */
    uint64_t         mtime;      /* cached modification time */
} advfs_fuse_node_t;
```

The root directory is always tag 2 (per the tagdir structure written by
`mkfs_advfs`).  `puffs_vfs_mount` resolves it and caches the result as
the root node.

### 2.5 Extent Resolution

File reads resolve logical page number to disk block via the same
extent code that `advfsdb` uses
(`advfs_map_load()` in `lib/userspace/advfs_dom.c`).  For Phase 1, multi-mcell
extent chains (`BSR_XTRA_XTNTS`) are walked in full on first access.
Caching is deliberately deferred — correctness first.

---

## 3. NetBSD puffs Interface

### 3.1 puffs Is the Primary FUSE Interface

On NetBSD, userspace filesystems are implemented via **puffs** (Pass-to-
Userspace Framework FileSystem), the native NetBSD mechanism.  puffs has
been in the NetBSD base system since NetBSD 4.0 (2008).  It does not
require any external library: `libpuffs` ships with the base system.

`puffs` uses a kernel-side `puffs(4)` driver that forwards VFS/VOP calls
from the kernel to the userspace daemon over a `puffsdev` file descriptor.
The userspace daemon registers callbacks for each VOP and returns results
synchronously.  The design is described in the paper
_"puffs — Pass-to-Userspace Framework File System"_ (Kantee, 2007).

From the AdvFS FUSE driver's perspective, puffs is the correct and natural
choice:

- It is already present on every NetBSD system — no package installation.
- Its API maps directly to NetBSD VOP semantics, which is exactly what
  the kernel module (Stage 10) will implement.  The puffs callbacks are
  essentially a userspace dry-run of the kernel VOP implementations.
- The `puffs_usermount(3)` / `puffs_mainloop(3)` programming model is
  simple: register callbacks, call `puffs_mount(2)`, enter the event loop.

### 3.2 puffs API Summary

The driver registers a `puffs_ops` structure:

```c
struct puffs_ops pop;

PUFFSOP_SET(pop, advfs, vfs, mount);
PUFFSOP_SET(pop, advfs, vfs, statvfs);
PUFFSOP_SET(pop, advfs, node, lookup);
PUFFSOP_SET(pop, advfs, node, getattr);
PUFFSOP_SET(pop, advfs, node, readdir);
PUFFSOP_SET(pop, advfs, node, read);
```

Each callback receives a `puffs_usermount *pu` (mount context) and a
`puffs_newinfo *pni` or `puffs_cookie_t` (node cookie).  The cookie is
the `advfs_fuse_node_t *` for the target file or directory.

`puffs_node_new(pu, ...)` allocates a new node and associates the cookie.
`puffs_node_put(pu, pn)` releases it.

The driver entry point:

```c
int
main(int argc, char *argv[])
{
    struct puffs_usermount *pu;
    struct puffs_ops        pop;

    /* ... register callbacks, open image, read RBMT ... */

    pu = puffs_init(&pop, _PATH_PUFFS, "advfs", &ctx, 0);
    puffs_mount(pu, mountpoint, MNT_RDONLY, root_node);
    puffs_mainloop(pu);
}
```

### 3.3 Endianness

AdvFS on-disk format originates from DEC/HP Tru64 on Alpha.  The
confirmed on-disk endianness is **little-endian** (verified against real
images in `include/advfs/ods_endian.h`).  NetBSD on amd64 (the primary
development platform) is also little-endian, so no byte-swap is needed
for the common development case.

For completeness, `include/advfs/ods_endian.h` provides `ADVFS_R16`,
`ADVFS_R32`, `ADVFS_R64` macros.  On little-endian hosts these expand to
identity functions.  NetBSD's `<sys/endian.h>` (not `<endian.h>`) is the
correct include for `le32toh()` / `htole32()` on NetBSD.

### 3.4 Platform Scope

FreeBSD is out of scope. The FUSE driver targets NetBSD puffs only.

---

## 4. Roadmap Position

The FUSE driver sits between the current userspace tooling and the
kernel module.  It is not a detour — it is the last validation step
before kernel code is written.

```
Stage 1   tools/mkfs          DONE  ← creates valid AdvFS images
Stage 2   tools/advfsdb       DONE  ← navigates: verify, ls, domain
Stage 3   tools/advfs-replay  DONE  ← log scan/dump/verify/replay
Stage 4   tools/fsck          DONE  ← structural verification + repair
Stage 5   tests/unit          DONE  ← test_mkfs, test_layout, test_corrupt
Stage 6   tests/integration   in progress
Stage 7   tools/advfsimg-pop  DONE  ← populates images with real files
Stage 8   advfsdb ls / dir    DONE  ← read real directory trees
           │
           ▼
Stage 9a  FUSE read-only (NetBSD puffs)
           Acceptance: puffs mount of mkfs image, read hello.txt, ls subdir/
           Also: puffs mount of real Tru64 image, read all files without error

Stage 9b  Real Tru64 image validation
           Mount a real Tru64 disk image under the Stage 9a puffs driver.
           Compare directory tree against known-good listing from Tru64.
           Verify file content checksums.  This is the Stage 2 gate for
           the kernel module: if the ODS navigation is wrong, it will show
           here before any kernel code is written.

Stage 10  NetBSD kernel module  ← PRIMARY GOAL
           Read-only first (VOP_LOOKUP, VOP_READ, VOP_READDIR, VOP_GETATTR,
           VFS_STATVFS).  Write support follows once ro is solid.
           Gate: P0 xfstests pass; fsstress 60s + advfsdb verify clean.
           Target: src/sys/external/gpl2/msfs/ in NetBSD src tree.

Stage 11  Linux kernel module  (production target)
           Port the kernel module to Linux VFS.  The BS layer is mostly
           portable; the VFS/VOP adapter layer needs a Linux version.
           Enables production benchmarks on Linux CI runners.

Stage 12  Benchmarks vs ext4/XFS  (talk payoff)
           Full fio / sysbench / fsstress suite comparing AdvFS against
           ext4 and XFS on both NetBSD and Linux.  Validates the NVMe
           optimisations planned for Stage B.
```

Stage 10 is the primary deliverable.  Stages 11 and 12 follow after
Stage 10 is submitted to the NetBSD src tree.

---

## 5. Data Extraction Tool: `advfs-extract`

### 5.1 Purpose

`advfs-extract` is a standalone command-line tool that copies all
reachable files from an AdvFS image to a directory on the host filesystem.
It does not require a mount — it walks the tagdir and BMT directly, using
the same navigation code as `advfsdb`.

```
advfs-extract <image> <outdir>
```

This is the primary tool for the data recovery use case.  A user with a
Tru64 disk image on a NetBSD system can extract all files without any
kernel module, without root privilege, and without `mount(8)`.

### 5.2 Primary Platform: NetBSD

`advfs-extract` is developed and tested on NetBSD.  It depends only on
`include/advfs/` headers and `pread(2)`, which are available on any POSIX
system, but NetBSD is the target platform for the initial release.

The tool will be placed in `tools/advfs-extract/` with a `Makefile` that
builds on NetBSD using `cc` from the base system.  A `Makefile.netbsd`
targeting `bsd.prog.mk` will be provided for eventual inclusion in
`src/usr.sbin/advfs-extract/` in the NetBSD src tree.

### 5.3 Algorithm

```
1. Open image read-only (O_RDONLY).
2. Read fake superblock (block 16) → validate domain root.
3. Read RBMT (block 32) → locate tagdir (cell 2) and BMT (cell 4).
4. Walk tagdir page 0..N:
     for each live slot (seqNo & ADVFS_TD_IN_USE):
       a. resolve mcell → read BSR_ATTR → get file size, mode, timestamps
       b. if directory: reconstruct path via parent-tag lookup
       c. if regular file: collect extents → copy pages to outdir/<path>
       d. if symlink: read symlink data page → create symlink in outdir
5. Preserve timestamps (utimes(2)) and permissions (chmod(2)).
6. Report unreadable tags (bad CRC, missing mcell) to stderr; continue.
```

Directories are reconstructed from `..` entries in directory pages rather
than from a separate parent-tracking structure.  If a directory page is
corrupt, the tool falls back to extracting the subtree under a
`_lost_<tag>/` path in the output directory.

### 5.4 Relationship to FUSE Mount

`advfs-extract` and the FUSE driver share the same ODS navigation layer.
The FUSE driver walks the tagdir lazily on demand (per lookup); the
extraction tool walks it eagerly in a single pass.  Both call the same
`find_record()`, `collect_extents()`, and `advfs_dir_block_validate()`
helpers.

For interactive exploration of a Tru64 image, use the FUSE mount.  For
batch extraction or scripted recovery, use `advfs-extract`.  Both are
valid and complementary.

### 5.5 No Mount Required

The `advfs-extract` tool intentionally works without `mount(8)` and
without root privilege.  This makes it usable in restricted environments:

- A NetBSD system where the user does not have root access but can read
  the disk image file.
- A CI runner extracting known-good file trees from reference images for
  test comparison.
- Offline forensic analysis where mounting is not desirable.

The FUSE mount (Stage 9a) complements but does not replace this tool.

---

## References

| Item | Reference |
|------|-----------|
| puffs design | Kantee, A. (2007). *puffs — Pass-to-Userspace Framework File System*. BSDCan 2007. |
| puffs API | `puffs(4)`, `puffs(3)` — NetBSD base system man pages |
| AdvFS ODS structs | `include/advfs/ods.h` (ground truth for all on-disk layouts) |
| I/O abstraction | `include/advfs/advfs_io.h` — `advfs_io_ops_t` |
| Existing navigation | `lib/userspace/advfs_dom.c` — RBMT/BMT/tagdir/dir walking |
| Log layout | `docs/40_design/ftx_transactions.md` §4 |
| Filesystem design | `docs/40_design/filesystem_design.md` |
| NetBSD port design | `docs/30_netbsd_port/port_design.md` |
| Endianness | `include/advfs/ods_endian.h`, confirmed little-endian |
