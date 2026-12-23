# AdvFS Sanitizer Findings Log

Running log of every sanitizer error found and fixed across all development
sessions.  One row per distinct bug.  Add new rows at the bottom of the table;
never delete rows — mark fixed bugs in the **Fix** column with the commit hash.

## Sanitizer Build Matrix

| Build    | Make target | Sanitizers     | Conflicts with | What it catches                         |
|----------|-------------|----------------|----------------|-----------------------------------------|
| san-asan | `san-asan`  | ASan + UBSan   | LSan, MSan     | OOB, UAF, signed overflow, misalignment |
| san-lsan | `san-lsan`  | LSan           | ASan           | Memory leaks, fd leaks                  |
| san-tsan | (future)    | TSan           | ASan           | Data races, lock-order violations       |
| san-msan | (future)    | MSan           | ASan           | Uninitialized reads                     |

**Activation notes:**
- `san-tsan`: activate at Stage 4 when kernel threading is introduced.
- `san-msan`: requires every linked library to be MSan-instrumented.
  Activate only after `lib/advfs/` is fully extracted and all deps are clean.
- LSan is a separate invocation from ASan — they must never be combined in
  one build.  Run `san-asan` first, then `san-lsan` independently.

Sanitizer builds are run by `make qa` steps 9 and 10 (SKIP if clang absent).
Install clang: `sudo apt-get install clang`  (see docs/30_netbsd_port/knf.md).

```sh
make san-asan   # build A: ASan + UBSan
make san-lsan   # build B: LSan only
make qa         # steps 8-10: clang build + both sanitizer suites
```

---

## Findings

| File | Function | Line | Sanitizer | Bug class | Description | Fix |
|------|----------|------|-----------|-----------|-------------|-----|

No sanitizer errors found on initial run — baseline clean as of 2026-03-08.

### lib/extract-stage1 review — 2026-03-08

Full four-build matrix run against branch `lib/extract-stage1` after the lib/
extraction (lib/advfs, lib/userspace, test_lib, test_regress_001,
tests/integration/test_full_pipeline).  All 17 binaries (tools + unit + integration)
passed in all four builds with zero findings.

| Build | Compiler | Flags | Result |
|-------|----------|-------|--------|
| A: ASan + UBSan | clang | -fsanitize=address,undefined -fno-sanitize-recover=all -g -O1 | ★ CLEAN |
| B: LSan         | clang | -fsanitize=leak -fno-sanitize-recover=all -g -O1              | ★ CLEAN |
| C: GCC warnings | gcc   | -Wshadow -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef | ★ CLEAN |
| D: Clang warnings | clang | -Wshadow -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef | ★ CLEAN |

lib/advfs/ files reviewed (marked ★ in any future findings):
- ★ lib/advfs/advfs_bmt.c — BMT page I/O, mcell record scanning, chain walking
- ★ lib/advfs/advfs_extents.c — extent map resolution and walking
- ★ lib/userspace/advfs_io_posix.c — POSIX pread/pwrite I/O backend

### lib/extract-stage1 review — commit 131b427 — 2026-03-08

Second four-build matrix run against branch `lib/extract-stage1` at commit
`131b427`.  This is the first run in which `test_lib` and `test_regress_001`
were properly instrumented with sanitizer flags, due to the N4 CFLAGS fix
(`CFLAGS ?= ...` + `override CFLAGS +=` in `tests/unit/Makefile`).

Key changes reviewed:
- **V4 + N1**: `advfs_extent_walk()` and `advfs_extent_resolve()` signatures
  changed to accept a caller-provided `advfs_bmt_page_t *pg_buf` parameter,
  removing the 8 KB stack allocation from `struct ew_state`.
- **N2**: structural-error returns changed from `ADVFS_E_BAD_MAGIC` to
  `ADVFS_E_CORRUPT` at three sites in `advfs_extents.c`.
- **N4**: `tests/unit/Makefile` CFLAGS propagation fixed — sanitizer flags from
  parent make now reach `test_lib` and `test_regress_001` for the first time.
- **N5**: `__attribute__((format(printf, 1, 2)))` added to `fsck_err()` and
  `fsck_ok()` in `tools/fsck/main.c` to satisfy `-Wformat-nonliteral`.

All 9 unit test binaries and `test_full_pipeline` passed in all four builds.
`test_validate` returned exit 77 (SKIP) in all builds — this is expected
(test depends on a feature not yet implemented).

| Build | Compiler | Flags | Result |
|-------|----------|-------|--------|
| A: ASan + UBSan | clang | -fsanitize=address,undefined -fno-sanitize-recover=all -g -O1 | ★ CLEAN |
| B: LSan         | clang | -fsanitize=leak -fno-sanitize-recover=all -g -O1              | ★ CLEAN |
| C: GCC warnings | gcc   | -Wshadow -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef | ★ CLEAN |
| D: Clang warnings | clang | -Wshadow -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef | ★ CLEAN |

No new findings. Stack-frame fix (V4) is confirmed clean under ASan+UBSan.
LSan reports no leaks from the new caller-provided `pg_buf` pattern.

### main post-merge-repair review — 2026-03-08

Four-build matrix run against `main` at commit `2d35a45`
(`fix: repair fsck/main.c merge corruption — three bugs`).
This run confirms the merge-repaired codebase is clean.

Focus: `tools/fsck/main.c` — specifically `advfs_io_posix_init()` added
after `open()`.  fd lifecycle verified by inspection:
- `open()` at line 1417; returns immediately on failure (no fd to close)
- `advfs_io_posix_init(&ctx.io, &ctx.fd)` at line 1422
- single `close(ctx.fd)` at line 1463, reached on all post-open code paths
- check/repair functions accumulate errors in `g_errors` counter; no early
  exits after the open — fd is never leaked

LSan confirmed no fd leak.

| Build | Compiler | Flags | Result |
|-------|----------|-------|--------|
| A: ASan + UBSan | clang | -fsanitize=address,undefined -fno-sanitize-recover=all -g -O1 | ★ CLEAN |
| B: LSan         | clang | -fsanitize=leak -fno-sanitize-recover=all -g -O1              | ★ CLEAN |
| C: GCC warnings | gcc   | -Wshadow -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef | ★ CLEAN |
| D: Clang warnings | clang | -Wshadow -Wstrict-prototypes -Wdouble-promotion -Wformat=2 -Wundef | ★ CLEAN |

`test_validate` returned exit 77 (SKIP) in all builds — expected.
All other unit tests and `test_full_pipeline` passed.  No new findings.

---

## Column guide

| Column | Meaning |
|--------|---------|
| File | Source file relative to repo root, e.g. `tools/mkfs/main.c` |
| Function | C function name where the error occurred |
| Line | Line number at time of discovery (may drift with edits) |
| Sanitizer | `ASan`, `UBSan`, `LSan`, or combination |
| Bug class | One of: signed-overflow, unsigned-overflow, misaligned-read, misaligned-write, oob-read, oob-write, use-after-free, null-deref, stack-oob, memory-leak, fd-leak |
| Description | One-sentence description of the fault, including the sanitizer message excerpt |
| Fix | Commit hash that fixed it, `LSAN-FP` if confirmed false positive, or `open` if unfixed |

### LSAN-FP (LSan false positive) procedure
LSan may report allocations that are freed by the OS at process exit as leaks.
These are not real bugs.  To confirm and document a false positive:
1. Verify the allocation is on an exit path (e.g., the program exits without
   freeing a top-level context struct that holds no external resources).
2. Add a row to the Findings table with `Fix = LSAN-FP` and a description
   explaining why it is a false positive.
3. Suppress with `__lsan_ignore_object()` or an `.lsan_suppressions` file
   only after the LSAN-FP row is committed.
