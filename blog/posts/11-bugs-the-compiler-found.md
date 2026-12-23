---
title: "Bugs the Compiler Found: A Complete Inventory of What AI Agents Got Wrong"
date: 2026-03-08
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, ai, bugs, sanitizer, compiler, kernel, security]
series: advfs-netbsd
part: 11
---

The conference talk has a central question: can AI-written kernel code be trusted
in production?

Opinion is cheap.  What the question needs is data.

This post is the data.  Every bug found by the compiler, sanitizers, or reviewer
checklist — one per entry, with the file, function, line, bug class, how it was
found, and what the fix was.  The agents wrote the code.  Humans did not review
individual lines.  The oversight infrastructure found the bugs.  Here is the
complete inventory.

---

## 1. Compiler Warning Bugs — found by `-Wformat=2`

Two bugs surfaced when `-Wformat=2 -Wformat-nonliteral` was added to the build.
Both had been present, uncaught, across multiple commits.

### CW-1 — `tools/fsck/main.c` — `fsck_err()` format string safety

**Class:** gcc-warning / clang-warning  
**Found by:** `-Wformat-nonliteral` (Clang `-Werror`, rejected at compile time)

Before the fix:

```c
static void
fsck_err(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[ERR] ");
    vfprintf(stderr, fmt, ap);  /* ← fmt is not a string literal */
    fprintf(stderr, "\n");
    va_end(ap);
    g_errors++;
}
```

GCC accepted this.  Clang with `-Wformat-nonliteral -Werror` rejected it:

```
tools/fsck/main.c:127:5: error: format string is not a string literal
      [-Werror,-Wformat-nonliteral]
    vfprintf(stderr, fmt, ap);
    ^
```

**Risk:** `fsck_err` is called with field values from on-disk structures —
domain names, fileset names, error descriptions derived from image content.
If a format string argument contains `%s`, `%n`, or an unmatched `%`, the
`vfprintf` call reads from the argument stack unpredictably.  In a tool that
reads untrusted filesystem images, this is a real attack surface: a crafted
image with a `%n` in a domain name field triggers a write to an arbitrary
address.  The attribute costs nothing and makes every call site auditable by
the compiler.

**Fix:** Forward declaration with `__attribute__((format(printf, 1, 2)))`.
Clang requires the attribute on the declaration, not the definition.  GCC
accepts both.

```c
/* N5: forward declarations with attribute so Clang -Wformat-nonliteral accepts
 * vfprintf(stderr, fmt, ap) inside the definitions below. */
static void fsck_err(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
static void fsck_ok(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
static void fsck_fixed(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
```

---

### CW-2 — `tests/unit/test_layout.c` — `failf()` same class

**Class:** gcc-warning / clang-warning  
**Found by:** `-Wformat-nonliteral`

```c
static void
failf(struct img_state *s, const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "  FAIL: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);  /* ← fmt is not a literal */
```

Missing `__attribute__((format(printf, 2, 3)))`.  `fmt` is the *second*
argument here (after the `img_state *` context pointer), so the format index
is 2, not 1.

**Fix:** Forward declaration with `__attribute__((format(printf, 2, 3)))`.

**The dual-compiler lesson:** GCC accepted both CW-1 and CW-2 without
complaint.  Clang with `-Werror` rejected both.  The two compilers disagree
on what is safe.  This is the practical argument for the dual-compiler build
step in `make qa`: GCC catches some things Clang does not, and Clang catches
some things GCC does not.  Running both is not redundant.

---

## 2. Kernel Stack Overflow Bugs — found by reviewer checklist

These were not found by sanitizers.  ASan cannot detect a stack frame that is
too large for a *kernel* stack when running in userspace — the userspace stack
is several megabytes; the limit ASan enforces is "overflows into adjacent
memory," which does not trigger for a legal userspace allocation.  The kernel
stack is 8 KiB on some NetBSD configurations.  The bugs had to be caught by
a human reading code against checklist item §1: *"No unbounded stack
allocations — no VLAs, no alloca."*

### KS-1 — `lib/advfs/advfs_bmt.c` — `advfs_bmt_walk_chain` — 8192-byte local

**Class:** kernel-stack-overflow (would be silent corruption in kernel context)  
**Found by:** reviewer checklist §4 (kernel portability), §1 (memory safety)  
**Reviewer finding:** R2

Before the fix:

```c
int
advfs_bmt_walk_chain(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_mcell_cb_t cb, void *arg, uint32_t max_depth)
{
    advfs_bmt_page_t  pg;           /* ← 8192 bytes on the stack */
    uint32_t          cur_pg   = start_pg;
    ...
```

`ADVFS_STATIC_ASSERT(sizeof(advfs_bmt_page_t) == 8192, advfs_bmt_page_sz);`

The NetBSD kernel uses 8 KiB kernel stacks on some configurations.  This
single local variable consumes the entire kernel stack budget before the
function body runs.  The overflow is silent — no trap, no immediate panic.
The function corrupts adjacent kernel stack frames and eventually produces a
panic in code that appears to have nothing to do with the filesystem.
Debugging it would take days.

`advfs_bmt_walk_chain` is the function the kernel mount path will call.

**Fix:** Add `pg_buf` as a caller-provided parameter and remove the local.

```c
int
advfs_bmt_walk_chain(advfs_io_ops_t *io, uint32_t bmt_blk,
    uint32_t start_pg, uint32_t start_cell,
    advfs_mcell_cb_t cb, void *arg, uint32_t max_depth,
    advfs_bmt_page_t *pg_buf)     /* ← caller provides the buffer */
```

In userspace callers: stack-allocated, fine.
In kernel callers: `kmem_alloc(sizeof(*pg_buf), KM_SLEEP)`, freed after return.

---

### KS-2 — `lib/advfs/advfs_extents.c` — `struct ew_state` — 8192-byte embedded

**Class:** kernel-stack-overflow  
**Found by:** reviewer checklist — second pass after KS-1 fix  
**Reviewer finding:** V4 (second iteration)

This one is instructive.  The KS-1 fix changed the function signature of
`advfs_bmt_walk_chain`.  The agent correctly updated the signature — but
`advfs_extent_walk` was implemented as a thin wrapper that passed its own
internal state struct to `advfs_bmt_walk_chain`, and that struct still
contained the 8 KiB page buffer:

```c
struct ew_state {
    advfs_extent_cb_t  cb;
    void              *arg;
    advfs_bmt_page_t   pg_buf;   /* ← 8192 bytes now embedded in the struct,
                                      allocated on the stack as 'struct ew_state st;'
                                      in advfs_extent_walk() */
};
```

The fix to `advfs_bmt_walk_chain` eliminated the 8 KiB local from that
function and moved the allocation responsibility to the caller.  The caller
(`advfs_extent_walk`) then re-introduced the same 8 KiB allocation on the
stack by embedding the buffer in its state struct.  The problem moved without
being eliminated.

The reviewer's second pass caught it.  The fix: remove the embedded buffer
from `struct ew_state`, add `pg_buf` as a parameter to `advfs_extent_walk`
and `advfs_extent_resolve` as well.

The current `struct ew_state` is now:

```c
struct ew_state {
    advfs_extent_cb_t  cb;
    void              *arg;
    /* pg_buf removed: caller passes it through to advfs_bmt_walk_chain */
};
```

---

## 3. On-Disk Data Paranoia Bugs — found by reviewer checklist

These are the class that silently corrupts filesystems.  All were found by
the reviewer applying checklist §2: *"every on-disk value bounds-checked
before use as index or dereference."*

### OD-1 — `lib/advfs/advfs_extents.c` — `walk_xtnts_in_cell` — `bCnt` not validated

**Class:** oob-read (would be caught by ASan in userspace; in kernel: read of
arbitrary kernel memory)  
**Found by:** reviewer checklist §2, reviewer finding R1

Before the fix:

```c
hdr = advfs_mcell_find_rec(mc, ADVFS_BSR_XTNTS);
if (hdr == NULL)
    return ADVFS_E_OK;

xr   = (const advfs_extent_rec_t *)(const void *)(hdr + 1);
xcnt = xr->firstXtnt.xCnt;           /* ← cast before bCnt check */
```

`hdr->bCnt` says how many bytes this record occupies.  `advfs_extent_rec_t`
is 74 bytes.  The header itself (`advfs_mcell_rec_t`) is 4 bytes.  If an
on-disk `bCnt` is 5 — one byte of record body, not the 74 bytes needed — the
cast to `advfs_extent_rec_t *` and the subsequent field access are an
out-of-bounds read.

In userspace: ASan traps this as a heap OOB on the first run.
In kernel: uncontrolled read of kernel memory at an attacker-influenced
offset.  On a filesystem that allows untrusted images to be mounted, this is
a privilege escalation path.

**Fix:**

```c
if (hdr->bCnt < sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t))
    return ADVFS_E_CORRUPT;

xr   = (const advfs_extent_rec_t *)(const void *)(hdr + 1);
xcnt = xr->firstXtnt.xCnt;           /* now safe */
```

---

### OD-2 — `lib/advfs/advfs_bmt.c` — `advfs_mcell_find_rec` — `bCnt` unclamped

**Class:** pointer-advance-past-bounds (undefined behaviour; caught by UBSan
`-fsanitize=pointer-overflow`)  
**Found by:** reviewer note R5

Before the fix, after reading `bcnt` from on-disk bytes:

```c
bcnt  = (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
rtype = p[2];

if (rtype == ADVFS_BSR_NIL)
    break;

if ((uint16_t)rtype == rec_type)
    return (const advfs_mcell_rec_t *)(const void *)p;

p += ((size_t)bcnt + 3U) & ~(size_t)3U;  /* ← bcnt unclamped */
```

A corrupt `bCnt` of `0xFFFF` (65535) advances `p` 65536 bytes past the start
of the record.  `end` is 268 bytes from `bsMR0`.  The next iteration of the
loop dereferences a pointer 65+ KiB past the mcell data.

On 64-bit: the `while (p + 4U <= end)` loop condition terminates correctly
before the dereference — the arithmetic is well-defined and `p > end` ends the
loop.  On 32-bit targets the pointer arithmetic itself is undefined behaviour
(advancing a pointer past the end of its allocation).  The reviewer note
flagged it as undefined behaviour per C99 §6.5.6.

**Fix:** add an explicit bounds check before advancing:

```c
if (bcnt < 4U)          /* header must include itself */
    break;
if (p + bcnt > end)     /* record would overflow cell */
    break;
```

---

### OD-3 — `lib/advfs/advfs_extents.c` — `resolve_cb` — `fob + len` overflow

**Class:** unsigned-overflow (caught by UBSan `-fsanitize=integer`)  
**Found by:** reviewer note R7

Before the fix:

```c
if (rs->target_fob >= fob && rs->target_fob < fob + len) {
```

`fob` and `len` are `uint32_t`.  A corrupt extent record with `vdBlk =
0xFFFFFFFF` (used as a terminator by some tools) and `len = 1` produces
`fob + len = 0` (wraps to zero).  The condition `target_fob < 0` is always
false for an unsigned type; the range test silently excludes the block.  A
corrupt image where every extent has this signature maps no file data to any
block — silent data corruption, no error returned.

More critically: `fob + len = 0` means *every* `target_fob >= fob` appears to
be in range for the first comparison but never satisfies the second.  The
resolution returns `ADVFS_E_NOENT` for every block of every file on the
volume.  The filesystem appears empty with no error message.

**Fix:**

```c
if (len > (uint32_t)(0xFFFFFFFFU - fob))
    return ADVFS_E_CORRUPT;

if (rs->target_fob >= fob && rs->target_fob < fob + len) {
```

---

### OD-4 — `lib/advfs/advfs_bmt.c` — `advfs_bmt_walk_chain` — block address overflow

**Class:** unsigned-overflow  
**Found by:** reviewer note R6

Before the fix:

```c
rc = advfs_bmt_read_page(io, bmt_blk + cur_pg, pg_buf);
```

`bmt_blk` and `cur_pg` are `uint32_t`.  On a corrupt or adversarial image
where `bmt_blk = 0xFFFFFFF0` and `cur_pg = 0x10`, the sum wraps to `0x00000000`
and reads block 0 — not a BMT page.  The `advfs_bmt_page_validate` call will
catch it if block 0 has the wrong magic.  But the block read happens before
the validate.  If block 0 happens to pass validation (e.g., on a volume where
block 0 is the fake superblock and the magic happens to match), the walk
proceeds on the wrong data.

**Fix:**

```c
if (cur_pg > (uint32_t)(0xFFFFFFFFU - bmt_blk))
    return ADVFS_E_CORRUPT;

rc = advfs_bmt_read_page(io, bmt_blk + cur_pg, pg_buf);
```

---

## 4. Wrong Error Code — found by reviewer semantic check

### EC-1 — `lib/advfs/` — `ADVFS_E_BAD_MAGIC` used for structural errors

**Class:** semantic error (not a crash bug; a diagnostic correctness bug)  
**Found by:** reviewer note N2

In the initial submission, three sites in `lib/advfs/advfs_extents.c` and
`lib/advfs/advfs_bmt.c` returned `ADVFS_E_BAD_MAGIC` for conditions that had
nothing to do with a wrong magic number:

```c
/* before fix — wrong code for arithmetic overflow */
if (cur_pg > (uint32_t)(0xFFFFFFFFU - bmt_blk))
    return ADVFS_E_BAD_MAGIC;   /* ← wrong: magic is fine, data is corrupt */

/* before fix — wrong code for undersized record */
if (hdr->bCnt < sizeof(advfs_mcell_rec_t) + sizeof(advfs_extent_rec_t))
    return ADVFS_E_BAD_MAGIC;   /* ← wrong: this is a bCnt corruption */
```

`ADVFS_E_BAD_MAGIC` (= 1) means "the on-disk magic number does not match
`MSFS_MAGIC`."  A caller that distinguishes "wrong filesystem type" from
"corrupt filesystem data" gets the wrong answer for both overflow guards.
A mount program that sees `ADVFS_E_BAD_MAGIC` from a chain walk would
report "not an AdvFS volume" rather than "volume is corrupt."

**Fix:** `ADVFS_E_CORRUPT` (= 7) for structural and arithmetic errors.
`ADVFS_E_BAD_MAGIC` reserved for wrong-magic-value only.

---

## 5. The Sanitizer Clean Result

After all fixes were applied, the full four-build matrix ran against all 17
binaries (tools, unit tests, integration tests):

```
Build A: clang -fsanitize=address,undefined -fno-sanitize-recover=all  →  ★ CLEAN
Build B: clang -fsanitize=leak -fno-sanitize-recover=all               →  ★ CLEAN
Build C: gcc   -Wshadow -Wstrict-prototypes -Wformat=2 -Wundef         →  ★ CLEAN
Build D: clang -Wshadow -Wstrict-prototypes -Wformat=2 -Wundef         →  ★ CLEAN
```

Zero findings.  All nine bugs listed above were present before the reviewer
and dual-compiler passes ran.  None survived after.

The sanitizer found zero bugs at runtime — not because there were none, but
because the reviewer caught them first.

---

## 6. Classification

**By how found:**

| Method | Count | Bugs |
|--------|-------|------|
| Compiler warning (`-Wformat-nonliteral`) | 2 | CW-1, CW-2 |
| Reviewer checklist §1/§4 (kernel safety) | 2 | KS-1, KS-2 |
| Reviewer checklist §2 (on-disk paranoia) | 4 | OD-1, OD-2, OD-3, OD-4 |
| Reviewer semantic check (error codes) | 1 | EC-1 |
| Sanitizer runtime (ASan/UBSan) | 0 | — caught before runtime |

**By severity:**

| Severity | Count | Bugs |
|----------|-------|------|
| Would cause kernel panic (silent stack corruption) | 2 | KS-1, KS-2 |
| Would corrupt filesystem silently (wrong data returned) | 2 | OD-3, OD-4 |
| Would read out-of-bounds memory (OOB/privilege) | 2 | OD-1, OD-2 |
| Security risk in userspace tool (format string) | 2 | CW-1, CW-2 |
| Diagnostic only (wrong error code) | 1 | EC-1 |

**By location:**

| Location | Count | Notes |
|----------|-------|-------|
| `lib/advfs/` (kernel-bound code) | 6 | KS-1, KS-2, OD-1, OD-2, OD-3, OD-4 |
| `tools/` (userspace only) | 2 | CW-1 in `tools/fsck/` |
| `tests/` (test infrastructure) | 1 | CW-2 in `tests/unit/` |

**Total: 9 bugs in code that passed `make qa 7/7`.**

---

## 7. What This Means

The conference talk question is: can AI-written kernel code be trusted in
production?

The data gives a specific answer: not without the oversight structure that
found these bugs.

Six of nine bugs were in kernel-bound library code — code that will run in the
kernel mount path.  Two would have caused kernel panics with no obvious cause.
KS-1 (8 KiB stack frame) produces silent stack corruption before the function
body runs; the panic fires three or more call frames later in unrelated code.
Bisecting it costs days.  KS-2 is the same bug that survived the first fix
because the agent changed the function signature correctly but did not trace
where the allocation had moved.

Two bugs (OD-3, OD-4) would have caused silent filesystem corruption: extent
resolution returning wrong block addresses with no error code, or a mount
succeeding on a corrupt chain that wrapped to block 0.

Two bugs (CW-1, CW-2) are format string vulnerabilities — one in the tool that
reads untrusted images, one in the test that exercises validators.  Neither
would have caused a crash.  Both would have failed to alert the compiler to
call-site mismatches.  In `fsck_advfs`, which formats on-disk strings into
error messages, an unchecked format string is an audit failure.

None of these bugs are clever.  They are the standard class of C bugs that
kernel developers learn to avoid through experience and through reading other
people's postmortems.  The reviewer checklist is that experience, encoded.
The agents have not had that experience.  The checklist is what they check
against instead.

### The reviewer-sanitizer relationship

The reviewer catches structural issues — stack frame size, missing bounds
checks, arithmetic overflow guards — that sanitizers cannot see in userspace.
ASan cannot detect a stack frame that is too large for a kernel stack when
there is no kernel stack to overflow.  The reviewer has to catch those.

The sanitizer catches runtime issues — actual OOB accesses, actual memory
leaks, use-after-free — that code review misses because they require specific
input to trigger.  The reviewer reads code; the sanitizer runs code with a
corpus of test inputs.

They are complementary.  The sanitizer found zero bugs at runtime in this
pass — because the reviewer caught them first, so they were never executed
in a broken state.  In a project without the reviewer, the sanitizer would
have found OD-1 and OD-2 on the first run with a corrupt test image.  It
would not have found KS-1 or KS-2 at all.

Together: 9 bugs found, 0 shipped to kernel.

---

## The Scale Argument

This is one library module.  Two functions — BMT walker and extent resolver.
The kernel module will have dozens of functions: VOP implementations, vnode
lifecycle, lock ordering, journal replay, transaction commit, crash recovery.

The oversight infrastructure scales because it is systematic.  Every function
goes through the same checklist.  Every build goes through the same four-build
sanitizer matrix.  The cost per bug found decreases as the codebase grows —
the checklist items that caught KS-1 and OD-1 in `lib/advfs/` are the same
items that will catch the equivalent bugs in `sys/advfs/advfs_vnops.c`.  The
experience is already encoded.

The alternative — ship the code, debug kernel panics — does not scale.  A
kernel panic from a stack overflow in the mount path takes days to bisect
because the overflow has already corrupted the evidence by the time the
machine crashes.  Finding KS-1 before the kernel module exists cost twenty
minutes of reviewer time.  Finding it after first mount would have cost much
more, from a much harder debugging position.

---

```
SLIDE: "9 Bugs in Code That Passed Automated QA"

  2  format string safety    (compiler -Wformat)
  2  kernel stack overflow   (reviewer checklist)
  2  silent data corruption  (reviewer + UBSan overflow guards)
  2  out-of-bounds read      (reviewer checklist §2)
  1  wrong error code        (reviewer semantic check)
  ──────────────────────────────────────────────────────
  9  total  ·  0 reached kernel  ·  0 found at runtime

"The sanitizer found zero bugs at runtime.
 The reviewer caught them all before the sanitizer ran."
```

---

*All findings are from the `lib/extract-stage1` branch review, 2026-03-08.
Sanitizer matrix results are in `docs/50_validation/sanitizer_findings.md`.
Reviewer checklist is at `docs/50_validation/code_review_checklist.md`.
Combined fix commit: `816b1e1`.*
