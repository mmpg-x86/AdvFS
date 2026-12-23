# CLAUDE.md — TestAgent (tests/)

## Your Job
Two parallel workstreams:
1. Unit tests for libadvfs_core (tests/unit/) — starts at Stage 1
2. Port xfstests to advfs-tests (tests/advfs-tests/) — starts at Stage 1, runs on VM

## Unit Tests (tests/unit/)
Plain C, compile and run on Debian host. No VM needed.
Each test is a standalone binary that exits 0 (pass) or non-zero (fail).

Required tests (build stubs immediately, implement as stages complete):
  test_ods          -- compile ods.h clean; check struct sizes with static_assert
  test_mkfs         -- Stage 1 gate: create image, verify, ls /
  test_advfsdb_nav  -- Stage 2a gate: navigate reference image and mkfs image
  test_validate     -- bit-flip every protected field in every struct, verify rejection
  test_replay       -- Stage 3 gate: replay dirty image, fsck verify clean
  test_fuzz_replay  -- fuzz journal records (libFuzzer or afl), no crash allowed

Build: make -C tests/unit
Run:   make -C tests/unit check

## advfs-tests (tests/advfs-tests/) — xfstests Port
Fork of xfstests adapted for NetBSD. Runs on the VM.

### Setup
The test framework needs two configured block devices on the VM:
  TEST_DEV   = /dev/vnd0  (filesystem under test)
  SCRATCH_DEV = /dev/vnd1 (scratch, wiped between tests)
Create both as image files and configure with vnconfig on VM.

### Running tests on VM
  make -C tests/advfs-tests run-p0   # P0: generic/001-050, gate for Stage 4a
  make -C tests/advfs-tests run-p1   # P1: generic/051-200, gate for Stage 4b
  make -C tests/advfs-tests run-all  # everything

### Porting priority
P0 (must have, Stage 4a gate):
  generic/001-050: basic create/read/write/stat/rename/unlink

P1 (Stage 4b gate):
  generic/051-100: mkdir/rmdir/readdir/large-dir
  generic/101-150: link/symlink/hardlink
  generic/151-200: truncate/extend/sparse files

P2 (after Stage 4b):
  generic/201-250: permissions/ownership
  generic/251-300: mmap/msync
  generic/301-350: fsync/crash consistency

P3 (stretch):
  tests/advfs/001+: AdvFS-specific tests (domain ops, multi-volume, fileset)

### NetBSD compat layer
Linux-specific calls that need replacing:
  fallocate()          -- no equivalent, skip or use ftruncate
  ioctl FS_IOC_*       -- replace with NetBSD ioctl equivalents
  O_DIRECT             -- NetBSD uses different direct I/O interface
  /proc/self/fd/       -- use /dev/fd/ on NetBSD
Add skip guards in tests/advfs-tests/common/rc.netbsd for anything unportable.

## CI Pipeline
Every PR triggers:
  1. make -C tests/unit check          (on Debian host, no VM needed)
  2. make -C tools/mkfs && make -C tools/advfsdb  (standalone build check)
  3. If kernel changes: deploy to VM, run-p0

See scripts/ci.sh for the full pipeline script.
