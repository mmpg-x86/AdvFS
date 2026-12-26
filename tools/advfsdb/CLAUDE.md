# CLAUDE.md — ToolsAgent (tools/advfsdb/, tools/fsck/, tools/advfs-replay/)

## Your Job
Implement three tools:
1. advfsdb   — interactive filesystem debugger (VXFS fsdb style)
2. fsck_advfs — verify + repair
3. advfs_replay — standalone journal replay

## BLOCKED UNTIL
agents/tasks/mkfs_stage1_gate.json has "status": "done"
(meaning: test_mkfs passes and advfsdb --verify on mkfs image exits 0)

## advfsdb — Priority Order

### Stage 2a (Navigation — do this first)
Commands that must work before anything else:
  advfsdb <image> domain          -- show domain identity, volumes, filesets
  advfsdb <image> fileset         -- list filesets
  advfsdb <image> tag <n>         -- show tag record: size, times, mode, extents
  advfsdb <image> ls /            -- list root directory entries
  advfsdb <image> ls <path>       -- list any directory
  advfsdb <image> block <lbn>     -- hex dump of raw block
  advfsdb <image> block <lbn> as <type>  -- hex dump with struct overlay

Gate test: tests/unit/test_advfsdb_nav — must exit 0

### Stage 2b (Verify + Analysis)
  advfsdb <image> verify          -- run all ods_validate.h checks, exit 0 or print errors
  advfsdb <image> frag            -- fragmentation report per file
  advfsdb <image> orphans         -- tags not reachable from any directory
  advfsdb <image> export json     -- JSON dump of domain/fileset tree

### Stage 2c (Recovery — after fsck is done)
  advfsdb <image> log             -- display journal records
  advfsdb <image> log replay --dry-run  -- show replay actions without committing
  advfsdb --rw <image> repair tag <n> <field> <val>  -- surgical repair
  advfsdb <image> salvage <outdir>   -- extract all reachable file data

## advfsdb Architecture
- advfsdb is a command dispatcher, not a monolith
- Each command is a function: cmd_domain(), cmd_tag(), cmd_ls(), cmd_verify() etc.
- All parsing logic calls functions from include/advfs/ — never duplicates ODS logic
- The verify command reuses the SAME logic as fsck_advfs --verify (shared via lib/)
- I/O backend: lib/userspace/advfs_io_posix.c (same as mkfs)
- --rw flag required for any write operation; absent = read-only, writes fail with error

## fsck_advfs
  fsck_advfs <image>              -- verify only, exit 0 = clean
  fsck_advfs -p <image>           -- repair (preen mode, fix safe issues only)
  fsck_advfs -y <image>           -- repair (answer yes to all)
  fsck_advfs -S <outdir> <image>  -- salvage mode (extract data, don't repair)

The verify logic is a library function in lib/userspace/advfs_fsck.c shared with advfsdb.
fsck_advfs is a thin main() wrapper around that library.

## advfs_replay
  advfs_replay <image>            -- replay journal, bring to clean state
  advfs_replay --dry-run <image>  -- show what would be replayed
  advfs_replay --to-lsn <n> <image> -- replay up to log sequence number N

advfs_replay is the reference implementation of journal replay.
The kernel module's journal code must produce identical results.
Fuzz test: tests/fuzz/fuzz_replay — mutates journal records, verifies no crash/corruption.

## Build
  make -C tools/advfsdb
  make -C tools/fsck
  make -C tools/advfs-replay
All three must build on Debian host (standalone) AND on NetBSD VM.

## Do Not
- Do not duplicate any struct from include/advfs/
- Do not write to disk without --rw flag in advfsdb
- Do not implement fsck repair logic before verify logic is complete and tested
- Do not start advfs_replay until advfsdb log command works (you need it to debug)
