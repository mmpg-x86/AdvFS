---
title: "See What You Write: Building the AdvFS Debugger"
date: 2026-03-07
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, advfsdb, testing, debugging]
series: advfs-netbsd
part: 4
---

The rule at the top of the Stage 2 spec is: do not implement the kernel module
until `advfsdb verify` exits 0 on a fresh mkfs image.  Not "probably correct"
— exit 0.  The kernel will trust the on-disk structures it finds.  If the
structures are wrong, the kernel crashes.  The debugger must tell you they are
right before the kernel ever sees them.

This is why the debugger comes before the filesystem.

---

## 1. Why the debugger comes first

Post 3 covered the `mkfs` offset bug: every structure was written at
`block × 512` instead of `block × 8192`, so the image was internally consistent
but laid out at the wrong addresses.  The test suite caught it because we
had written the test first — with `BLK_OFF(blk) = blk * ADVFS_PGSZ` hardcoded
in the test, not imported from mkfs.

`advfsdb` is that independent reader, promoted to a permanent tool.

The loop is:

1. `mkfs_advfs` writes an image.
2. `advfsdb verify` reads it with no shared code paths.
3. If both agree, the image is structurally sound.

Until that loop closes, you are not writing a filesystem — you are writing
bytes.  You can see the bytes with `xxd`, but you cannot navigate them.
`advfsdb` turns `block 32 as bmt` into a decoded RBMT page with labelled
fields, mcell chain pointers, and record types.  That is what "seeing what you
wrote" means.

---

## 2. Test-first applied to the layout walker

The Stage 2 architecture for `advfsdb` is the same discipline from Stage 1:
write the test, run it, watch it fail, fix the code, repeat.

The test that gates Stage 2a is `tests/unit/test_advfsdb_nav`.  Before we
built the navigation commands, we had `test_layout.c` — a 500-line test that
walks the full mcell chain on a clean image and verifies every structure it
touches.

`test_layout` checks six things, in order of increasing navigation depth:

**SBM integrity.**  The storage bitmap lives at block ~3248 on a 64 MiB image.
The test reads it directly (not via RBMT), checks that reserved blocks 0–31 are
marked allocated, confirms `stgCluster=16`, and verifies the XOR integrity field.
This is structure-local: no pointers followed.

**RBMT chain walk.**  Starting from RBMT page 0 at block 32, walk the cell-0
chain pointer, detect loops, verify `megaVersion=4`, confirm no duplicate chain
targets.  `freeMcellCnt=20` on a fresh 64 MiB image — exactly the number of
reserved cells that mkfs allocates.

**Tag directory.**  Navigate RBMT cell 2 (`BFM_BFSDIR`) → `BSR_XTNTS` →
first data block → tag directory page 0.  Verify anchor (slot 0), walk the
free list, check `numAllocTMaps=1` (one fileset), confirm slot 1 has
`ADVFS_TD_IN_USE` set.

**Fileset entry.**  Follow slot 1 `(vdIndex=1, mcell.page=0, mcell.cell=0)` →
BMT block 48 → mcell 0 → `BSR_BFS_ATTR`.  Verify `state=VALID`,
`setName="default"`, `cloneId=0`.

**Cross-references.**  All in-use tag slots have `vdIndex=1`; BMT block
references are within volume bounds; no duplicate mcell chain targets.

**Multi-image consistency.**  Run the same walker against `clean_8m.img`,
`clean_64m.img`, and `clean_256m.img`.  Verify that `vdBlkCnt` scales correctly:
1024, 8192, 32768 — in ADVFS page units (8192 bytes each).

The last group exists specifically to catch the `/ 512` vs `/ 8192` error from
post 3.  If mkfs ever regresses to using `ADVFS_BS_BLKSIZE` for volume block
count, group 6 fails with the exact wrong numbers.

---

## 3. What test_corrupt revealed

`test_corrupt.c` is 7 tests, each of which copies `clean_64m.img` to a
tmpfile, corrupts one field, calls the matching `advfs_*_validate()` function,
and checks the returned error code.

The table:

| Test                  | Field corrupted                | Expected              |
|-----------------------|--------------------------------|-----------------------|
| corrupt_magic         | `domain_root.magic = 0xDEADBEEF` | `ADVFS_E_BAD_MAGIC` |
| corrupt_version       | `domain_root.ods_version = 99` | `ADVFS_E_BAD_VERSION` |
| corrupt_crc           | `domain_root.crc32c ^= 1`     | `ADVFS_E_BAD_CHECKSUM`|
| corrupt_rbmt_version  | RBMT `megaVersion = 31`        | `ADVFS_E_BAD_VERSION` |
| corrupt_chain_oob     | `BSR_VD_ATTR vdIndex = 0`      | `ADVFS_E_CORRUPT`     |
| corrupt_tag_inuse     | slot 1 `seqNo &= ~IN_USE`      | `ADVFS_E_CORRUPT`     |
| corrupt_fileset_state | `fileset_entry.state = 99`     | `ADVFS_E_CORRUPT`     |

Six of the seven were straightforward.  The `chain_oob` test required a
design decision.

The original spec said: corrupt `nextVdIndex = 255`, verify chain walk detects
OOB.  The problem: `nextVdIndex` has no dedicated validator in `ods_validate.h`.
Bounds checking on chain pointers requires a full chain walk with access to the
volume's block count — that is `advfsdb` logic, not `ods_validate.h` logic.
The header is for structure-local validation only.

So we tested the adjacent concern: `advfs_vol_attr_validate()` checks that
`vdIndex` is in range [1, `ADVFS_MAX_VDS`].  Setting `vdIndex = 0` (below the
valid range) triggers `ADVFS_E_CORRUPT` immediately, no chain walk required.
The test comment documents the substitution explicitly.

The insight: the validators in `ods_validate.h` are deliberately local.
They check what they can check without I/O — magic, version, checksum, field
ranges.  Structural integrity across multiple pages (chain loops, dangling
pointers, cross-reference consistency) belongs to the layer above.  Writing
`test_corrupt` made that boundary visible.

---

## 4. advfsdb tag/ls/dir — walking a live image

With `test_layout` green, we added three navigation commands to `advfsdb`.

### tag \<n\>

`tag 1` looks up slot 1 in the tag directory, prints the record, then walks the
mcell chain and dumps each cell's records.

```
$ ./tools/advfsdb/advfsdb /tmp/test.img tag 1
Tag 1:
  seqNo    0x8001 (IN_USE)
  vdIndex  1
  bfMCId   {page=0 cell=0}

Mcell chain (BMT first block 48):
  Cell {pg=0 cell=0}:
    tag       {num=1 seq=0x00008001}
    bfSetTag  {num=4294967294 seq=0x00000000}
    nextMCId  {page=0 cell=0} nextVdIndex=0
    rec: type=BFS_ATTR     ( 8) bCnt=220
      state=1 name="default" cloneId=0
```

Tag 1 is the default fileset.  `seqNo=0x8001`: the high bit (`0x8000`) is
`ADVFS_TD_IN_USE`, and the low 15 bits (`0x0001`) are the sequence number.
`bfSetTag.num=4294967294` is `0xFFFFFFFE` — the `BSR_BFS_ATTR` record for the
fileset itself.  `nextVdIndex=0` terminates the chain.

`tag 2` would be the root directory — but on a fresh image, mkfs has not
allocated it yet:

```
$ ./tools/advfsdb/advfsdb /tmp/test.img tag 2
Tag 2: not allocated
```

This is correct and expected.  The root directory is created when the filesystem
is first mounted, not by mkfs.  `advfsdb ls` handles this gracefully.

### ls

`ls` calls `cmd_dir_by_tag(ctx, 2)` — look up tag 2, walk its extent map, read
each directory block, and print entries.

```
$ ./tools/advfsdb/advfsdb /tmp/test.img ls
(tag 2 not allocated; directory is empty)
```

On a live (mounted, populated) image the output would show directory entries.
On a fresh mkfs image it terminates cleanly with exit 0.  The Stage 2 gate
needs `ls` to exit 0, not necessarily to list anything — because the gate image
is a fresh mkfs image with no files.

### verify

The full verify output, for reference:

```
$ ./tools/advfsdb/advfsdb /tmp/test.img verify
[OK]  fake_sb: MSFS_MAGIC at +1372
[OK]  domain_root: magic=0x11081953 version=4 crc32c=ok
[OK]  vol_member[0]: vdIndex=1 state=MOUNTED(1) vdBlkCnt=8192 stgCluster=16
[OK]  RBMT page 0: megaVersion=4 freeMcellCnt=20
[OK]  BSR_VD_ATTR (cell 6): vdIndex=1 state=MOUNTED(1) vdBlkCnt=8192
[OK]  BSR_DMN_ATTR (cell 6): bfDomainId={1772943479,539102} maxVds=1
[OK]  BSR_DMN_MATTR (cell 6): seqNum=1 vdCnt=1 recoveryFailed=0
[OK]  tagdir page 0 (block 96): nextFreeMap=2 numAllocTMaps=1
[OK]  tagdir slot 1: seqNo=0x8001 vdIndex=1
[OK]  BSR_BFS_ATTR: state=1 name="default" cloneId=0
verify: OK
```

Ten checks, all `[OK]`.  This is the Stage 1 gate passing.

---

## 5. The QA script ties it together

All of this — build, mkfs, byte checks, verify, commands, unit tests,
header compile — runs in one script:

```
$ make qa
─────────────────────────────────────────────
STEP 1 — Build
  [OK]  tools/mkfs
  [OK]  tools/advfsdb
  [OK]  tests/unit/test_mkfs
  [OK]  tests/unit/test_layout
  [OK]  tests/unit/test_corrupt
  → PASS
─────────────────────────────────────────────
STEP 2 — mkfs geometry
  [OK]  mkfs_advfs exited 0
  [OK]  image size 67108864 bytes (expected 67108864)
  → PASS
─────────────────────────────────────────────
STEP 3 — Byte-level sanity
  [OK]  MSFS_MAGIC at +1372: 0x11081953 (want 0x11081953)
  [OK]  domain_root.magic: 0x11081953 (want 0x11081953)
  [OK]  domain_root.ods_version: 4 (want 3..4)
  [OK]  domain_root.rbmt_blk: 32 (want 32)
  [OK]  RBMT block not all-zero: ok
  → PASS
─────────────────────────────────────────────
STEP 4 — advfsdb verify
  [OK]  all verify lines are [OK]
  verify: OK
  → PASS
─────────────────────────────────────────────
STEP 5 — advfsdb commands
  [OK]  advfsdb domain
  [OK]  advfsdb volumes
  [OK]  advfsdb block 16
  [OK]  advfsdb block 32 as bmt
  → PASS
─────────────────────────────────────────────
STEP 6 — Unit tests
  [OK]  test_mkfs
  [OK]  test_layout
  [OK]  test_corrupt
  → PASS
─────────────────────────────────────────────
STEP 7 — Header compile
  [OK]  all headers compile -std=c99 -Wall -Wextra -pedantic -Werror
  Headers OK
  → PASS

┌─────────────────────┬────────┐
│ Check               │ Result │
├─────────────────────┼────────┤
│ build               │  PASS  │
│ mkfs geometry       │  PASS  │
│ byte sanity         │  PASS  │
│ advfsdb verify      │  PASS  │
│ advfsdb commands    │  PASS  │
│ unit tests          │  PASS  │
│ header compile      │  PASS  │
└─────────────────────┴────────┘

Overall: PASS (7/7)
```

The script is 390 lines of bash.  Step 3 embeds a Python heredoc for the
byte-level checks — the external perspective that catches offset bugs the C code
can hide from itself.  Step 4 filters `advfsdb verify` output: any line that
doesn't start with `[OK]` or `verify: OK` is a failure.

The point of the script is that it is a single exit code.  Before pushing
any branch, `make qa` must exit 0.  No exceptions.  The checks are cheap
(under 5 seconds total) and they catch the entire class of bugs from post 3.

---

## 6. What comes next

**fsck_advfs** is the verify logic promoted to a standalone tool with repair
capability.  The `advfsdb verify` command already contains the structural
checks; `fsck_advfs --verify` will reuse the same code path via a shared
library function in `lib/userspace/advfs_fsck.c`.  The verify pass is essentially
done — what remains is the repair logic and the preen mode.

**advfs_replay** is the journal replay reference implementation.  The kernel's
journal code must produce identical results.  Before implementing it, we need
`advfsdb log` — the ability to display journal records from a live image.
That command doesn't exist yet; it is Stage 2c.

**The kernel module** is the reason for all of this.  Every tool and test built
so far exists to define what "correct" means before the kernel has to decide at
mount time.  The on-disk format is documented in `include/advfs/ods.h`.  The
validators are in `ods_validate.h`.  The reference writer is `mkfs_advfs`.  The
reference reader is `advfsdb`.  When the kernel reads a block, it has ground
truth to check against.

The next post covers `fsck_advfs --verify` and the first time a real
(pre-existing, HP-UX-era) AdvFS image passes the structural checks.

---

*Commits: `tools/advfsdb-nav` branch.  `tools/advfsdb/main.c` only.
`test_layout.c` and `test_corrupt.c` are on the `tests/image-fixtures` branch.
The QA script is on `tools/qa-check`.  All three merge cleanly to `main`.*
