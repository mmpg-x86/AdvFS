# Code Review Checklist — AdvFS Reviewer Agent

Used by the dedicated code review agent when reading diffs. For each item: check
it, mark it, and cite the file:line if violated. This checklist is separate from
`agents/POLICEMAN.md` (process) — it covers code correctness, safety, and
kernel-readiness.

---

## 1. Memory Safety

### □ No unbounded stack allocations (no VLAs, no alloca)
**Why:** A VLA sized from an on-disk field can exhaust kernel stack (typically
4–8 KiB on NetBSD); `alloca` is similarly unbounded and not available in all
kernel configurations. Overflow silently corrupts adjacent stack frames.

**Example of violation:**
```c
uint32_t n = le32toh(rec->r_nentries);   /* from disk — untrusted */
advfs_tag_t tags[n];                      /* VLA: stack overflow if n is large */
```

---

### □ All read()/pread() return values checked — partial reads handled
**Why:** POSIX allows `read()` to return fewer bytes than requested. Treating a
partial read as complete leaves the buffer partially initialised; on an image
file the trailing bytes may be stale data from a previous read.

**Example of violation:**
```c
pread(fd, &hdr, sizeof(hdr), off);   /* return value ignored */
```

---

### □ No integer overflow in size calculations (blk * ADVFS_PGSZ etc)
**Why:** `uint32_t blk * ADVFS_PGSZ (8192)` overflows at blk ≥ 524288 (2 GiB).
The overflowed offset is silently used in `lseek`/`pread`, reading the wrong
block — or worse, wrapping into kernel address space in 32-bit builds.

**Example of violation:**
```c
off_t off = blkno * ADVFS_PGSZ;   /* blkno is uint32_t — wraps silently */
```
Correct: `off_t off = (off_t)blkno * ADVFS_PGSZ;`

---

### □ Buffer sizes verified before memcpy/memset
**Why:** A record length read from an mcell can be attacker-controlled. Copying
`rec->r_size` bytes without checking `r_size <= sizeof(buf)` overwrites memory
beyond the destination buffer.

**Example of violation:**
```c
memcpy(dst, src, le16toh(rec->r_size));   /* r_size from disk, unchecked */
```

---

### □ No pointer arithmetic past known bounds
**Why:** Advancing a pointer by a field from disk (e.g., `p += rec->r_size`)
without verifying the result stays within the page buffer will dereference
memory outside the allocated page.

**Example of violation:**
```c
uint8_t *p = page_buf;
p += le16toh(rec->r_size);   /* r_size may be > ADVFS_PGSZ */
next_rec = (advfs_mcell_rec_t *)p;   /* out-of-bounds dereference */
```

---

## 2. On-Disk Data Paranoia (CRITICAL for filesystem code)

These items are the highest-priority category. A single missing check here can
turn a corrupted or malicious image into a kernel panic or privilege escalation.

---

### □ Every on-disk value used as array index is bounds-checked first
**Why:** An on-disk index field containing `UINT32_MAX` used directly as an
array subscript accesses arbitrary memory. Always verify `idx < array_len`
before dereferencing.

**Example of violation:**
```c
uint32_t slot = le32toh(tdir_hdr->td_free_slot);
tag = &page->td_tags[slot];   /* slot may be >= ADVFS_TD_TAGS_PG (1022) */
```

---

### □ Every on-disk string treated as potentially non-NUL-terminated
**Why:** A domain or fileset name stored on disk may have been written without a
terminating NUL (corruption, or a different ODS version). `strlen()` or
`printf("%s")` on such a string reads past the buffer.

**Example of violation:**
```c
printf("domain: %s\n", vol_attr->vd_name);   /* no NUL guarantee */
```
Correct: `printf("domain: %.*s\n", (int)sizeof(vol_attr->vd_name), vol_attr->vd_name);`

---

### □ mcell chain walks have explicit depth limits
**Why:** A corrupt BMT can contain a cycle in the mcell next-pointer chain.
Without a depth limit the walker loops forever (kernel: infinite loop in
interrupt-disabled context; userspace: hangs advfsdb).

**Example of violation:**
```c
while (mcell_id.mi_page != 0xFFFF) {          /* no cycle / depth guard */
    mc = bmt_get_mcell(vol, mcell_id);
    mcell_id = mc->mc_next;
}
```
Correct: add `if (++depth > ADVFS_MCELL_CHAIN_MAX) return ADVFS_E_CORRUPT;`

---

### □ No trusting on-disk length fields without clamping to page size
**Why:** A record `r_size` or extent count from disk can be larger than one
page. Using the raw value as a loop bound or allocation size leads to reading
past the page buffer or allocating gigabytes.

**Example of violation:**
```c
uint16_t nxts = le16toh(xrec->xr_cnt);
for (int i = 0; i < nxts; i++) { ... }   /* nxts may be 65535 */
```
Correct: `if (nxts > ADVFS_MAX_EXTENTS_PER_REC) return ADVFS_E_CORRUPT;`

---

### □ Magic numbers and version fields validated before any structure access
**Why:** Reading a zero-filled or garbage block and treating it as a valid
structure causes NULL/garbage pointer dereferences. Magic and version checks
must be the *first* thing done after every disk read.

**Example of violation:**
```c
advfs_bmt_page_t *pg = (advfs_bmt_page_t *)buf;
mc = &pg->bp_mcells[0];    /* magic not checked yet */
```

---

## 3. Error Handling

### □ Every function returns an error code — no void functions that can fail
**Why:** A `void` function that internally encounters I/O errors or corruption
has no way to signal the problem; callers silently continue with invalid state.

**Example of violation:**
```c
void advfs_read_vol_header(int fd, advfs_vol_header_t *hdr) { ... }
```

---

### □ Error paths never silently continue (no ignored return values)
**Why:** If `advfs_vol_validate()` returns `ADVFS_E_BADCRC` and the caller
ignores it, subsequent code operates on a structure that may contain garbage,
propagating corruption further.

**Example of violation:**
```c
advfs_vol_validate(hdr);    /* return value discarded */
use_header(hdr);
```

---

### □ Errors propagate up — no swallowing errors with (void) cast
**Why:** `(void)fn()` suppresses compiler warnings but also hides real failures.
Any function call that can fail must have its return value inspected.

**Example of violation:**
```c
(void)pread(fd, buf, ADVFS_PGSZ, off);   /* I/O error silently lost */
```

---

### □ ADVFS_E_* codes used consistently — no raw errno mixing
**Why:** Mixing `errno` values (e.g., returning `EIO` directly) with
`ADVFS_E_*` codes breaks callers that switch on the error code. It also makes
the kernel/userspace boundary harder to manage since kernel errno values differ
from POSIX ones.

**Example of violation:**
```c
return EIO;   /* should be ADVFS_E_IO */
```

---

## 4. Kernel Portability (lib/ code only)

Items in this section apply only to code under `lib/` or `sys/advfs/` that will
run in the kernel. Violations here block merging to `sys/advfs/`.

---

### □ No userspace-only headers in lib/ (#include <stdio.h> etc)
**Why:** `<stdio.h>`, `<stdlib.h>`, `<string.h>` etc do not exist in the
kernel. Including them will cause build failures when the code moves to
`sys/advfs/`.

**Example of violation:**
```c
#include <stdio.h>   /* in lib/advfs_vol.c */
```

---

### □ No malloc/free — memory via caller-provided buffers
**Why:** The kernel allocates memory through `kmem_alloc`/`pool_get`, not
`malloc`. lib/ code must be allocator-agnostic; the caller passes in buffers.

**Example of violation:**
```c
advfs_bmt_page_t *pg = malloc(sizeof(*pg));
```

---

### □ No global mutable state
**Why:** Global mutable state is not safe under SMP/preemption without locks.
In the kernel, unsynchronised globals cause data races and corruption. In
userspace tools they cause surprises with multiple volumes.

**Example of violation:**
```c
static advfs_vol_header_t g_last_header;   /* global mutable — not reentrant */
```

---

### □ All functions reentrant (no static local state)
**Why:** `static` local variables persist across calls. In the kernel they are
shared between CPUs; even in single-threaded userspace they break re-entrant
use patterns (e.g., recursive fsck or replay of multiple volumes).

**Example of violation:**
```c
static char namebuf[256];    /* static local — not reentrant */
```

---

### □ No floating point
**Why:** The kernel does not save/restore FPU state on context switch by
default. Any floating-point instruction in kernel context corrupts user FPU
registers.

---

### □ No C99 VLAs (not available in all kernel configs)
**Why:** NetBSD kernel is compiled with `-fno-vla` on some platforms. Any VLA
causes a build failure there, even if the VLA size is bounded.

---

## 5. Code Structure

### □ Functions under 100 lines (flag, not hard reject)
**Why:** Functions over 100 lines are difficult to reason about for correctness,
tend to have complex error paths that get missed, and are harder to unit-test in
isolation. Flag for discussion; do not auto-reject.

---

### □ No magic numbers without named constants
**Why:** A bare `8192` in a size calculation is indistinguishable from a
coincidental value. If the page size changes during ODS revision, all bare
literals must be hunted down manually; a named constant updates everywhere.

**Example of violation:**
```c
off_t off = blkno * 8192;    /* should be blkno * ADVFS_PGSZ */
```

---

### □ No dead code paths
**Why:** Dead code is not compiled and not tested. It rots silently and
misleads reviewers into thinking a path is covered when it is not. Remove it;
version control preserves history.

---

### □ No commented-out code
**Why:** Commented-out code accumulates, creates noise, and confuses reviewers
about intent. If code needs to be preserved, use version control.

---

### □ Consistent error return at function exit (single return point preferred)
**Why:** Multiple scattered `return` statements with different cleanup paths are
a common source of resource leaks and missed unlock/unref operations. A single
exit point with `goto err` keeps cleanup visible.

**Example of violation:**
```c
if (rc) return rc;   /* early return, skips cleanup below */
release_buf(buf);
return 0;
```

---

## 6. Test Coverage

### □ New functions have corresponding unit tests
**Why:** Without a unit test, a regression in the new function will not be
caught by CI. The test does not need to be exhaustive but must cover the primary
success path.

---

### □ Error paths are tested (not just happy path)
**Why:** Error-handling code is the code most likely to be wrong and least
likely to be exercised in normal operation. Injecting failures (bad magic,
truncated read, corrupt CRC) in tests catches bugs before they hit production
images.

---

### □ Corruption cases covered in test_corrupt if new validators added
**Why:** A new `advfs_foo_validate()` function that is never tested with
intentionally corrupt input may have logic errors that let corrupt data through.
`tests/unit/test_corrupt.c` is the designated place for these cases.

---

## 7. Linux Kernel Module (Stage 11)

Items in this section apply to code under `sys/advfs_linux/` — the Linux VFS
module. See also `docs/40_design/LINUX_DEV_GUIDELINES.md` for full rules.

---

### □ No sleeping in atomic context
**Why:** Calling `kzalloc(GFP_KERNEL)` or any function that may sleep while
holding a spinlock or in interrupt context causes a scheduling deadlock.
Runtime check: `CONFIG_DEBUG_ATOMIC_SLEEP` panics on violation.

---

### □ All locks acquired in consistent order
**Why:** If path A takes lock X then lock Y, but path B takes Y then X, a
deadlock occurs when both paths run concurrently. LOCKDEP detects the ordering
violation on first occurrence.

---

### □ No memory leaks on error paths
**Why:** Every `kzalloc` must have a corresponding `kfree` on all paths,
including error gotos. `CONFIG_DEBUG_KMEMLEAK` detects leaks at runtime.

---

### □ `brelse()` called on every `sb_bread()` return, including error paths
**Why:** `sb_bread()` returns a `buffer_head` with a reference count. Failing
to call `brelse()` leaks the buffer and pins the underlying page in memory.
Under sustained I/O this exhausts buffer cache and eventually OOMs.

---

### □ `iget_failed()` called if inode fill fails after `iget_locked()`
**Why:** `iget_locked()` returns an inode with `I_NEW` set. If filling fails,
`iget_failed()` must be called to unhash and release it. Calling `iput()`
directly on a new inode corrupts the inode cache.

---

### □ No direct I/O (bio/submit_bio) in Phase 1 — `sb_bread` only
**Why:** Phase 1 is read-only, single-volume. `sb_bread` handles caching,
readahead, and error reporting. Direct bio adds complexity without benefit
until write support and multi-volume are implemented.

---

### □ Module cleans up fully in `kill_sb`
**Why:** When the filesystem is unmounted, `kill_sb` must free all per-mount
state (domain struct, volume handles, inode info caches). Leaked allocations
persist until reboot and are reported by KMEMLEAK.

---

### □ `dmesg` clean after insmod + rmmod cycle
**Why:** A clean insmod/rmmod cycle with no KASAN, LOCKDEP, or UBSAN output
is the baseline correctness test. Any output indicates a bug that must be
fixed before the branch can be merged.

---

### □ No stack allocations > 256 bytes
**Why:** Kernel stacks are 8 KiB (16 KiB on some configs). A single 1 KiB
local variable consumes 1/8 of the stack. With nested VFS calls, this
overflows. Use `kzalloc` for anything larger than 256 bytes.

---

### □ All on-disk field access goes through lib/advfs/ validation
**Why:** The kernel module must NOT re-implement ODS parsing. All on-disk
access goes through `lib/advfs/` which is tested in userspace (Layer 1 tests).
This ensures the same validation code runs in both environments.

---

### □ Error codes: kernel → `-errno`, lib/ → `ADVFS_E_*`
**Why:** Linux VFS expects negative errno values (`-EIO`, `-ENOMEM`). The
`advfs_io_kern.c` bridge translates `ADVFS_E_*` to `-errno` at the boundary.
Never return `ADVFS_E_*` directly to VFS callers.

---

### □ `pr_*` logging uses `"advfs: "` prefix consistently
**Why:** Without a prefix, module messages are indistinguishable from other
kernel subsystems in dmesg. Use `pr_info("advfs: ...")` etc.

---

## History — Items Added in Response to Real Bugs

| Date       | Item added                                          | Bug that prompted it |
|------------|-----------------------------------------------------|----------------------|
| 2026-03-08 | Checklist created — all items are prospective       | (initial document)   |

When a bug is found during review or testing that is not covered by the
checklist, add it here with the date and a brief description of the bug. This
keeps the checklist a living record of lessons learned on this project.
