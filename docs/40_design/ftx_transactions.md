# FTX Transaction System — Design Document

**Audience:** Kernel developers implementing AdvFS crash recovery on NetBSD.
**Sources:** [`ftx_public.h`](../../src/sys/external/gpl2/msfs/dist/msfs/ftx_public.h),
[`ftx_privates.h`](../../src/sys/external/gpl2/msfs/dist/msfs/ftx_privates.h),
[`ftx_agents.h`](../../src/sys/external/gpl2/msfs/dist/msfs/ftx_agents.h),
[`ms_logger.h`](../../src/sys/external/gpl2/msfs/dist/msfs/ms_logger.h),
[`bs_ods.h`](../../src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h),
[`bs_domain.h`](../../src/sys/external/gpl2/msfs/dist/msfs/bs_domain.h)

---

## 1. FTX Overview

FTX (Fault Tolerant Transaction) is the crash-consistency mechanism for AdvFS.
Every modification to on-disk metadata — BMT mcell writes, extent map changes,
storage bitmap updates, tag directory entries, directory entries — must be wrapped
in an FTX.  FTX provides:

- **Atomicity:** a set of on-disk changes either all survive a crash or all roll back.
- **Durability:** once `ftx_done` returns for a root transaction, the changes are
  logged and will be replayed on recovery.
- **Ordering:** the log sequence number (LSN) mechanism enforces write-ahead
  logging.  No dirty metadata page is allowed to reach disk before the log record
  that describes that modification has been flushed.

AdvFS uses a **redo + operational-undo** log, not a traditional undo/redo log.
The vast majority of operations use *operational redo* (the log records a
compact logical description of what to redo) combined with *operational undo*
(a compact logical description of what to undo if the parent transaction fails).
Full before-image record undo is also supported for operations that may fail
after pinning a page (see `rbf_pin_record`).

The log lives in a reserved bitfile inside the domain (tag: the log tag stored
in the domain's volume attributes).  The log is a circular structure of 8 KiB
pages (`logPgT`, `bs_ods.h:998`).  The default log size is 512 pages
(`BS_DEF_LOG_PGS`, `ms_logger.h:43`), minimum 512 pages.

FTX is not the same as journaling in the ext3/ext4 sense: AdvFS never writes
data blocks to the log.  Only metadata changes are logged.

---

## 2. Transaction Begin / End / Fail Lifecycle

### 2.1 Starting a Transaction

```
ftxHT ftxH;
FTX_START_N(agentId, &ftxH, parentFtxH, dmnP, page_reservation);
```

All callers must use the `FTX_START_*` family of macros (`ftx_public.h:238`).
These macro variants select the right prototype depending on whether
`FTX_PROFILING` and `ADVFS_DEBUG` are defined; in production they expand to
`_ftx_start_i(...)`.

Key parameters:
- `parentFtxH`: if `FtxNilFtxH`, this creates a new *root* transaction.
  Otherwise it creates a *child* (sub-transaction) nested under the parent.
- `page_reservation`: the number of buffer cache pages this ftx guarantees it
  will be able to pin.  Reservations prevent deadlock between concurrent
  transactions competing for buffer slots.
- `atomicRPass`: the recovery pass on which this ftx must be made atomic.
  `FINAL_PASS` (0) means no special requirement.  `META_PASS` (1) and
  `META_META_PASS` (3) are used for metadata-of-metadata operations (RBMT
  allocation, log switch).  `DATA_PASS` (2) is for user data.
  (`ftx_public.h:211`, `ftx_privates.h:49`)
- `flag`: `FTX_EXC` (0x01) starts an exclusive transaction — no other
  transaction may run concurrently in the domain.  `FTX_NOWAIT` (0x04)
  returns an error instead of blocking when no slot is available.

Transactions are assigned a slot in the per-domain **transaction table**
(`ftxTblDT`, `bs_domain.h:85`).  The table has `FTX_DEF_RR_SLOTS` (30) round-
robin slots.  Root transactions are allocated round-robin, strictly in order; the
oldest slot must complete before the ring wraps.  This bounds the log span
covered by in-flight transactions and prevents log-full conditions.

The `ftxStateT` structure (`ftx_privates.h:257`) holds all per-transaction state:
- `firstLogRecAddr` / `undoBackLink` / `lastLogRec`: log addressing for this
  transaction's chain of done records.
- `currLvl`: the nesting depth.  Maximum nesting depth is `FTX_MX_NEST` = 11.
  The deepest real-world tree observed in the source (creating a file that
  triggers BMT extension) is exactly 11 (`ftx_privates.h:196`).
- `cLvl[FTX_MX_NEST]`: per-level state (`perlvlT`), including pinned page
  tables, lock lists, and done-mode flags.
- `pinTbl[FTX_TOTAL_PINS]`: up to 10 pinned pages across all levels.
- `rootDoneRecs`: buffered root-done records (written to log at root commit).
- `lrh`: the done log record header (`ftxDoneLRT`) serialised into the log.

The `ftxHT` handle (`bs_public.h:263`) is a light struct: a pointer to the
domain (`dmnP`), a 16-bit index into the slot table (`hndl`), and an 8-bit
level number.  It is value-copied freely; the `FTX_EQ` macro compares all three
fields.

### 2.2 Committing a Transaction: ftx_done

```c
ftx_done_u(ftxH, agentId, sizeof(undoRec), &undoRec);        /* undo only */
ftx_done_urdr(ftxH, agentId, undoSz, &undo,
              rootDnSz, &rootDn, redoSz, &redo);               /* all three */
ftx_done_n(ftxH, agentId);                                     /* no ops */
```

`ftx_done` (and its convenience variants) commits the current *leaf* ftx.  It:

1. Assembles the done log record.  The record header is `ftxDoneLRT`
   (`ftx_privates.h:78`):

```
Field            Type            Description
---------------  --------------  -------------------------------------------
type             ftxLRTypeT      ftxDoneLR (= 1) for done records
level            int8            nesting level of this ftx node
atomicRPass      uint8           atomic recovery pass
member           int16           sibling index within this level
ftxId            ftxIdT          globally unique transaction id (uint32)
bfDmnId          bfDomainIdT     domain identity (guards against stale replays)
crashRedo        logRecAddrT     crash redo start address for this sub-tree
agentId          ftxAgentIdT     which agent owns this ftx node
contOrUndoRBcnt  uint32          byte count of continuation or undo record
rootDRBcnt       uint32          byte count of root-done record
opRedoRBcnt      uint32          byte count of operational redo record
```

   Immediately following the header in the log record are, in order:
   the undo/continuation record (if any), the root-done record (if any),
   and the redo record (if any).

2. For non-root ftxs: releases consistency locks (`perlvlT.lkList`), returns
   pinned pages to the buffer cache (marking them dirty), and pops the level.

3. For root ftxs: calls `lgr_writev_ftx` (`ftx_privates.h:409`) to write the
   done record to the log.  This is the point of durability.  The write mode
   (`LW_SYNC` or `LW_ASYNC`) is controlled by `ftxDoneModeT`:
   - `FTXDONE_NORMAL`: async log write (default).
   - `FTXDONE_LOGSYNC`: synchronous log write; `ftx_done` does not return until
     the log page is on disk.  Used for `fsync`, quota operations, and wherever
     the caller needs POSIX durability semantics.
   - `FTXDONE_SKIP_SUBFTX_UNDO`: instructs recovery to skip undoing child
     transactions of this node.

   After the log write, all dirty pinned pages may be released to the buffer
   cache for eventual writeback (they are already marked dirty; the LSN written
   to the log record is their write-ahead guard).

`ftx_done` **cannot fail** (`ftx_public.h:357`).  If it cannot write the log
it panics the system.

### 2.3 Failing a Transaction: ftx_fail

```c
ftx_fail(ftxH);
```

`ftx_fail` rolls back the current leaf ftx by invoking operational undo
callbacks registered via `ftx_done` at each completed child level, walking the
per-level undo record list.  After all undo callbacks return, pinned pages are
released unmodified (or restored to their before-image if `rbf_pin_record` was
used).  Locks in `perlvlT.lkList` are released.

Any redo records that had been prepared for this ftx are discarded.  No log
record is written for a failed leaf ftx; the parent cannot have committed yet.

`ftx_quit` is the variant for aborting a root ftx that has not yet called any
`ftx_done` at leaf level — it releases the slot without writing to the log.

---

## 3. Log Record Types and Their Semantics

The log contains a single record type: the done record (`ftxDoneLRT`, type
`ftxDoneLR`).  `ftxNilLR` (0) is used as a sentinel (`ftx_privates.h:76`).

Each done record describes one level of one transaction tree.  A complex
nested transaction (e.g., a 4-level create) produces one done record per level,
all linked together via the `undoBackLink` chain in `ftxStateT`.

### 3.1 Record Image Undo/Redo

Two complementary mechanisms handle page-level changes:

**`ftxRecRedoT` + `ftxRecXT`** (`ftx_privates.h:92`):

```
Field     Type      Description
--------  --------  ------------------------------------------
bfsTag    bfTagT    bitfile-set tag
tag       bfTagT    bitfile tag (identifies the metadata file)
page      uint32    page number within the bitfile
numXtnts  uint32    number of record extents on this page
```

Followed by `numXtnts` extents of type `ftxRecXT`:

```
Field   Type    Description
------  ------  -----------------------------------------------
pgBoff  uint32  byte offset of record within the page
bcnt    uint32  byte count of the record
```

After each `ftxRecXT` comes `bcnt` bytes of the record's after-image.
This is the **record-image redo** payload: during replay, recovery reads the
after-image from the log and writes it back to the named page at the named
offset.

`rbf_pin_record` (`ftx_public.h:626`) is called before modifying any byte in
a pinned page.  It saves a before-image in memory and registers the record
extent in `lvlPinTblT`.  At `ftx_done` time, `addone_recredo`
(`ftx_privates.h:347`) encodes the after-image into the log record vector.

### 3.2 Operational Undo and Redo

Operational records are opaque blobs whose interpretation is delegated to the
agent.  They are embedded in the done record after the `ftxDoneLRT` header.

- **Undo record** (`contOrUndoRBcnt` bytes): passed to `undoOpX` if the parent
  fails or crash recovery rolls back this node.
- **Redo record** (`opRedoRBcnt` bytes): passed to `redoOpX` during crash
  recovery's redo phase.
- **Root-done record** (`rootDRBcnt` bytes): passed to `rootDnOpX` only if the
  root transaction commits.  Deferred actions (e.g., freeing a deleted
  bitfile's storage after commit) are encoded here.

### 3.3 Continuation Records

`ftx_set_continuation` (`ftx_public.h:466`) attaches a continuation record
(max `FTX_MAX_CONT_REC_BSZ` = 96 bytes) to the current ftx.  If recovery
encounters a continuation record at the end of redo, it calls `contOpX` to
restart the interrupted multi-step operation from a checkpoint.  This is used
by long-running operations that cannot be expressed as a single atomic log
record (e.g., freeing a large extent map).

---

## 4. Redo vs Undo: What Is Logged and What Is Not

### Redo

AdvFS uses **redo-only for metadata**.  When a root transaction commits, its
log record (including embedded per-level records) contains enough information
to reconstruct every metadata change:

- For operations using record-image redo: the after-image bytes are in the log.
- For operations using operational redo: the redo callback recreates the change
  from the compact opaque record.

User data (file content pages) is **never** redo-logged.  On crash, unflushed
dirty data pages are simply lost — the file appears with a hole or truncated,
exactly as POSIX allows for data not explicitly `fsync`'d.

### Undo

Undo is **operational** (logical), not physical.  When a nested `ftx_done`
commits, it releases its consistency locks.  The before-image of locked
structures is no longer accessible.  If the parent subsequently calls
`ftx_fail`, the undo callback recreates the inverse of the committed child
action logically (e.g., "unlink the mcell I just linked").

Physical before-image undo (via `rbf_pin_record`) is used only when an ftx
holds a pinned page *and* may call `ftx_fail` *after* modifying that page.
In this case the before-image is kept in the `ftxPinTblT` and is written
back to the page on `ftx_fail`.  This path is uncommon; most callers structure
their code so that all modifications happen after the last possible failure
point (`FTX_NO_FAIL` mode).

### What Is Not Logged

- Free space bitmap (SBM) allocations may be re-derived from the extent maps
  during `fsck` if the bitmap is lost; however they are logged operationally
  via `FTA_BS_SBM_ALLOC_BITS_V1` and `FTA_BS_SBM_DEALLOC_BITS_V1`.
- In-memory access structure state (`bfAccessT`): rebuilt on open.
- vnode state: rebuilt on mount.
- File data pages.

---

## 5. Agent Callbacks: Registration and Dispatch

### 5.1 Registration

Each subsystem registers with FTX at initialisation time:

```c
ftx_register_agent_n2(
    ftxAgentIdT agentId,   /* enum from ftx_agents.h */
    opxT *undoOpX,         /* undo callback; NULL if none */
    opxT *rootDnOpX,       /* root-done callback; NULL if none */
    opxT *redoOpX,         /* redo callback; NULL if none */
    opxT *contOpX          /* continuation callback; NULL if none */
);
```

Older registrations used `ftx_register_agent_n` (no continuation) or
`ftx_register_agent` (undo + root-done only).  All three are present in the
source; the NetBSD port must preserve all three for compatibility with existing
log records.

Registered agents are stored in a global table of `ftxAgentT`
(`ftx_privates.h:114`):

```
Field      Type           Description
---------  -------------  ----------------------------------
id         ftxAgentIdT    numeric agent identifier
undoOpX    opxT *         undo callback pointer
rootDnOpX  opxT *         root-done callback pointer
redoOpX    opxT *         redo callback pointer
contOpX    opxT *         continuation callback pointer
```

### 5.2 Agent Identifiers

All 156 agent identifiers are defined in `ftx_agents.h` as the `ftxAgentIdT`
enum, from `FTA_NULL` (0) to `FTA_SS_DMN_DATA_WRITE` (155), with
`FTX_MAX_AGENTS` = 156.

The enum values are **on-disk constants**.  They appear in every `ftxDoneLRT`
written to the log.  They must never be renumbered.  The NetBSD port must
register all agents whose IDs may appear in a log written by Tru64 AdvFS or
the HP-UX port, or leave them registered as no-ops if the corresponding
subsystem is not being ported.

Key agents for Stage A (what must be implemented vs. deferred — see §8):

```
ID   Constant                      Subsystem        Must implement
---  ----------------------------  ---------------  --------------
5    FTA_BS_BMT_PUT_REC_V1         BMT              yes
6    FTA_BS_BMT_FREE_MCELL_V1      BMT              yes
7    FTA_BS_BMT_ALLOC_MCELL_V1     BMT              yes
8    FTA_BS_BMT_ALLOC_LINK_MCELL_V1 BMT             yes
9    FTA_BS_BMT_LINK_MCELLS_V1     BMT              yes
10   FTA_BS_BMT_UNLINK_MCELLS_V1   BMT              yes
11   FTA_BS_BF_CREATE_V1           bitfile create   yes
13   FTA_BS_DEL_DELETE_V1          bitfile delete   yes
14   FTA_BS_DEL_DEFERRED_V1        deferred delete  yes
16-22 FTA_BS_XTNT_*               extent maps      yes
33   FTA_BS_SBM_ALLOC_BITS_V1     storage bitmap   yes
34   FTA_BS_STG_ADD_V1             storage mgmt     yes
35   FTA_BS_STG_REMOVE_V1          storage mgmt     yes
36   FTA_BS_SBM_DEALLOC_BITS_V1   storage bitmap   yes
40   FTA_BS_TAG_WRITE_V1           tag directory    yes
41   FTA_BS_TAG_EXTEND_TAGDIR_V1   tag directory    yes
43   FTA_FS_REMOVE_V1              fs layer         yes
44   FTA_FS_UPDATE_V1              fs layer         yes
45   FTA_FS_CREATE_V1              fs layer         yes
46   FTA_FS_INSERT_V1              fs layer         yes
47   FTA_FS_LINK_V1                fs layer         yes
48   FTA_FS_RENAME_V1              fs layer         yes
75   FTA_BS_RBMT_ALLOC_MCELL_V1   RBMT             yes
77   FTA_BS_BMT_EXTEND_V1          BMT extend       yes
78   FTA_BS_RBMT_EXTEND_V1         RBMT extend      yes
111  FTA_LGR_SWITCH_VOL            log switch       yes
117  FTA_FTX_CHECKPOINT_LOG        log checkpoint   yes
151  FTA_IDX_UNDO_V1               dir index        deferred (Stage B)
24-30 FTA_BS_MIG_*                migration        deferred
31-32 FTA_BS_SHA_*                 shadow/clone     deferred
38-39 FTA_BS_STR_*                 striping         deferred
```

### 5.3 Callback Signature

```c
typedef void opxT(
    ftxHT ftxH,     /* ftx handle; only ftbs_pinpg may be called with this */
    int opRecSz,    /* size in bytes of the opaque record */
    void *opRec     /* pointer to the opaque record */
);
```

`opxT` callbacks **must not fail** (`ftx_public.h:136`).  They may only call
`ftbs_pinpg` (the recovery-time variant of `rbf_pinpg`).  The bitfile and
domain handles in the ftxH are invalid during recovery; the callback must
locate metadata via the tag and page number embedded in its opaque record.

---

## 6. Log Sequence Numbers and Ordering Guarantees

### 6.1 LSN Structure

```c
typedef struct {
    uint32T num;    /* sequence number, wraps at LSN_MAX = 0xfffffffe */
} lsnT;             /* bs_public.h:422 */
```

`LSN_MIN` = `LSN_INCR_AMT` (1), `LSN_MAX` = 0xfffffffe.  Zero and 0xffffffff
are reserved as nil/invalid.

`logRecAddrT` (`bs_public.h:460`) is a triple:

```
Field   Type     Description
------  -------  ------------------------------------------
page    uint16   log page number (wraps with the circular log)
offset  uint16   word offset within the page's data[] array
lsn     lsnT     LSN of this record
```

The `RECADDR_EQ` macro compares all three fields.

### 6.2 Write-Ahead Logging Enforcement

Before any dirty metadata page may be written to disk, the log record covering
that page's modification must be durably on disk.  The mechanism:

1. When `rbf_pinpg` pins a page, the current log position (`nextRec`) is
   noted.
2. When `bs_unpinpg` releases the dirty page, the `wrtAhdLogAddr` parameter
   tells the buffer cache the log address up to which the log must be flushed
   before this page can be written.
3. The buffer cache calls `lgr_flush_sync(ldP, lsn)` if needed before writing
   the page.

The `logDescT` (`ms_logger.h:137`) tracks the write pointer (`nextRec`),
the oldest live log record (`firstRec`), and the flush state (`flushLsn`,
`flushing`).

### 6.3 Oldest FTX Log Address

`ftxTblDT.oldestFtxLa` (`bs_domain.h:96`, type `ftxCRLAT`) tracks the oldest
log address referenced by any in-flight transaction.  `ftx_set_oldestftxla` and
`ftx_get_oldestftxla` (`ftx_privates.h:433`, `444`) maintain this atomically
under the `FtxMutex`.  Log trimming (reclaiming circular log space) may only
advance the trim point up to this address.  `reset_oldest_lsn`
(`ftx_privates.h:338`) is called when a root transaction finishes to update the
oldest address.

### 6.4 LSN Comparison and Log Wrap

The log wraps when LSNs reach `LSN_MAX`.  Because the log is circular, raw
numeric comparison of LSNs is ambiguous near the wrap point.  The logger
provides:

```c
int lgr_lsn_lt(lsnT lsn1, lsnT lsn2, logDescT *ldP);
int lgr_lsn_gt(lsnT lsn1, lsnT lsn2, logDescT *ldP);
int lgr_seq_lt(lsnT lsn1, lsnT lsn2);   /* sequence-only; no wrap handling */
int lgr_seq_gt(lsnT lsn1, lsnT lsn2);
```

`lgr_lsn_lt` / `lgr_lsn_gt` use the `logDescT.quadLsn[2]` quadrant markers to
resolve ambiguity near the wrap point.  All crash recovery LSN comparisons must
use these functions, not raw arithmetic.

---

## 7. Crash Recovery Algorithm

Recovery runs at domain activation (`bs_dmn_activate`) before the domain is
exposed to VFS mounts.

### 7.1 Log Scan

1. `lgr_open` opens the log bitfile, walks the circular log to find the valid
   end-of-log (`lgr_get_last_rec`), and sets `logDescT.firstRec` and
   `logDescT.lastRec`.

2. Recovery opens a read stream (`lgr_read_open`) and scans *backward*
   from `lastRec` using `LR_BWD` mode until it reaches the trim point
   (the oldest log record that has not yet been subsumed by flushed metadata).

3. The scan collects all `ftxDoneLRT` records for root transactions whose dirty
   pages may not have reached disk (i.e., whose LSN > oldest dirty page LSN).
   Any root transaction with no done record in the log was in-flight at crash
   time and is implicitly aborted — its undo callbacks are invoked.

### 7.2 Recovery Passes

Recovery proceeds in three passes, executed in the order:

```
Pass 3 (META_META_PASS): RBMT, log bitfile, reserved metadata structures
Pass 1 (META_PASS):      BMT, extent maps, SBM, tag directory, domain/fileset attrs
Pass 2 (DATA_PASS):      user file data structures (frag file, quota, dir index)
```

The numeric values of `META_PASS` (1) and `DATA_PASS` (2) are on-disk constants
and must not change (`ftx_privates.h:51`).  `META_META_PASS` (3) was added
later; comparison macros `RECOV_PASS_LT` and `RECOV_PASS_LTE`
(`ftx_privates.h:62`) account for the non-monotonic ordering.

Within each pass:

1. **Redo phase:** scan forward through collected done records.  For each
   `ftxDoneLRT` whose `atomicRPass` matches the current pass, call `redoOpX`
   with the embedded redo record, then reapply any record-image redo extents
   (`ftxRecRedoT`) by writing the after-images back to the named pages.

2. **Undo phase (sub-tree undo):** after redo completes for a pass, find any
   ftx sub-trees whose `atomicRPass` matches the current pass but whose root
   did not commit in this pass.  Call `undoOpX` for each such node in reverse
   order (youngest to oldest) so that child undos precede parent undos.

The `FTXDONE_SKIP_SUBFTX_UNDO` done mode instructs recovery to skip this
sub-tree undo for a given node.

### 7.3 Root-Done Dispatch

After all passes complete and the domain is in a consistent state, deferred
root-done callbacks are dispatched.  For each committed root transaction that
had `rootDRBcnt > 0`, `rootDnOpX` is called with the root-done record.
Root-done actions must be idempotent: they may be called multiple times if
crash occurs during root-done execution itself.

### 7.4 Continuation Records

If a done record contains a continuation record (`contOrUndoRBcnt > 0` and
the record is tagged as a continuation rather than undo — discriminated by
the ftx `type` field in memory), `contOpX` is called.  The continuation
restarts the interrupted long-running operation from the checkpoint.  The
operation must re-enter via `FTX_START_*` and write its own final done record.

### 7.5 Log Trim

After recovery, log trimming reclaims pages from the tail of the circular
buffer.  The trim point advances to `ftxTblDT.logTrimLsn`.  `lgr_close`
writes the new trim point into the domain's volume attributes before
deactivation.

---

## 8. Implications for the NetBSD Port

This section defines what must be implemented for Stage A (read-write, legacy
ODS format) versus what can be deferred.

### 8.1 Must Implement (Stage A Blockers)

**FTX core (`ftx_routines.c`, `ftx_recovery.c`):**
- `ftx_init`, `_ftx_start_i`, `ftx_done` (all variants), `ftx_fail`,
  `ftx_quit`, `ftx_set_continuation`, `ftx_special_done_mode`
- `rbf_pinpg`, `rbf_pin_record`, `rbf_deref_page`
- `rbf_create`, `rbf_delete`, `rbf_add_stg`
- `newftx`, `ftx_free`, `ftx_free_2`, `reset_oldest_lsn`
- `log_donerec_nunpin`, `addone_recredo`, `lgr_writev_ftx`
- `ftx_set_firstla`, `ftx_set_oldestftxla`, `ftx_get_oldestftxla`
- `do_ftx_continuations`
- The `ftxTblDT` round-robin allocator, condition variables for slot waiters
  and exclusive-ftx waiters

**Logger (`ms_logger.c`):**
- `lgr_open`, `lgr_close`, `lgr_flush`, `lgr_flush_sync`, `lgr_flush_start`
- `lgr_writev`, `lgr_read_open`, `lgr_read`, `lgr_read_close`
- `lgr_get_last_rec`, `lgr_get_first_rec`
- `lgr_lsn_lt`, `lgr_lsn_gt`, `lgr_seq_lt`, `lgr_seq_gt`
- `lgr_switch_vol` (needed for `FTA_LGR_SWITCH_VOL` log replay)
- The circular page safety mechanism (`lgr_make_pg_safe` / `lgr_restore_pg`)
  that overwrites block boundaries with the page LSN to detect partial writes

**Recovery:**
- All three passes in the correct order (META_META → META → DATA)
- `RECOV_PASS_LT` / `RECOV_PASS_LTE` macro semantics
- Sub-tree undo for failed nested transactions
- Root-done dispatch
- Continuation record replay
- Agent registration table (`ftx_register_agent_n2` and the two older variants)

**Agents:** all agents in the "must implement" column of §5.3.

**Synchronisation:**
- `FtxMutex` (global mutex serialising slot allocation, LSN updates, log trim)
- `ftxLkT` transactions locks (`ftx_lock_init`, `ftx_lock_write`,
  `ftx_lock_read`, `ftx_add_lock`, `ftx_unlock`, `release_ftx_locks`)
- `stateLkT` / `ftx_set_state` for access structure state transitions

**NetBSD-specific adaptations:**
- Replace Tru64 `kmutex_t` / `kcondvar_t` / `krwlock_t` with NetBSD
  `kmutex_t` / `kcondvar_t` / `krwlock_t` (names are the same but internal
  structure differs; do not copy Tru64 initialisation calls).
- Replace `struct thread *thd` in `ftxStateT` with `struct lwp *` (NetBSD
  uses LWPs, not threads).
- `bs_unpinpg`'s write-ahead log flush must integrate with NetBSD's
  `genfs_putpages` / `uvmpager` write path.
- The CFS XID machinery (`xidInfoT`, `xidRecoveryT`, `CFS_XID`) is CFS-cluster
  code and must be stripped entirely; the `xid` parameter to `_ftx_start_i`
  must be accepted but treated as zero / ignored.

### 8.2 Defer to Stage B or Later

The following can be left as stubs that return `ENOTSUP` or are simply
not registered, for Stage A:

| Feature                          | Agent IDs            | Reason to defer      |
|----------------------------------|----------------------|----------------------|
| Storage migration (`bs_mig_*`)   | 24–30, 110, 124      | Not needed for r/w   |
| Shadow / COW clone files         | 31–32, 68–69, 73–74  | No clone support     |
| Striping (`bs_str_*`)            | 38–39, 112–114       | Not in ODS legacy    |
| Directory index (`FTA_IDX_*`)    | 151                  | B-tree index; large  |
| Quota on/off / full quota ops    | 49, 97, 119, 130–133 | Post-mount feature   |
| Frag file management             | 86, 115, 134, 143–144| Frag reuse; deferred |
| Smart storage (`FTA_SS_*`)       | 155                  | Tru64-specific       |
| Data-logging write               | 148                  | Not in legacy ODS    |

Agents that are deferred must still be **registered** (via
`ftx_register_agent_n2` with NULL callbacks) so that recovery does not panic
on a log record referencing them.  A NULL undo/redo callback is treated as a
no-op during replay.

### 8.3 Log Compatibility

Logs written by Tru64 AdvFS ODS version 3 or 4 must be replayable by the
NetBSD port without reformatting.  This means:

- `ftxDoneLRT`, `ftxRecRedoT`, `ftxRecXT`, `logPgHdrT`, `logPgTrlrT`,
  `logPgT` must be ABI-identical to the Tru64 definitions (same field order,
  same sizes, little-endian).
- `ftxAgentIdT` enum values must never be renumbered.
- The three recovery passes must execute in the documented order even if
  `META_META_PASS` is numerically 3 (higher than `DATA_PASS` = 2).
- `lgr_restore_pg` must undo the `lgr_make_pg_safe` LSN stamp before
  interpreting any log page; a page written with the stamp but not restored is
  unreadable.

### 8.4 Not Porting

- **CFS cluster transactions** (`xidInfoT`, `xidRecoveryT`, `CFS_XID`,
  `cfs_check_for_pfs_commit`): remove entirely.  The `xid` argument in
  `_ftx_start_i` becomes dead code; keep the parameter signature for source
  compatibility but ignore the value.
- **FTX_PROFILING** build variant: not needed; define away the macros.
- **ADVFS_FTX_TRACE** trace buffer in `ftxStateT`: useful for debugging but
  not required; build with it disabled initially.

---

## Appendix A: Key Constants Summary

```
Constant               Value   Source
---------------------  ------  ----------------------------------
FTX_MX_NEST            11      ftx_privates.h: max nesting depth
FTX_TOTAL_PINS         10      ftx_privates.h: max pinned pages
FTX_MX_PINP            7       ftx_privates.h: max pinned pages per level
FTX_MX_PINR            7       ftx_privates.h: max pinned records per page
FTX_RD_BFRSZ           100     ftx_privates.h: root-done record buffer (longs)
FTX_MAX_CONT_REC_BSZ   96      ftx_privates.h: max continuation record bytes
FTX_DEF_RR_SLOTS       30      bs_domain.h: transaction table round-robin slots
FTX_MAX_FTXH           100     bs_domain.h: max concurrent ftx handles
FTX_MAX_AGENTS         156     ftx_agents.h: number of registered agents
FINAL_PASS             0       ftx_public.h / ftx_privates.h
META_PASS              1       on-disk constant; do not change
DATA_PASS              2       on-disk constant; do not change
META_META_PASS         3       ftx_privates.h
BS_DEF_LOG_PGS         512     ms_logger.h: default log size (pages)
BS_MIN_LOG_PGS         512     ms_logger.h: minimum log size (pages)
MAX_RD_PGS             32      ms_logger.h: max concurrent log read streams
LSN_MIN                1       bs_public.h
LSN_MAX                0xfffffffe  bs_public.h
```

## Appendix B: Data Structure Relationships

```
ftxTblDT (per-domain, in domainT)
  |
  +-- tablep[] ftxSlotT[FTX_DEF_RR_SLOTS]
        |
        +-- ftxp* -> ftxStateT
              |-- lrh: ftxDoneLRT       (log record header, written to log)
              |-- cLvl[]: perlvlT       (per-level state, max FTX_MX_NEST=11)
              |     |-- lvlPinTbl[]: lvlPinTblT  (pinned record extents)
              |     \-- lkList: ftxLkT* (released at ftx_done per level)
              |-- pinTbl[]: ftxPinTblT  (pinned page handles, max FTX_TOTAL_PINS=10)
              \-- rootDoneRecs[]        (buffered root-done records)

logDescT (per-domain)
  |-- nextRec: logRecAddrT    (where next record will be written)
  |-- firstRec: logRecAddrT   (oldest live record)
  |-- lastRec: logRecAddrT    (last written record)
  |-- wrtPgD: wtPgDescT*      (current write page)
  \-- rdPgD[]: rdPgDescT*     (open read streams, max MAX_RD_PGS=32)

logPgT (on-disk, 8192 bytes)
  |-- hdr: logPgHdrT
  |     |-- thisPageLSN: lsnT
  |     |-- pgSafe: uint16    (page was written with lgr_make_pg_safe)
  |     |-- curLastRec: int16 (word offset of last record)
  |     \-- firstLogRec: logRecAddrT
  |-- data[DATA_WORDS_PG]: uint32[]  (log records; cast to ftxDoneLRT etc.)
  \-- trlr: logPgTrlrT
        \-- lsnOverwriteVal[ADVFS_PGSZ_IN_BLKS-1]: lsnT[]
```

## Appendix C: Agent Table — Must-Implement Subset (for Recovery Stubs)

Agents not listed below may be registered with all-NULL callbacks for Stage A.
At minimum, the following agents need non-NULL `undoOpX` and/or `redoOpX`
for correct crash recovery of a read-write Stage A filesystem:

```
FTA_BS_BMT_PUT_REC_V1, FTA_BS_BMT_FREE_MCELL_V1, FTA_BS_BMT_ALLOC_MCELL_V1,
FTA_BS_BMT_ALLOC_LINK_MCELL_V1, FTA_BS_BMT_LINK_MCELLS_V1,
FTA_BS_BMT_UNLINK_MCELLS_V1, FTA_BS_BF_CREATE_V1, FTA_BS_CRE_MCELL_V1,
FTA_BS_DEL_DELETE_V1, FTA_BS_DEL_DEFERRED_V1, FTA_BS_BMT_FREE_BF_MCELLS_V1,
FTA_BS_XTNT_UPD_MCELL_CNT_V1, FTA_BS_XTNT_UPD_REC_V1, FTA_BS_XTNT_CRE_REC,
FTA_BS_XTNT_CRE_XTRA_REC_V1, FTA_BS_XTNT_INSERT_CHAIN_V1,
FTA_BS_XTNT_REMOVE_CHAIN_V1, FTA_BS_SBM_ALLOC_BITS_V1, FTA_BS_STG_ADD_V1,
FTA_BS_STG_REMOVE_V1, FTA_BS_SBM_DEALLOC_BITS_V1, FTA_BS_TAG_WRITE_V1,
FTA_BS_TAG_EXTEND_TAGDIR_V1, FTA_BS_TAG_PATCH_FREELIST_V1,
FTA_FS_REMOVE_V1, FTA_FS_UPDATE_V1, FTA_FS_CREATE_V1, FTA_FS_INSERT_V1,
FTA_FS_LINK_V1, FTA_FS_RENAME_V1,
FTA_BS_RBMT_ALLOC_MCELL_V1, FTA_BS_BMT_UPDATE_REC_V1, FTA_BS_BMT_EXTEND_V1,
FTA_BS_RBMT_EXTEND_V1, FTA_BS_DEL_ADD_LIST_V1, FTA_BS_DEL_REM_LIST_V1,
FTA_BS_DEL_FREE_PRIMARY_MCELL_V1, FTA_BS_DEL_FREE_MCELL_CHAIN_V1,
FTA_BS_DEL_FTX_START_V1, FTA_BS_SET_NEXT_TAG_V1,
FTA_FS_CREATE_1, FTA_FS_CREATE_2, FTA_FS_DIR_INIT_1,
FTA_OSF_SETATTR_1, FTA_OSF_FSYNC_V1, FTA_OSF_REMOVE_V1, FTA_OSF_LINK_V1,
FTA_OSF_RENAME_V1, FTA_OSF_RMDIR_V1, FTA_LGR_SWITCH_VOL,
FTA_FTX_CHECKPOINT_LOG, FTA_BS_BMT_CREATE_REC,
FTA_BS_SWITCH_ROOT_TAGDIR_V1, FTA_BS_TAG_SWITCH_ROOT_TAGDIR_V1,
FTA_TAG_TO_FREELIST, FTA_BS_DEL_TRUNCATE_DDL
```

---

## Appendix D: Linux Kernel Module FTX Implementation (Stage 11)

*Added 2026-04-10. Source: `sys/advfs_linux/advfs_ftx.c`,
`sys/advfs_linux/advfs_internal.h`. Verified against commits through R6
review round (kernel/fix-enospc-cascade).*

The Tru64 FTX design (above) was simplified for the Linux kernel module.
This appendix documents the **current** in-memory transaction engine.

### Configuration Constants

```
Constant         Value   Source (advfs_internal.h)
---------------  ------  ---------------------------
FTX_MAX_SLOTS    32      Max concurrent transactions
FTX_MX_NEST      6       Max nesting depth (Tru64: 11)
FTX_MAX_PINS     16      Max pinned buffer_heads per txn (Tru64: 10)
FTX_MAX_RECORDS  32      Max redo/undo records per txn
```

### Core Data Structures

```c
struct advfs_ftx_slot {
    uint32_t slot_id;          /* 0-based slot index */
    uint32_t txn_id;           /* globally unique txn ID (monotone) */
    bool active;               /* true while transaction in progress */
    uint32_t cur_level;        /* current nesting level (0 = root) */
    uint32_t open_children;    /* count of active child transactions */

    struct advfs_ftx_pin pins[FTX_MAX_PINS];
    uint32_t nr_pins;

    struct advfs_ftx_rec records[FTX_MAX_RECORDS];
    uint32_t nr_records;

    /* Root-done callback (dispatched AFTER commit, outside any lock) */
    void *rootdone_data;
    uint32_t rootdone_len;
    uint32_t rootdone_agent_id;
};

struct advfs_ftx_handle {
    struct advfs_ftx_slot *slot;   /* shared between parent and children */
    uint32_t level;                /* this handle's nesting level */
};
```

### Transaction Lifecycle

```
                        ┌─────────────────────────────────────────────┐
                        │  advfs_ftx_start(FTX_NILH, &root_handle)   │
                        │  → ftx_lock → alloc_slot → ftx_unlock      │
                        │  → handle.level = 0                         │
                        └─────────────┬───────────────────────────────┘
                                      │
                       ┌──────────────▼──────────────┐
                       │  advfs_ftx_pin_page(bdev, blk) │
                       │  → __bread → slot.pins[nr++]   │
                       │  (dedup: same offset = same bh) │
                       └──────────────┬──────────────┘
                                      │
                       ┌──────────────▼──────────────┐
                       │  advfs_ftx_pin_buf(&handle, bh) │
                       │  → returns bh->b_data pointer   │
                       │  Caller modifies buffer in-place │
                       └──────────────┬──────────────┘
                                      │
                       ┌──────────────▼──────────────┐
                       │  advfs_ftx_mark_dirty(&handle, bh) │
                       │  → sets pin.dirty = true           │
                       └──────────────┬──────────────┘
                                      │
              ┌───────────────────────┼───────────────────────┐
              │                       │                       │
   ┌──────────▼──────────┐  ┌────────▼─────────┐  ┌─────────▼────────┐
   │ Child ftx_start      │  │ Root ftx_done    │  │ Root ftx_fail    │
   │ → reuses parent slot │  │ → buffer records │  │ → undo callbacks │
   │ → level = parent + 1 │  │ → log_commit     │  │   (reverse order)│
   │ → no slot allocation │  │ → mark_dirty bh  │  │ → release_pins   │
   └──────────┬──────────┘  │ → brelse all pins│  │   _clean (D1 fix)│
              │              │ → rootdone_fn    │  │ → free_records   │
   ┌──────────▼──────────┐  │ → free slot      │  │ → free slot      │
   │ Child ftx_done       │  └──────────────────┘  └──────────────────┘
   │ → buffer records     │
   │ → cur_level--        │
   │ → open_children--    │
   │ → return to parent   │
   │ (NO log write)       │
   └──────────────────────┘
```

### Key Semantics

**Child ftx_done** buffers its redo/undo records into the shared slot but
does NOT write to the log. Only root `ftx_done` triggers the atomic commit:

1. `advfs_log_commit_transaction()` holds `log_lock` for entire sequence
2. Write all redo records to log
3. Write all undo records to log
4. Write commit marker + flush to disk
5. Release `log_lock`
6. Mark dirty buffer_heads for writeback
7. Dispatch root-done callback (outside any lock)
8. Free records and slot

**Root ftx_fail** aborts the entire transaction tree:

1. Walk completed records in **reverse** order, calling each agent's
   `undo_fn` with the buffered undo record
2. Call `release_pins_clean()` — clears `BH_Uptodate` on all pinned
   buffer_heads before `brelse()` (R5 D1 fix: prevents stale buffer
   cache data after undo callbacks write via `io.write`)
3. Free records, free slot

**Pin deduplication:** `advfs_ftx_pin_page()` checks if the requested
`(bdev, block)` is already pinned in this slot. If so, returns the
existing `buffer_head`. This makes multiple `pin_page` calls for the same
BMT page idempotent — important for nested transactions that modify
different mcells on the same page.

### Agent Registration

Agents are registered at mount time in `advfs_super.c`:

```c
advfs_ftx_register_agent(&sbi->ftx, FTA_FS_UPDATE_V1,
    "FTA_FS_UPDATE_V1",
    fta_fs_update_redo, fta_fs_update_undo, NULL);
```

Key agents in the Linux module:

| Agent ID | Name | redo_fn | undo_fn | Used by |
|----------|------|---------|---------|---------|
| 5 | FTA_BS_BMT_FREE_MCELL_V1 | fta_bmt_free_mcell_redo | fta_bmt_free_mcell_undo | advfs_mcell_free |
| 7 | FTA_BS_BMT_ALLOC_MCELL_V1 | fta_bmt_alloc_mcell_redo | fta_bmt_alloc_mcell_undo | advfs_mcell_alloc |
| 17 | FTA_BS_XTNT_UPD_REC_V1 | fta_xtnt_upd_redo | fta_xtnt_upd_undo | advfs_write_inode |
| 33 | FTA_BS_SBM_ALLOC_BITS_V1 | fta_sbm_alloc_redo | fta_sbm_alloc_undo | advfs_extent_alloc_vol |
| 36 | FTA_BS_SBM_FREE_BITS_V1 | fta_sbm_free_redo | fta_sbm_free_undo | advfs_extent_free_vol |
| 40 | FTA_BS_TAG_WRITE_V1 | fta_tag_write_redo | fta_tag_write_undo | advfs_tag_alloc/free |
| 43 | FTA_FS_REMOVE_V1 | fta_fs_remove_redo | fta_fs_remove_undo | advfs_unlink |
| 44 | FTA_FS_UPDATE_V1 | fta_fs_update_redo | fta_fs_update_undo | advfs_write_inode |
| 50 | FTA_BS_VD_ADD_V1 | fta_vd_add_redo | fta_vd_add_undo | ioctl add_volume |

### R5/R6 Review Findings

**D1 (buffer cache coherence):** `release_pins_clean()` was added as part
of the R5 fix cycle. It calls `clear_buffer_uptodate(bh)` and
`clear_buffer_uptodate(bh2)` (for merged 8K pages) before `brelse()`.
This ensures the buffer cache does not retain stale data from an aborted
transaction whose undo callbacks wrote corrected data via `io.write`
(which bypasses the page cache).

**Undo dispatch debate:** R6 reviewers split on whether `ftx_fail` should
call undo callbacks at all. Logging Reviewer and Concurrency Engineer argue that undo writes
are redundant (on-disk state was never committed) and wasteful. Linux Maintainer
argues to keep undo dispatch as defense-in-depth until stress testing
confirms `clear_buffer_uptodate` is sufficient alone. Current code keeps
undo dispatch + `clear_buffer_uptodate`.

**Redo idempotency (M2):** The `fta_bmt_free_mcell_redo` check was
changed from fragile `tag.num == 0` to a three-field check:
`nextfreeMCId.cell == r->cell && nextfreeMCId.page == r->bmt_page &&
freeMcellCnt > r->prev_free_count`. All reviewers verified this is
semantically tighter.
