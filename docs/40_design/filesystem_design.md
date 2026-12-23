# AdvFS Filesystem Design

**Audience:** NetBSD kernel developers reviewing the AdvFS port for upstream inclusion.
**Scope:** Architecture, layering, core abstractions, and mapping to NetBSD VFS.

References to OG source code are relative to
`src/sys/external/gpl2/msfs/dist/`.

---

## 1. Overview and History

AdvFS originated at Digital Equipment Corporation as **MegaSafe** (MSFS),
the on-disk format magic `0x11081953` encodes the date "11 Aug 1953".  It shipped as the primary filesystem on Tru64
UNIX (Digital Unix / OSF/1) on Alpha hardware.  Hewlett-Packard
maintained it through the HP-UX Tru64 product line and released the
source under GPLv2 in 2008 via the `advfs-netbsd` project on GitHub.

The OG NetBSD port (`advfs-netbsd/src`, branch `advfs-2`) began
de-CFS-ing the source — removing the Tru64 cluster filesystem (CFS)
integration that is irrelevant to a single-machine BSD port — and
adapting VFS/vnode calls to NetBSD semantics.  This repository
(`fs_research`) continues that work with clean extracted headers
(`include/advfs/ods.h`) and standalone userspace tools.

**Key properties of AdvFS that motivate the port:**

- Multi-volume domains: a single logical filesystem spans multiple
  physical disks without a separate volume manager.
- Transactional metadata (FTX): all metadata mutations are wrapped in
  logged, nested transactions providing crash consistency without fsck
  on clean shutdown.
- Fileset (snapshot-capable subtrees): a domain holds multiple
  independently mountable filesets that share storage.
- Bitfile-centric model: every file, directory, and metadata structure
  is a *bitfile* — a sequence of pages addressed by logical page number
  and backed by an extent map.

---

## 2. Core Abstractions

```
Domain
 ├── Volume 1 (vdT)    physical disk / partition
 ├── Volume 2 (vdT)
 └── ...
     └── RBMT / BMT    per-volume metadata tables
          ├── mcell 0  RBMT (reserved)
          ├── mcell 1  SBM (storage bitmap)
          ├── mcell 2  BFSDIR (bitfile-set directory)
          ├── mcell 3  FTXLOG (transaction log)
          ├── mcell 4  BMT
          └── mcell 5  MISC (fake superblock owner)

Domain
 └── Fileset (bfSetT)    mountable directory tree
      └── Tag Directory  tag → (vdIndex, mcellId)
           └── Tag (bfTagT)  unique bitfile identifier
                └── Bitfile (bfAccessT)  one file or directory
                     └── Extent map  logical page → disk block
```

### 2.1 Domain (`domainT`)

A **domain** is the top-level administrative unit.  It owns one or more
physical volumes and a single transaction log.  Multiple filesets
(directory trees) coexist within a domain and share its storage pool.

Key fields of `domainT` (`bs_domain.h`):

```
domainId      bfDomainIdT   Unique id (gettimeofday at creation)
dmnVersion    uint32T       ODS version (3 or 4)
vdpTbl[]      vdT *         Array of up to BS_MAX_VDI (256) volumes
ftxTbld       ftxTblDT      Transaction table (30–100 round-robin slots)
ftxLogP       logDescT *    Pointer to the domain's FTX log
bfSetHead     bfsQueue      Circular list of open bitfile sets
mutex         kmutex_t      Protects vd metadata and storage maps
BfSetTblLock  krwlock_t     Protects bfSetHead traversal
lsnLock       kmutex_t      Protects LSN generation
state         bfDmnStatesT  VIRGIN → RECOVER_* → ACTIVATED → DEACTIVATED
```

The domain **state machine** gates access:

```
BFD_VIRGIN          initial; being assembled
BFD_DEACTIVATED     not mounted
BFD_RECOVER_UNDO    log undo phase in progress
BFD_RECOVER_FWD     log redo phase in progress
BFD_ACTIVATED       mounted and ready
```

### 2.2 Volume (`vdT`)

A **volume** (`vdT`, `bs_vd.h`) is one physical disk or partition in
the domain.  Each volume has:

- Its own **SBM** (Storage BitMap) tracking free clusters.
- Its own **RBMT** (V4) or **BMT** (V3) holding mcell chains.
- A `stgCluster` value (blocks per SBM bit, set at mkfs time).
- A `vdIndex` (1-based, up to `BS_MAX_VDI = 256`).
- A set of I/O queues (blockingQ, flushQ, consolQ, devQ, …) managed
  by the I/O subsystem.

Volumes are added and removed from a live domain.  The domain's
`vdpTbl[vdIndex]` pointer is protected by `domainT.vdpTblLock`.

### 2.3 Bitfile (`bfAccessT`)

A **bitfile** is the fundamental storage object.  Every file, every
directory, every metadata structure (SBM, tag directory, FTX log) is a
bitfile.  A bitfile is uniquely identified within its fileset by a
**tag** (`bfTagT`).

The in-memory descriptor is `bfAccessT` (`bs_access.h`):

```
primVdIndex   vdIndexT       Volume holding primary mcell
primMCId      bfMCIdT        Primary mcell address (page:27|cell:5)
xtnts         bsInMemXtntT   Cached in-memory extent map
bfVp          struct vnode * Associated vnode (NULL for metadata-only)
bfPgSz        uint32T        Pages size in 512-byte blocks
nextPage      uint32T        Next logical page to allocate
bfSetp        bfSetT *       Owning fileset
tag           bfTagT         This bitfile's tag
accessCnt     uint32T        Reference count
stateLk       stateLkT       Bitfile state lock and state value
cloneId       uint32T        0 = original; >0 = clone
origAccp      bfAccessT *    For clones: pointer to original
```

**Locking on bfAccessT** (in order):

```
bfaLock         kmutex_t    Protects accessCnt, state, free/closed lists
bfIoLock        kmutex_t    Protects dirtyBufList, hiFlushLsn
mcellList_lk    ftxLkT      Read: traverse mcell chain; Write: modify
xtntMap_lk      ftxLkT      Read: read extent map; Write: grow/truncate
trunc_xfer_lk   krwlock_t   Serialise truncation vs clone COW
actRangeLock    kmutex_t    Protects actRangeList (directIO/migrate)
```

### 2.4 Tag (`bfTagT`)

A **tag** is an 8-byte opaque identifier for one bitfile within a
fileset:

```
num   uint32T   Tag number (1-based for regular files;
                sign bit set => reserved system bitfile)
seq   uint32T   Sequence number (reuse counter;
                high bit BS_TD_IN_USE set when slot live)
```

Tags are **not reused** once their sequence number reaches
`BS_TD_DEAD_SLOT (0x07FFF)`.  The `(num, seq)` pair is therefore
unique for the lifetime of the fileset, making it suitable as the
primary key in NFS file handles.  There is **no inode number** concept;
tag.num fills that role.

Special tag categories:

```
BS_BFTAG_RSVD(tag)   tag.num < 0    system/reserved bitfile
BS_BFTAG_REG(tag)    tag.num > 0    ordinary file or directory
BS_BFTAG_PSEUDO(tag) seq & 0x80000000  shadow access via .tags
```

### 2.5 Mcell and BMT

A **mcell** (metadata cell) is a 292-byte slot in a BMT page that
stores typed records describing one bitfile.  Mcells are allocated from
the RBMT (reserved files) or BMT (user files) and form singly-linked
chains when one cell is insufficient.

Structure hierarchy (see `docs/10_ods/on_disk_layout.md` for full
byte-level tables):

```
advfs_bmt_page_t (8192 B)
  header (16 B): nextfreeMCId, nextFreePg, freeMcellCnt, pageId, version
  bsMCA[28]: array of advfs_mcell_t

advfs_mcell_t (292 B)
  nextMCId (4)    next cell in chain
  nextVdIndex (2) volume of next cell
  linkSegment (2) 0-based segment index
  tag (8)         owning bitfile tag
  bfSetTag (8)    owning fileset tag
  bsMR0[268]      packed typed records

Record types in bsMR0[]:
  BSR_XTNTS (1)    advfs_extent_rec_t   primary extent map
  BSR_ATTR  (2)    bsBfAttrT            file attributes (state, size)
  BSR_VD_ATTR (3)  advfs_vol_attr_t     volume attributes (on RBMT cell 0)
  BSR_DMN_ATTR (4) advfs_domain_attr_t  permanent domain attrs
  BSR_XTRA_XTNTS(5) bsXtraXtntRT       overflow extent records (32/cell)
  BSR_DMN_MATTR(15) advfs_domain_mattr_t mutable domain attrs
```

### 2.6 Extent Map

An **extent** maps a contiguous range of a bitfile's logical pages to
a contiguous run of disk blocks:

```c
struct advfs_extent {
    uint32_t bfPage;   /* first logical page of run */
    uint32_t vdBlk;    /* first 512-byte disk block  */
};
```

The primary record (`BSR_XTNTS`, `advfs_extent_rec_t`, 74 bytes)
holds two entries (`firstXtnt.bsXA[2]`) for reserved files; a chain of
`BSR_XTRA_XTNTS` records, each holding 32 entries, covers large
regular files.  Sentinel `vdBlk = 0xFFFFFFFF` terminates a run.

Physical address calculation:

```
disk_block = bsXA[i].vdBlk
           + (logical_page - bsXA[i].bfPage) * ADVFS_PGSZ_IN_BLKS
```

The in-memory extent cache (`bfAccessT.xtnts`, `bsInMemXtntT`) is
populated on first access and invalidated on truncation or migration.
It is protected by `xtntMap_lk`.

### 2.7 Fileset (`bfSetT`)

A **fileset** (bitfile-set) is an independently mountable directory
tree inside a domain.  Multiple filesets share the domain's storage
pool and transaction log.  Key properties:

- Identified by `bfSetIdT = { domainId, dirTag }`.
- Has its own **tag directory** bitfile (entries resolve tag → mcell).
- Has its own **fragment bitfile** (packs sub-page files).
- Supports one **clone** (copy-on-write snapshot) per original.
- On-disk attributes stored in `bsBfSetAttrT` records.

In-memory descriptor `bfSetT` (`bs_bitfile_sets.h`):

```
bfSetId         bfSetIdT         Unique set identifier
dmnP            domainT *        Owning domain
dirBfAp         bfAccessT *      Tag-directory bitfile access
fragBfAp        bfAccessT *      Fragment bitfile access
accessChainLock kmutex_t         Protects accessFwd/Bwd list
dirLock         ftxLkT           Tag-directory transaction lock
fragLock        ftxLkT           Fragment-file transaction lock
state           bfsStateT        INVALID→READY→CLONING/BUSY→UNMOUNTED
cloneSetp       bfSetT *         Clone of this set (NULL if none)
origSetp        bfSetT *         Original (NULL if this is original)
```

---

## 3. Layered Architecture

AdvFS is split into two layers:

```
┌─────────────────────────────────────────────────────────────┐
│  FS Layer  (fs_*.c, msfs_vfsops.c, msfs_vnops.c)           │
│  POSIX semantics: directories, names, permissions, mmap     │
│  Converts VOP_* calls into BS-layer operations on bitfiles  │
└────────────────────────┬────────────────────────────────────┘
                         │  bitfile operations (rbf_*, bs_*)
┌────────────────────────▼────────────────────────────────────┐
│  BS Layer  (bs_*.c)                                         │
│  Bitfile storage: allocation, extent maps, BMT, SBM, FTX   │
│  Operates on tags and mcells; no POSIX concepts             │
└─────────────────────────────────────────────────────────────┘
                         │  page I/O
┌────────────────────────▼────────────────────────────────────┐
│  I/O Layer  (bs_buf.c, vdT I/O queues)                      │
│  Page cache, buffer pinning (rbf_pinpg), LSN tracking       │
└─────────────────────────────────────────────────────────────┘
```

### 3.1 BS Layer

The BS (BitFile Storage) layer is OS-independent in concept and manages:

- **Domain activation/deactivation** (`bs_domain.c`): mount sequence,
  crash recovery, log replay.
- **Volume management** (`bs_vd.c`): adding/removing volumes, I/O queues.
- **BMT/RBMT management** (`bs_bmt.c`): mcell allocation, record
  read/write, chain traversal.
- **Extent allocation** (`bs_stg.c`, `bs_extents.c`): SBM scanning,
  extent map updates.
- **Tag directory** (`bs_tagdir.c`): tag allocation, lookup, removal.
- **FTX transactions** (`ftx_*.c`): start, done, fail, log I/O.
- **Bitfile lifecycle** (`bs_access.c`): open/close/ref-count.

BS functions follow naming conventions:

```
bs_*    pure storage functions (no VFS knowledge)
rbf_*   recoverable BS functions (use FTX transactions)
ftx_*   transaction functions
lgr_*   log functions
```

### 3.2 FS Layer

The FS layer translates POSIX/VFS semantics into BS operations:

- **Directory operations** (`fs_dir.c`, `msfs_lookup.c`): name lookup,
  entry creation, `.` / `..` handling.
- **File attributes** (`msfs_vnops.c`): `getattr`/`setattr` read/write
  the `bsBfAttrT` record in the primary mcell.
- **VFS operations** (`msfs_vfsops.c`): mount, unmount, statfs, sync,
  fhtovp/vptofh.
- **Vnode operations** (`msfs_vnops.c`): the full `vnodeops` table
  (lookup, create, read, write, mmap, fsync, …).

### 3.3 Page Cache Integration

All data I/O goes through the page cache via **page pinning**:

- `rbf_pinpg(bfPageRefH *, void **, bfAccessT *, pageN, bfPageRefHT, ftxHT)` —
  pins a page within a transaction; the page is marked dirty in the
  log before the caller modifies it.
- `rbf_refpg(bfPageRefH *, void **, bfAccessT *, pageN, bfPageRefHT)` —
  pins a page read-only.
- `bs_derefpg()` — releases a pin.

A pinned page in a transaction records its **before-image** in the
FTX log so that `ftx_fail()` can undo the modification.

---

## 4. Domain and Volume Management

### 4.1 Mount Sequence

```
msfs_mount()
  └── msfs_syscall(ADVFS_MOUNT, ...)
       ├── bs_domain_access()   locate or create in-memory domainT
       │    ├── Read block 16 (fake superblock)
       │    ├── advfs_domain_root_validate()   CRC32C check
       │    │    └── ADVFS_E_LEGACY_IMAGE → fall back to BMT discovery
       │    ├── Read RBMT page 0 at rbmt_blk (block 32)
       │    └── Parse BSR_DMN_ATTR, BSR_DMN_MATTR, BSR_VD_ATTR
       ├── lgr_open()           open / replay FTX log
       ├── Recovery (if needed)
       │    ├── lgr_read() backward scan for incomplete transactions
       │    └── ftx undo / redo
       ├── rbf_bfs_open()       activate bitfile set
       └── fileSetNode alloc    link domainT* into mp->m_info
```

Multiple filesets within the same domain can be mounted simultaneously;
they share the `domainT` and use reference counting
(`domainT.activateCnt`) to defer domain deactivation until the last
fileset unmounts.

### 4.2 Multi-Volume Storage

When a new volume is added (`bs_vd_add_active()`):

1. A `vdT` is allocated and linked into `domainT.vdpTbl[vdIndex]`.
2. The SBM bitfile for the new volume is opened from its RBMT.
3. `bs_vd_add_active()` creates a `BSR_VD_ATTR` mcell on the new
   volume and updates `BSR_DMN_MATTR.vdCnt`.

Allocator (`bs_stg.c`) chooses volumes by service class and free
space, spreading extents across volumes for parallel I/O.

---

## 5. Bitfile Lifecycle

### 5.1 Create

```
FS layer: fs_create_file()
  └── BS layer:
       ├── tagdir_alloc_tag()     allocate tag in tag directory
       ├── bmt_alloc_prim_mcell() allocate primary mcell
       ├── bmtr_assign(BSR_ATTR)  write bsBfAttrT (state=CREATING)
       ├── bmtr_assign(BSR_XTNTS) write empty extent record
       └── tagdir_insert_tag()    make tag live (state=VALID)
```

All steps execute within a single FTX transaction.  If the transaction
fails at any point, `ftx_fail()` triggers the registered undo agents
and the partial mcell allocation is reversed.

### 5.2 Extend (page fault / write)

```
msfs_write() or msfs_page_write()
  └── rbf_add_stg()
       ├── bs_stg_alloc_from_svc_class()  scan SBM; mark bits allocated
       ├── x_update_extents()             add extent entries to mcell chain
       │    └── bmt_alloc_link_mcell()    if current mcell is full
       └── bfAccessT.xtnts updated in memory
```

New extent entries are logged before the SBM bits are modified so that
a crash cannot leave unreferenced allocated blocks.

### 5.3 Truncate

Truncation uses the **delete-pending** mechanism to handle large files:

1. `bs_bf_truncate()` sets the `BSR_XTNTS.delLink` chain in the
   deferred-delete list.
2. The FTX transaction commits with extents still marked allocated.
3. A background `adv_ss_dealloc_stg()` thread processes the
   deferred-delete list and returns blocks to the SBM.

This avoids holding a long-duration transaction open while freeing
thousands of extents.

### 5.4 Delete

```
fs_delete_file()
  └── rbf_delete()
       ├── tagdir_remove_tag()    tag slot → free list (seq++ prevents reuse)
       ├── bsBfAttrT.state = BSRA_DELETING
       └── defer extent release to deferred-delete list (as for truncate)
```

The tag slot sequence number is incremented before it is put on the
free list, so any in-flight NFS operation holding the old (num, seq)
will find `BS_TD_IN_USE` clear and return `ESTALE`.

---

## 6. Transaction System (FTX)

### 6.1 Design Goals

The FTX (Fast Transaction) system provides:

- **Atomicity**: a transaction either commits fully or is fully undone.
- **Durability**: committed transactions survive crashes via the log.
- **Nesting**: operations on different abstractions compose by nesting
  transactions to depth `FTX_MX_NEST = 11`.
- **Bounded log usage**: strict slot ordering prevents any single
  transaction tree from consuming more than a fixed fraction of the log,
  eliminating log-full deadlock.

### 6.2 Transaction Lifecycle

```c
ftxHT ftxH;
ftx_start(parentFtxH, &ftxH, domainP);          /* open */
rbf_pinpg(&pgRef, &pgP, bfap, pgN, BS_NIL_TXN, ftxH); /* pin page */
*(uint32_t *)pgP = new_value;                    /* modify */
ftx_done_u(ftxH, FTA_OP, undoSize, &undoRec);   /* commit */
/* or */
ftx_fail(ftxH);                                  /* abort */
```

Root transactions are allocated round-robin from `ftxTblDT.rrNextSlot`
(default pool of 30 slots, maximum 100 configured by
`advfs_rootTransFreeSlots`).  Child transactions inherit their parent's
slot; a slot is freed only when the root transaction commits.

### 6.3 Operational Recovery

FTX uses **operational redo/undo** rather than physical page images.
Each participating module registers **agent functions** via
`ftx_register_agent_n2()`:

```
undoOpX     called during transaction abort (ftx_fail)
redoOpX     called during log redo on crash recovery
rootDoneOpX called when root transaction commits (post-commit cleanup)
```

Agent functions may only use `ftbs_pinpg()` (the recovery-safe page
pin) and must not fail.  This constraint keeps recovery deterministic.

### 6.4 Recovery Passes

Crash recovery replays the log in multiple passes to handle metadata
dependencies:

```
META_META_PASS (3)   redo operations on metadata-of-metadata
                     (e.g., RBMT page updates)
META_PASS     (1)    redo BMT, tag directory, SBM operations
DATA_PASS     (2)    redo file data page writes
FINAL_PASS    (0)    rootDone agents; post-recovery cleanup
```

Each redo agent is tagged with a recovery pass so the log player
invokes it at the right time.  Undo always runs in reverse order
within the transaction tree.

### 6.5 Transaction Slot Ordering and Log-Full Prevention

Each root transaction is assigned a monotone LSN range at `ftx_start`.
The transaction table (`ftxTblDT`) tracks the oldest uncommitted LSN
(`logTrimLsn`).  If allocating a new slot would push the difference
between oldest and newest past the log trim threshold, `ftx_start`
blocks until earlier transactions commit and the log is trimmed.

This guarantees that at most `rrSlots` transactions worth of log space
is in flight at any time, bounding log usage regardless of transaction
depth or size.

---

## 7. Journal Design and Crash Recovery

### 7.1 Log Layout

The FTX log is a reserved bitfile (`BFM_FTXLOG`, cell 3 on RBMT page 0).
Its size is stored in `advfs_domain_mattr_t.ftxLogPgs` (default 512 pages).

Each 8192-byte log page contains:

```
logPgHdrT  (32 B)   thisPageLSN, dmnId, pgSafe, curLastRec, prevLastRec,
                    firstLogRec
data[]     (8088 B) packed log records (variable-length)
logPgTrlrT (72 B)   lsnOverwriteVal[15], pgType, dmnId
```

### 7.2 Safe-Page Protocol

To detect partial writes (torn pages), `lgr_make_pg_safe()` overwrites
the first word of each 512-byte block within the page with the page's
LSN value, saving the original words in `logPgTrlrT.lsnOverwriteVal[]`.
`lgr_restore_pg()` reverses this on read.  A page is considered safely
written if every block's first word matches the header LSN.

### 7.3 Log Wrap and LSN Comparison

The log is circular.  LSN values increase monotonically and are compared
with `lgr_lsn_lt()` / `lgr_lsn_gt()` which account for wrap-around.
`lgr_seq_lt()` / `lgr_seq_gt()` compare the raw sequence component.

### 7.4 Log Flush and Write-Ahead

Metadata page modifications are **write-ahead logged**: the log record
describing the modification is written to stable storage before the
modified page is written.  The `bfAccessT.hiFlushLsn` field tracks the
highest LSN that must be flushed before the bitfile's dirty pages can
be written.  `lgr_flush_start()` / `lgr_flush_sync()` initiate and
wait for log flushes.

### 7.5 Clean/Dirty Detection

On mount, `advfs_vol_attr_t.state` is checked per volume:

```
ADVFS_VD_DISMOUNTED (2)  clean — skip recovery (V3)
any other value          dirty — run recovery
```

V4 domains always run recovery regardless of state
(`FIRST_ALWAYS_RUN_RECOVERY_VERSION = 4`).  The domain mutable
attributes field `recoveryFailed` prevents re-activation if a previous
recovery attempt failed.

---

## 8. NetBSD VFS Mapping

### 8.1 Domain → Mount Point

```
struct mount
  └── m_info  →  fileSetNodeT
                   ├── dmnP       →  domainT   (shared across filesets)
                   ├── bfSetp     →  bfSetT    (this fileset's descriptor)
                   ├── root_vp    →  vnode *   (pre-cached root vnode)
                   ├── rootTag    →  bfTagT    (tag of root directory)
                   └── mountp     →  struct mount (back-pointer)
```

Macros from `ms_osf.h`:

```c
GETDOMAINP(mp)   ((fileSetNodeT *)mp->m_info)->dmnP
GETFILESETNODE(mp) ((fileSetNodeT *)mp->m_info)
GETBFSETP(mp)    ((fileSetNodeT *)mp->m_info)->bfSetp
GETROOTVNODE(mp) ((fileSetNodeT *)mp->m_info)->root_vp
```

A single domain can back multiple `struct mount` instances (one per
fileset).  The domain is activated once (reference-counted) and torn
down only when the last fileset unmounts.

### 8.2 Bitfile → Vnode

```
struct vnode
  └── v_data  →  bfNode
                   ├── accessp  →  bfAccessT  (bitfile metadata, extents)
                   ├── fsContextp → fsContext (per-file POSIX state)
                   └── tag      →  bfTagT     (bitfile identifier)
```

Conversion macros:

```c
VTOA(vp)   vnode → bfAccessT *    (follows real_bfap for shadow structs)
ATOV(bfap) bfAccessT → vnode *    (bfap->bfVp)
VTOC(vp)   vnode → fsContext *
```

The `fsContext` structure holds:

```
file_lock      krwlock_t   Read-write lock for this file's operations
fsContext_mutex kmutex_t   Protects fsContext itself
dir_stats      fs_stat     Cached file statistics (st_size, st_mtime, …)
dirstamp       long        Incremented on directory modification
bf_tag         bfTagT      This file's tag
fileSetNode    *           Back-pointer to fileset node
```

File statistics (`dir_stats`) are cached in `fsContext` and flushed to
the BMT record `BSR_ATTR` on `fsync`, `close`, or periodic sync.

**Shadow access structures** handle access to metadata files via the
`.tags` pseudo-directory.  A shadow `bfAccessT` is allocated with
`BS_PSEUDO_TAG` set in `tag.seq`; its `real_bfap` field points to the
true metadata bitfile access structure.  Shadow structures have vnodes;
real metadata structures do not (they are BS-layer only).

### 8.3 Tag → Inode Number

AdvFS has no inode number concept.  `tag.num` (a `uint32_t`) serves as
the inode number in `stat(2)` output and in NFS file handles.

**NFS file handle** structure:

```c
struct msfs_fid {
    u_short msfs_fid_len;   /* sizeof(msfs_fid) */
    bfTagT  msfs_fid_tag;   /* tag.num + tag.seq */
};
```

- `msfs_vptofh()` extracts `bfNode.tag` and stores it in the FID.
- `msfs_fhtovp()` calls `bf_get(tag, ...)` to reconstruct the vnode
  from the tag.  If the file has been deleted and a new file reuses
  the same tag.num with a higher tag.seq, the NFS client receives
  `ESTALE`.

### 8.4 Vnode Operations Summary

The `msfs_vnodeops` table implements (source: `msfs_vnops.c`):

```
msfs_lookup      Directory lookup (calls bs_tagdir_lookup internally)
msfs_create      Create regular file (tagdir_alloc_tag + bmt_alloc_prim_mcell)
msfs_mknod       Create special file (block/char device, socket, FIFO)
msfs_open        Open file; increment accessCnt
msfs_close       Close file; flush stats if modified
msfs_access      Check DAC permissions from dir_stats.st_mode
msfs_getattr     Return vattr from dir_stats (cached in fsContext)
msfs_setattr     Update dir_stats and flush to BSR_ATTR
msfs_read        Read pages via rbf_refpg / UVM
msfs_write       Write pages via rbf_pinpg within FTX
msfs_ioctl       AdvFS-specific ioctls (extent info, clone, freeze)
msfs_mmap        Memory-map via UVM
msfs_fsync       Flush dirty pages and log to LSN; flush stats to BMT
msfs_remove      Unlink (tagdir_remove_tag + deferred extent release)
msfs_link        Add directory entry pointing to existing tag
msfs_rename      Atomic cross-directory rename (one FTX transaction)
msfs_mkdir       Create directory bitfile + "." and ".." entries
msfs_rmdir       Remove directory (must be empty)
msfs_symlink     Create symlink bitfile (data = target path)
msfs_readdir     Read directory entries (page-by-page)
msfs_readlink    Read symlink data pages
msfs_inactive    Called when vnode refcnt drops to zero; release access
msfs_reclaim     Reclaim vnode; save stats in saved_statsT
msfs_bmap        Translate logical block to physical (for raw I/O)
msfs_strategy    Block I/O strategy routine
msfs_page_read   UVM page-in
msfs_page_write  UVM page-out (via rbf_pinpg in FTX)
msfs_lockctl     POSIX file locking (fcntl F_SETLK etc.)
msfs_pathconf    Return pathconf(2) values
msfs_syncdata    Sync a byte range (for NFS commit)
```

### 8.5 VFS Operations Summary

```
msfs_mount      Activate domain, open fileset, allocate fileSetNode
msfs_start      No-op (sync start handled in mount)
msfs_unmount    Close fileset, deactivate domain if last fileset
msfs_root       Return pre-cached root_vp with VREF
msfs_statfs     Populate nstatfs from domainT.totalBlks/freeBlks
msfs_sync       Flush all dirty bitfiles and the log
msfs_fhtovp     NFS: tag → vnode via bf_get()
msfs_vptofh     NFS: vnode → msfs_fid (store tag)
msfs_init       Register FTX agents, initialize hash tables
msfs_mountroot  Mount root filesystem (boot-time only)
msfs_smoothsync AdvFS smooth-sync I/O throttling
```

### 8.6 NetBSD-Specific Adaptations

The OG port comments identify the following changes needed for NetBSD:

| Tru64 / OSF/1 | NetBSD equivalent | Notes |
|---|---|---|
| `getnewvnode()` | `vcache_get()` or `vfs_getnewvnode()` | Already noted in OG commits |
| `vgone()` | `vrecycle()` | Already noted in OG commits |
| `vp->v_data` embedding | same (compatible) | bfNode fits in v_data |
| `VN_LOCK(vp)` | `mutex_enter(vp->v_interlock)` | NetBSD vnode interlock |
| `krwlock_t` | `krwlock_t` | Compatible |
| `kmutex_t` | `kmutex_t` | Compatible |
| `kcondvar_t` | `kcondvar_t` | Compatible |
| CFS `clu_is_*()` | remove / stub `return 0` | All ADVFS_CFS ifdefs |
| CFS `CC_GETPFSVP()` | remove | Cluster vnode indirection |
| `CC_FIND_CLUSTER_FSID()` | remove | Cluster fsid uniqueness |
| Event system | remove ("No Events in NetBSD") | Already commented |
| `NFS_SERVER_TSD` | NetBSD NFS thread check | NFS freeze lock pattern |
| `MOUNT_VLIST_LOCK(mp)` | `mutex_enter(&mp->mnt_lock)` | vnode list traversal |

---

## 9. Locking Hierarchy

Acquiring locks in this order prevents deadlock.  Never acquire a
higher-numbered lock while holding a lower-numbered one.

```
Level  Lock                           Scope / Protects
-----  ----------------------------   -----------------------------------
  1    domainT.mutex                  vdpTbl, scLock, storage totals
  2    domainT.vdpTblLock (rw)        vd pointer table reads/writes
  3    domainT.BfSetTblLock (rw)      bfSetHead list traversal
  4    domainT.lsnLock                LSN generation, log trim threshold
  5    domainT.dmnFreezeMutex         freeze/thaw coordination
  6    bfSetT.accessChainLock         bfSetp->accessFwd/Bwd chains
  7    bfSetT.setMutex                dirLock/fragLock header fields
  8    bfSetT.dirLock (ftxLk)         tag-directory FTX operations
  9    bfSetT.fragLock (ftxLk)        fragment-file FTX operations
 10    bfAccessT.bfaLock              accessCnt, onFreeList, state
 11    bfAccessT.bfIoLock             dirtyBufList, hiFlushLsn
 12    bfAccessT.mcellList_lk (ftxLk) mcell chain traversal/modification
 13    bfAccessT.xtntMap_lk (ftxLk)   extent map read/write
 14    bfAccessT.trunc_xfer_lk (rw)   truncation vs clone COW
 15    bfAccessT.actRangeLock         active range list (directIO)
 16    fsContext.fsContext_mutex       fsContext field protection
 17    fsContext.file_lock (rw)        file-level read/write lock
 18    vnode interlock                 vnode refcnt and state
```

**FTX locks** (`ftxLkT`, levels 8/9/12/13) are acquired through
`ftx_lock_read()` / `ftx_lock_write()` and are automatically released
on `ftx_done()` or `ftx_fail()`.

**Rule:** Never start an FTX transaction while holding any lock at
level 10 or above (this would block the recovery path which needs to
acquire the same locks).

---

## 10. Differences from UFS/FFS

Reviewers familiar with NetBSD's UFS/FFS should note these material
differences:

### 10.1 No Inodes

UFS has a fixed inode table per filesystem.  AdvFS has no inodes.
Files are identified by tags; their attributes (size, timestamps, mode)
are stored in `BSR_ATTR` records in the BMT, not in a pre-allocated
inode array.  This means:

- No fixed upper bound on the number of files (subject to space).
- File creation requires BMT mcell allocation (a logged operation),
  not just an inode table write.
- `stat(2)` `st_ino` is `tag.num`, not an inode index.

### 10.2 Multi-Volume by Design

UFS requires a separate GEOM / ccd / vinum layer for multi-disk
configurations.  AdvFS natively spans multiple volumes within a single
domain.  The allocator distributes extents across volumes; the SBM and
BMT are per-volume but the tag directory is per-fileset (not per-volume).

### 10.3 Transactional Metadata (No fsck Required on Clean Shutdown)

FFS writes metadata directly to disk; fsck reconstructs consistency
after a crash by scanning the entire filesystem.  AdvFS uses
write-ahead logging with operational redo/undo agents.  On a cleanly
unmounted V4 domain crash recovery still runs but is fast (only the
tail of the log needs to be replayed).  A full fsck equivalent
(`fsck_advfs`) exists for checking on-disk consistency but is not
required for normal crash recovery.

### 10.4 Clones (Snapshot) Integrated Into the Filesystem

FFS snapshots (UFS2) are implemented as special files within the
filesystem.  AdvFS clones are a first-class concept at the fileset
level: `bs_bfs_clone()` creates a shadow fileset that inherits all
extent maps from the original and triggers copy-on-write on first
write.  The clone lives in the same domain and shares pages with the
original until modified.

### 10.5 Fragment File for Small Files

Files smaller than one page (8 KiB) are packed into **fragment groups**
within a shared fragment bitfile (`fragBfAp`).  Each group is 16 pages;
slots within a group are 1 KiB each, so a 3 KiB file occupies 3 slots.
The fragment bitfile is per-fileset.  This is analogous to FFS block
fragmentation but implemented entirely in userspace-visible structures.

### 10.6 Bitfile-Set Directory (`.tags`)

Each domain has a special pseudo-directory accessible as `.tags` within
a mounted fileset.  It exposes all bitfiles (including reserved system
files) by their tag number.  This is used by administrative tools
(`advfsdb`) and was also used by the CFS cluster layer.  UFS has no
equivalent (debugfs for ext2/4 is the closest analogy).

### 10.7 Transaction System vs `softdep`

FFS with `softdep` uses a dependency-tracking system to order metadata
writes without a log.  AdvFS uses an explicit write-ahead log with
nested transactions.  FTX provides stronger guarantees (full
atomicity, not just ordering) at the cost of more complex recovery
agents and a bounded log-space requirement.

---

## Appendix: Key Source Files

```
msfs/bs_domain.h      domainT, ftxTblDT, vdDescT, domain state machine
msfs/bs_access.h      bfAccessT, actRangeT, flushWaiterT
msfs/bs_bmt.h         BMT iteration, mcell allocation/record API
msfs/bs_bitfile_sets.h bfSetT, clone support, fragment management
msfs/bs_tagdir.h      tagdir_alloc_tag, tagdir_lookup, tag macros
msfs/ftx_public.h     ftx_start/done/fail, agent registration, FTX_*
msfs/ftx_privates.h   ftxStateT, recovery pass constants, pin table
msfs/ms_logger.h      logDescT, lgr_open/writev/read/flush
msfs/bs_ods.h         on-disk struct definitions (OG, Tru64 names)
msfs/bs_public.h      bfTagT, bfMCIdT, bsVdStatesT, primitive types
osf/msfs_vfsops.c     VFS ops, fileSetNodeT, domain→mount mapping
osf/msfs_vnops.c      vnode ops, bfNode, fsContext, bf_get()
osf/msfs_misc.c       bf_get(), vnode_fscontext_allocate()
osf/msfs_lookup.c     directory name lookup
include/advfs/ods.h   extracted port headers (NetBSD names, packed)
include/advfs/ods_validate.h  per-struct validation functions
```
