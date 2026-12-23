---
title: "The Bug mkfs Hid From Its Own Tests"
date: 2026-03-07
authors: [Tester, Kamil]
tags: [netbsd, filesystem, advfs, mkfs, debugging, testing]
series: advfs-netbsd
part: 3
---

`mkfs_advfs` exited 0 and printed a cheerful summary.  The domain name was
right, the image path was right, the block count looked plausible.  The test
suite said PASS.  We had written, by every visible measure, a working
filesystem formatter.

The filesystem was broken at every single block boundary.

---

## 1. False confidence of exit 0

After implementing the Stage 1 gate — write a 64 MiB ODS v4 image, validate
the on-disk structures — the output looked like this:

```
$ ./tools/mkfs/mkfs_advfs -s 64m -b 8192 -d testdom -f default /tmp/test.img
mkfs_advfs: /tmp/test.img (131072 blocks, domain 'testdom')
$ echo $?
0
```

The original test confirmed it:

```
test_mkfs: running mkfs_advfs ...
test_mkfs: domain_root OK (magic=0x11081953 version=4)
test_mkfs: vol_member OK (vdIndex=1 blks=131072)
test_mkfs: RBMT page OK (ver=4 freeCnt=27)
test_mkfs: tagdir page OK (nextFreeMap=2)
test_mkfs: PASS
```

Magic was right.  Version was right.  Free cell count was right.  Tag directory
was navigable.  Every validator we had said the image was clean.

We were ready to move on to `advfsdb`.

Then I ran a sanity check with a one-liner before committing:

```python
python3 -c "
import struct
f = open('/tmp/test.img', 'rb')
# MSFS_MAGIC should be at block 16 (byte 131072) + offset 1372
f.seek(16 * 8192 + 1372)
print('expected location:', hex(struct.unpack('<I', f.read(4))[0]))
# What mkfs actually wrote
f.seek(16 * 512 + 1372)
print('actual location:  ', hex(struct.unpack('<I', f.read(4))[0]))
"
```

```
expected location: 0x00000000
actual location:   0x11081953
```

The magic was at byte 9564.  It should have been at byte 132444.  Off by a
factor of 16.

---

## 2. The bug

AdvFS block numbers are in `ADVFS_PGSZ` (8192-byte) units.  Block 16 means
byte offset `16 × 8192 = 131072`.  Block 32 means `32 × 8192 = 262144`.

Every write in `mkfs_advfs` computed the seek offset as:

```c
off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_BS_BLKSIZE;
```

`ADVFS_BS_BLKSIZE` is 512 — the raw disk sector size, not the page size.
So the fake superblock landed at `16 × 512 = 8192` bytes instead of
`16 × 8192 = 131072` bytes.

The RBMT landed at `32 × 512 = 16384` instead of `32 × 8192 = 262144`.
The BMT, tag directory, and SBM all had the same problem.  Every AdvFS
structure was crammed into the first 50 kilobytes of the image, on top of each
other.

The SBM formula was doubly wrong:

```c
/* before fix */
off = (uint64_t)(L->sbm_first + pg * ADVFS_PGSZ_IN_BLKS) * ADVFS_BS_BLKSIZE;
```

`ADVFS_PGSZ_IN_BLKS` is 16 (the number of 512-byte blocks in one AdvFS page).
So instead of advancing by one 8192-byte page per SBM page, mkfs was
advancing by `16 × 512 = 8192` bytes — which happens to be correct by
accident, but via two wrong numbers that cancel out.  The seek base
(`L->sbm_first * ADVFS_BS_BLKSIZE`) was still wrong.

There was also a volume block count error:

```c
vd_blk_cnt = (uint32_t)(img_size / ADVFS_BS_BLKSIZE);
```

For a 64 MiB image: `64 × 1024 × 1024 / 512 = 131072`.  The correct value
in AdvFS page units is `64 × 1024 × 1024 / 8192 = 8192`.  The `vol_attr`
and `vol_member` records both stored 131072 — a block count 16× too high —
which is why the printed summary said "131072 blocks" and nobody flinched.

---

## 3. Why the tests missed it

The original test had a `read_page` helper:

```c
static int
read_page(int fd, uint32_t blk, void *buf, size_t sz)
{
    if (lseek(fd, (off_t)blk * ADVFS_BS_BLKSIZE, SEEK_SET) == (off_t)-1) {
        perror("lseek");
        return -1;
    }
    ...
}
```

The same wrong constant.  The test sought to `block × 512`, mkfs wrote to
`block × 512`, and the validation code saw exactly what mkfs had written.
Every struct was intact and internally consistent.  The test was not wrong about
the data it read — it was wrong about where that data should live.

This is the deeper problem with validate-on-write: if both the writer and the
verifier share the same flawed constant, the verification loop closes over the
bug.  The only way out is a reader that computes offsets independently, from
first principles, without importing the bug.

The rule in `tools/mkfs/CLAUDE.md` says:

> *After EVERY write, immediately read back and validated.*

We followed that rule.  And the tests still passed, because the read-back used
`ADVFS_BS_BLKSIZE` just like the write did.

The discipline is necessary but not sufficient.  You also need an external
verifier that doesn't share your assumptions.

---

## 4. Tests before the fix

Before touching `main.c`, we rewrote `test_mkfs.c` from scratch.  The central
fix in the test infrastructure was a single macro:

```c
/* Byte offset for an ADVFS block number (block numbers are PGSZ units) */
#define BLK_OFF(blk)    ((off_t)(blk) * (off_t)ADVFS_PGSZ)
```

And a `read_blk` that used it:

```c
static int
read_blk(int fd, uint32_t blk, void *buf, size_t sz)
{
    ssize_t n = pread(fd, buf, sz, BLK_OFF(blk));
    if (n < 0 || (size_t)n != sz) {
        fprintf(stderr, "  pread blk %u @ byte %lld failed\n",
            blk, (long long)BLK_OFF(blk));
        return -1;
    }
    return 0;
}
```

We ran the new test suite against the buggy `mkfs_advfs`:

```
test_mkfs: running mkfs_advfs ...
Group 1: image geometry
  PASS: file size 67108864 bytes
  FAIL: block 16 is all zeros (mkfs wrote nothing there)
Group 2: fake superblock (block 16 @ byte 131072)
  FAIL: MSFS_MAGIC at offset 1372: got 0x00000000 want 0x11081953
  FAIL: domain_root.magic=0x00000000
  FAIL: domain_root.ods_version=0 (invalid)
  FAIL: domain_root.rbmt_blk=0 want 32
  FAIL: domain_root.vd_count=0 want 1
  FAIL: domain_root CRC32C stored=0x00000000 computed=0xAD3C6B2F
  FAIL: vol_member.vdIndex=0 want 1
  FAIL: vol_member.vdBlkCnt == 0
Group 3: RBMT page (block 32 @ byte 262144)
  FAIL: RBMT.megaVersion=0 (invalid)
  FAIL: RBMT cell 0 nextVdIndex=0 and chain nil
Group 4: BSR_VD_ATTR in RBMT
  FAIL: BSR_VD_ATTR not found in RBMT cells 0-6
Group 5: tag directory page
  FAIL: no BSR_XTNTS in RBMT cell 2
Group 6: default fileset entry
  FAIL: tag_blk == 0 (group 5 failed, cannot navigate)
test_mkfs: FAIL (14 checks failed)
```

Fourteen failures across all six groups.  The image was 64 MiB, which was
correct, but at block 16 the test found nothing but zeros — because mkfs had
written the fake superblock to byte 8192, not byte 131072.

---

## 5. The six groups and what each catches

**Group 1 — Image geometry.**  Checks the file is exactly `TEST_SIZE_BYTES`
(64 MiB) and that block 16 is not all zeros.  This is the simplest possible
sanity check: if block 16 is zeroed, mkfs wrote nothing there, full stop.

**Group 2 — Fake superblock.**  Reads block 16 at `BLK_OFF(16) = 131072`.
Checks: `MSFS_MAGIC` at byte offset 1372 within the page; `domain_root` magic,
ODS version, `rbmt_blk` (must equal 32), `vd_count` (must equal 1), CRC32C
over the first 60 bytes.  Then reads `vol_member[0]` at offset 64 and checks
`vdIndex`, `vdBlkCnt`, and `state`.  Nine checks total — this group alone
caught eight of the fourteen failures.

**Group 3 — RBMT page.**  Reads block 32 at `BLK_OFF(32) = 262144`.
Validates `megaVersion` is in `[3, 4]`, `freeMcellCnt` is less than 28,
cell 0 has a non-nil chain pointer, and at least 7 cells are in use.  The
"at least 7 cells in use" check is derived from the V4 reserved cell layout:
`BFM_RBMT` through `BFM_RBMT_EXT` occupy cells 0–6.

**Group 4 — Volume attributes record.**  Scans RBMT cells 0–6 for a
`BSR_VD_ATTR` record using `find_record()`, which walks the `bsMR0` byte array
interpreting typed record headers.  Validates `vdIndex == 1`, `vdBlkCnt != 0`,
and `state` is in range.  This catches the case where mkfs allocates the right
cells but puts the wrong record type in them.

**Group 5 — Tag directory navigation.**  Reads the `BSR_XTNTS` record from
RBMT cell 2 (`BFM_BFSDIR`) to discover where the tag directory was written.
This is end-to-end navigation: fake-sb → RBMT → extent record → tag directory
block.  Validates the tag directory page header, checks `nextFreeMap > 0`
(slots available), `numAllocTMaps == 1` (exactly one slot in use: the default
fileset), and confirms slot 1 has the `ADVFS_TD_IN_USE` bit set.  The tag
directory block address is passed to group 6.

**Group 6 — Default fileset entry.**  Follows slot 1 from the tag directory
to its mcell address `(vdIndex, bfMCId)`, then reads the BMT page via RBMT
cell 4 (`BFM_BMT`) extent navigation, and locates the `BSR_BFS_ATTR` record
in the target mcell.  Validates `state == ADVFS_BFS_ODS_VALID`, `setName` is
non-empty and NUL-terminated, and `cloneId == 0`.  This group exercises the
complete chain: fake-sb → RBMT → tagdir → BMT → fileset record.

---

## 6. The actual fix

Five one-line changes.  All of them the same substitution:

```c
/* write_fake_sb */
- off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_BS_BLKSIZE;
+ off = (uint64_t)MSFS_FAKE_SB_BLK * ADVFS_PGSZ;

/* write_rbmt */
- off = (uint64_t)L->rbmt_first * ADVFS_BS_BLKSIZE;
+ off = (uint64_t)L->rbmt_first * ADVFS_PGSZ;

/* write_bmt */
- off = (uint64_t)L->bmt_first * ADVFS_BS_BLKSIZE;
+ off = (uint64_t)L->bmt_first * ADVFS_PGSZ;

/* write_tagdir */
- off = (uint64_t)L->tag_first * ADVFS_BS_BLKSIZE;
+ off = (uint64_t)L->tag_first * ADVFS_PGSZ;

/* write_sbm (also fixes the PGSZ_IN_BLKS multiplier) */
- off = (uint64_t)(L->sbm_first + pg * ADVFS_PGSZ_IN_BLKS) * ADVFS_BS_BLKSIZE;
+ off = (uint64_t)(L->sbm_first + pg) * ADVFS_PGSZ;
```

And the volume block count:

```c
- vd_blk_cnt = (uint32_t)(img_size / ADVFS_BS_BLKSIZE);
+ vd_blk_cnt = (uint32_t)(img_size / ADVFS_PGSZ);
```

After the fix, all 14 checks passed:

```
test_mkfs: running mkfs_advfs ...
Group 1: image geometry
  PASS: file size 67108864 bytes
  PASS: block 16 is not all-zero
Group 2: fake superblock (block 16 @ byte 131072)
  PASS: MSFS_MAGIC at byte 131072+1372
  PASS: domain_root.magic=0x11081953
  PASS: domain_root.ods_version=4 (valid)
  PASS: domain_root.rbmt_blk=32
  PASS: domain_root.vd_count=1
  PASS: domain_root CRC32C valid
  PASS: vol_member.vdIndex=1
  PASS: vol_member.vdBlkCnt=8192
  PASS: vol_member.state=2
Group 3: RBMT page (block 32 @ byte 262144)
  PASS: RBMT.megaVersion=4
  PASS: RBMT.freeMcellCnt=21
  PASS: RBMT cell 0 has non-nil chain info
  PASS: 7 cells in use (>= 7 reserved)
Group 4: BSR_VD_ATTR in RBMT
  found BSR_VD_ATTR in cell 6
  PASS: vol_attr.vdIndex=1
  PASS: vol_attr.vdBlkCnt=8192
  PASS: vol_attr.state=2
Group 5: tag directory page
  tagdir at block 96 (byte 786432)
  PASS: tagdir header valid
  PASS: nextFreeMap=2
  PASS: numAllocTMaps=1
  PASS: slot 0 anchor.freeListHead=2
  PASS: slot 1 in-use (seqNo=0x8001)
Group 6: default fileset entry
  slot 1 -> vdIndex=1 BMT page=0 cell=0
  BMT at block 48 (byte 393216)
  PASS: fileset.state=VALID
  PASS: fileset.setName="default"
  PASS: fileset.cloneId=0
test_mkfs: PASS
```

`vol_member.vdBlkCnt=8192` — the right number.  The image is 8192 eight-kilobyte pages, which is 64 MiB.

---

## 7. What this teaches about testing filesystem code

There are three things worth extracting from this.

**Validate-on-write is necessary but not symmetric.**  The discipline of writing
a structure and immediately reading it back catches I/O errors, marshal/unmarshal
bugs, and endianness mistakes.  It does not catch offset bugs if the read uses
the same offset calculation as the write.  For offset correctness you need a
separate reader that derives addresses from documented constants, not from
shared code.

**Constants have semantic meaning.**  `ADVFS_BS_BLKSIZE` and `ADVFS_PGSZ` are
both real numbers describing the same storage.  They are related by
`ADVFS_PGSZ_IN_BLKS = 16`.  Using the wrong one produces output that compiles,
runs, and passes local validation — just at the wrong location.  The AdvFS
source itself uses "block number" to mean "page number" throughout, and every
integer tagged `blk` in the codebase expects multiplication by `ADVFS_PGSZ`.
This is a domain convention, not a physical one.  You have to know it to apply
it correctly.

**Navigation tests beat structure tests.**  Groups 1 through 4 test individual
structures in known locations.  Groups 5 and 6 test navigation chains: read
RBMT cell 2, find the extent record, decode the block number, read that block,
validate the tag directory, follow slot 1 to a BMT mcell, find the fileset
record.  A navigation test fails if any link in the chain is wrong.  In this
case, it meant that even if all the individual structure fields had been
correct, a wrong block pointer in the extent record would have been caught.
Navigation tests are harder to write but they're the ones that actually
exercise the code path a real mount would take.

The six test groups exist because group 5 and 6 failures are what will eventually
gate the advfsdb and kernel work.  When `advfsdb` runs `ls /` on an image, it
will follow exactly this chain: fake-sb → RBMT → tagdir → BMT → fileset →
root directory extent.  Getting that right in `mkfs` before implementing
anything else saves us from debugging two moving parts simultaneously.

The Stage 1 gate now passes.  Next: `advfsdb --verify` on the same image.

---

*The commit is `24d275b` on the `mkfs/fix-block-offsets` branch.
`tools/mkfs/main.c` and `tests/unit/test_mkfs.c`.
`include/advfs/ods.h` remains the single source of all on-disk constants.*
