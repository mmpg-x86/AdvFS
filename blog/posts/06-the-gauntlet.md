---
title: "The Gauntlet: What Three Review Agents Found in One Day of AI-Written C"
date: 2026-03-08
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, ai, code-review, kernel, security]
series: advfs-netbsd
part: 6
---

The lib agent extracted shared code from three tools into `lib/advfs/`.  BMT
walker, extent resolver, IO abstraction.  716 lines added, 216 removed.  The
agent ran `make qa`, got 7/7, and reported clean output.

Then we ran it through the gauntlet.

---

## The extraction

The agent's job was straightforward: `advfsdb`, `fsck`, and `advfs-replay` each
contained nearly identical `find_record()` functions, their own BMT page reads,
and their own extent collection loops.  Pull those out into a shared library,
wire the tools against it, delete the duplication.

Three new files in `lib/advfs/`:

```
lib/advfs/advfs_bmt.c         -- advfs_bmt_read_page(), advfs_mcell_find_rec(),
                                  advfs_bmt_walk_chain()
lib/advfs/advfs_extents.c     -- advfs_extent_walk(), advfs_extent_resolve()
lib/advfs/advfs_io_posix.c    -- POSIX pread/pwrite backend
```

Commit `d2661b6`, branch `lib/extract-stage1`.  The agent's commit message:
`make qa: 7/7 PASS — identical tool output before and after extraction.`

Sounds correct.

---

## Round 1 — The policeman rejects

Four violations.  REJECTED.

**V1 — `scripts/qa.sh` does not build or test `lib/advfs`.**

The root `Makefile` has `SUBDIRS = lib/advfs tools/mkfs ...` — that is correct.
But `qa.sh` STEP 1 calls `build_tool` for each tool explicitly.  There is no
`build_tool "lib/advfs"` entry.  The library builds because each tool's Makefile
contains `$(MAKE) -C ../../lib/advfs`, so a lib build failure appears as a tool
build failure with a nested error message buried three lines deep.  A future
agent debugging a tools build failure would not know to look at the lib.

The health check must know the library exists.  It does not.

**V2 — No `agents/tasks/` JSON for this work.**

The task queue is ground truth.  A future agent running `make dashboard` would
see no task corresponding to `lib/extract-stage1`.  The work is invisible to
the scheduler.

**V3 — No unit tests for `lib/advfs`.**

The library exports five public functions.  None of them has a unit test.  The
agent verified that the tools produce identical output before and after the
extraction — that is integration evidence, not unit coverage.  If
`advfs_mcell_find_rec` is broken in a way that the tools' test images happen not
to exercise, nothing will catch it.

**V4 — `advfs_io_posix.c` is in the wrong directory.**

The file is in `lib/advfs/` alongside the kernel-portable BMT and extent code.
It includes `<unistd.h>` and calls `pread()`, `pwrite()`, `fsync()` — it
cannot compile in a kernel context.  The project architecture has `lib/userspace/`
explicitly for this: there is a `.gitkeep` in that directory marking the intended
location.  Mixing userspace-only code into the kernel-portable library directory
makes the portability boundary invisible to anyone reading the layout later.

The agent fixed all four in a follow-up commit and re-submitted.

---

## Round 2 — The reviewer finds the kernel killer

The policeman approves structure.  The reviewer reads code.  Four blocking
findings.

**R1 — `advfs_extents.c`: `hdr->bCnt` not validated before body dereference.**

```c
hdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
if (hdr == NULL)
    return ADVFS_E_OK;

xr   = (const advfs_extent_rec_t *)(const void *)(hdr + 1);
xcnt = xr->firstXtnt.xCnt;           /* ← read 4 bytes past hdr */
```

`hdr->bCnt` says how many bytes the record body occupies.  If a corrupt
on-disk value sets `bCnt` to, say, 5 — one byte of body, not enough for an
`advfs_extent_rec_t` (74 bytes) — the cast to `advfs_extent_rec_t *` and the
subsequent `xr->firstXtnt.xCnt` read are an out-of-bounds memory access.  In
kernel context this is an uncontrolled read of kernel memory at an attacker-
influenced offset.  The fix: check `hdr->bCnt >= sizeof(*hdr) + sizeof(*xr)`
before the cast.

**R2 — `advfs_bmt.c:90`: 8192-byte local variable.  Kernel stack overflow.**

```c
int
advfs_bmt_walk_chain(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_mcell_cb_t cb, void *arg, uint32_t max_depth)
{
    advfs_bmt_page_t  pg;           /* ← 8192 bytes on the stack */
    uint32_t          cur_pg   = start_pg;
```

`advfs_bmt_page_t` is declared as:

```c
ADVFS_STATIC_ASSERT(sizeof(advfs_bmt_page_t) == 8192, advfs_bmt_page_sz);
```

The NetBSD kernel uses 8 KiB kernel stacks on some configurations.  This single
local variable consumes the entire kernel stack budget before the function body
runs.  The overflow is silent — no trap, no message.  The function would corrupt
adjacent kernel stack frames and eventually produce a panic with no obvious cause,
in code that appears nowhere near the filesystem.  Debugging it would take days.

The fix: pass the buffer in as a parameter from a caller-allocated pool, or
allocate via the kernel memory allocator and free before return.  The userspace
tools can keep their stack allocation; the kernel-facing API needs a different
calling convention.  This is the change that splits `lib/advfs` into a
kernel-portable core and a userspace convenience wrapper.

**R3 — BMT page contiguity assumed, undocumented.**

```c
rc = advfs_bmt_read_page(io, bmt_blk + cur_pg, &pg);
```

This computes the block address as `bmt_blk + cur_pg` — it assumes BMT pages are
laid out sequentially with no gaps.  For the fresh mkfs images used in the test
suite this is true; the BMT is written as a single contiguous run.  For a real
Tru64 or HP-UX AdvFS volume, the BMT is itself a bitfile and its pages may not
be contiguous.  `bmt_blk + 1` is not necessarily BMT page 1.

The fix for the library: document the limitation explicitly and name the
parameter `bmt_first_blk` to make the assumption visible.  The full fix —
extent-chased BMT page address resolution — belongs in the tool layer above the
library.

**R4 — Partial refactoring: `advfsdb` still walks BMT pages directly.**

The library was supposed to eliminate duplicated chain-walking and extent
collection code from the tools.  `advfsdb/main.c` uses `advfs_mcell_find_rec`
in a thin wrapper at line 106, but still contains its own BMT page reads and
extent record iteration at lines 306, 356, 364, 697, 758, 780, and 865.  The
duplication the extraction was designed to remove is mostly still present.

This is blocking because: if `advfs_bmt_walk_chain` is fixed (R2, R3), the
tools need to use it, or the fixes have no effect on the paths that matter.

---

The reviewer also filed four non-blocking notes:

**R5** — `bCnt` is not clamped before pointer advance in `advfs_mcell_find_rec`.
A corrupt `bCnt` of 65535 advances `p` 65536 bytes past the mcell boundary.
The loop condition `while (p + 4U <= end)` terminates correctly on 64-bit, but
the pointer arithmetic past the allocated object is undefined behaviour on all
targets including 32-bit NetBSD.

**R6** — `bmt_blk + cur_pg` in `advfs_bmt_walk_chain` is unchecked `uint32_t`
addition.  On a corrupt or adversarial image, overflow wraps to a small block
number and reads a block that is not a BMT page.  The validate call catches it —
but the block read happens first.

**R7** — `fob + len` in `resolve_cb` (`advfs_extents.c`) is unsigned arithmetic
with no overflow check.  A corrupt extent with `vdBlk = FFFFFFFF` and `len = 1`
silently maps incorrectly.

**R8** — `resolve_cb` returns the magic value `1` to stop the walk.  There is
no `ADVFS_WALK_STOP` constant.  Future callers have no way to know that
returning 1 means "stop" without reading the chain walker implementation.

All eight — four blocking, four notes — were fixed in a single follow-up commit
before the branch was re-submitted to the policeman.

---

## Round 3 — The compiler finds real bugs

While the reviewer was working the lib branch, the dual-compiler agent ran
`-Wformat=2 -Wformat-nonliteral` across the full codebase.  Two warnings,
both in code that predated the lib extraction.

**`tools/fsck/main.c:95`** — `fsck_err()` variadic wrapper, no format
attribute:

```c
static void
fsck_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[ERR] ");
    vfprintf(stderr, fmt, ap);
```

Without `__attribute__((format(printf, 1, 2)))`, the compiler does not check
calls to `fsck_err()` for format string / argument mismatches.  In a tool that
reads untrusted on-disk data and uses field values in error messages, an
unchecked format string is both a correctness hazard (wrong error messages on
corrupt images) and a potential security issue if the format string ever comes
from disk.  The attribute costs nothing and makes every call site auditable.

**`tests/unit/test_layout.c:105`** — `failf()` variadic wrapper, same class:

```c
static void
failf(struct img_state *s, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "  FAIL: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
```

Missing `__attribute__((format(printf, 2, 3)))`.  Two arguments before `fmt`
in this signature (ctx pointer + format), so the format index is 2, not 1.
Three lines of code had been passing format strings that happened to contain
no `%` characters; the compiler would have flagged any that did not.

Neither bug would have caused a crash.  Both were present in code that had been
reviewed by agents, committed, and passing tests for multiple weeks.  `-Wformat-
nonliteral` caught them in the first compiler pass that asked the right question.

---

## The count

```
One branch. One day. Three review passes.

Policeman:   4 violations (V1–V4)
Reviewer:    4 blocking  (R1–R4)
             4 notes     (R5–R8)
Compiler:    2 bugs      (format string safety)
──────────────────────────────────────────────
Total:       14 findings in code that passed make qa 7/7
```

---

## Why the agent didn't catch this

The agent that wrote `lib/advfs` is not careless.  The BMT walking logic is
correct.  The extent resolution is correct.  The IO abstraction is clean.  The
agent read the source files, verified the struct layouts, tested against real
images, and shipped code that works.

The kernel portability issues it missed — 8 KiB stack frame, missing bounds
check on corrupt input — are not things you think about when you are writing
userspace filesystem tools.  They are things you think about when you have
written kernel code before and been paged at 2am because a filesystem driver
silently corrupted the stack and produced a panic three call frames away with
no connection to the actual bug.

The agent has not had that experience.  We have not given it that experience.
The reviewer checklist item that caught R2 says: *"no stack allocations larger
than 256 bytes in kernel-portable code."*  That rule exists because someone,
somewhere, shipped an 8 KiB stack frame into kernel code and spent days finding
out why.  The checklist is that experience, encoded.

The format string attributes the compiler caught existed in code that had been
through agent review.  The agents checked the logic.  Neither flagged a missing
compiler hint on a variadic function declaration because neither had `-Wformat-
nonliteral` running in their head as a background process.  The compiler does.

---

## What this means

We are not in kernel space yet.  `lib/advfs` is a library extraction — the
simplest possible step toward the kernel module.  It has no VFS hooks, no lock
ordering, no interrupt context, no vnode lifecycle.  It is C code that reads
blocks through a function pointer.

The gauntlet found 14 issues in it.

This is not a failure of the agents.  The code was functionally correct against
every test we had.  It is evidence that the oversight structure is working: the
policeman catches what falls outside any single agent's context window, the
reviewer catches what the tests do not exercise, and the compiler catches what
both miss.

The alternative — no policeman, no reviewer, no sanitizer pass — would have
shipped an 8 KiB stack frame into kernel code and given us a panic with no
obvious cause some months from now, in a system that was otherwise working.
Finding R2 before the kernel module exists is worth all fourteen findings
combined.

---

*Branch `lib/extract-stage1`.  Extraction commit `d2661b6`.  All 14 findings
fixed in `lib/extract-stage1-v2` before merge.  The reviewer checklist is at
`docs/40_design/review-checklist.md`.*
