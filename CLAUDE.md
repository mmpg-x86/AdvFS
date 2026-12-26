# CLAUDE.md — AdvFS NetBSD Port (fs_research)

## Project
Port AdvFS (DEC Tru64 Advanced File System) to Linux and NetBSD 10.1.
Current work is the Linux kernel module; the NetBSD kernel module stays a goal.
Stage A: legacy on-disk format, full read-write, eventual upstream.
Stage B: NVMe-optimised format (future, not in scope until Stage A is stable).

FreeBSD is explicitly out of scope. Targets are: Linux (current kernel work), NetBSD (kernel goal after Linux).

### High-level roadmap

| Stage | Goal | Status |
|-------|------|--------|
| 0–8   | ODS, tools, tests | done |
| 9a    | FUSE read-only (NetBSD puffs) | not current work |
| 9b    | Real Tru64 volumes, read-only mount (Linux) | done, on main |
| 10    | NetBSD kernel module | goal, planned after Linux is ready for upstream |
| 11    | Linux kernel module | CURRENT WORK, on main |
| 12    | Benchmarks vs ext4/XFS | talk payoff |

The steps and pull requests are in
[docs/40_design/linux_production_roadmap.md](docs/40_design/linux_production_roadmap.md).

## Environment

### Host
- Debian, working directory: ~/research/advfs/
- This repo: ~/research/advfs/fs_research/
- Reference source (OG AdvFS NetBSD port work): ALREADY CLONED at src/sys/external/gpl2/msfs/dist/msfs/ — DO NOT clone anything
- Shared dir between host and VM: ~/research/advfs/shared/ (mount inside VM: mount_9p host_shared /mnt/shared)

### VM (NetBSD 10.1 amd64 under QEMU)
- Start:  cd ~/research/advfs && make start
- Stop:   cd ~/research/advfs && make stop
- SSH:    ssh -p 2222 -i ~/.ssh/netbsd_vm -o StrictHostKeyChecking=no root@localhost
- Run command on VM: ssh -p 2222 -i ~/.ssh/netbsd_vm -o StrictHostKeyChecking=no root@localhost "command"
- Serial console: telnet localhost 4444
- QEMU monitor: telnet localhost 4445
- Guest IP: 10.0.2.15, SSH port forwarded to host localhost:2222
- pkgsrc PATH on VM: always use /usr/pkg/bin and /usr/pkg/sbin, or export PATH=$PATH:/usr/pkg/bin:/usr/pkg/sbin

### Building on VM
Copy to shared dir first, then build on VM:
  cp -r ~/research/advfs/fs_research/tools/mkfs ~/research/advfs/shared/
  ssh -p 2222 -i ~/.ssh/netbsd_vm root@localhost "cd /mnt/shared/mkfs && make"

Or use the scripts/build-on-vm.sh helper (see scripts/).

---

## Non-Negotiable Rules

### 1. One definition, everywhere
All on-disk struct definitions live ONLY in include/advfs/ods.h.
The kernel module, mkfs, advfsdb, and fsck all #include that file.
NEVER copy or redefine a struct in another file.

### 2. Validate every read
Every structure read from disk must pass its advfs_*_validate() function
before any field is trusted. No exceptions, not even in mkfs.

### 3. No OS calls in include/advfs/
Headers under include/advfs/ must compile standalone with:
  cc -std=c99 -Wall -Wextra -pedantic -c include/advfs/ods.h
Only <stdint.h>, <stddef.h>, <stdbool.h> are allowed. No libc, no kernel headers,
no malloc, no printf, no file I/O. I/O is injected via advfs_io_ops_t only.

### 4. Naming follows the OG code conventions
The reference code at https://github.com/advfs-netbsd/src branch advfs-2 uses:
  bfAccessT, bsXxxT style for Tru64-origin types
  bs_*.c / bs_*.h for bitfile storage layer
  fs_*.c / fs_*.h for filesystem layer
For NEW code in this repo use the cleaner NetBSD-style names:
  advfs_vol_header_t  (not bsVdAttrT)
  advfs_tag_t         (not bfTagT)
  advfs_domain_t      (not bfDomainT)
BUT: when wrapping or referencing OG code, add a comment pointing to the
original type name so the mapping is traceable.
See docs/30_netbsd_port/naming_map.md for the full mapping table.

### 5. NetBSD KNF style for all C code
Tabs not spaces. Opening brace on same line for functions is WRONG in KNF —
brace goes on next line. See docs/30_netbsd_port/knf.md.
Check with: cd ~/research/advfs/fs_research && make lint

### 6. Validate-on-write in mkfs
Every structure mkfs writes must be immediately read back and validated:
  write_structure(); read_back(); assert(validate() == 0);
This is not optional during development. Use -DADVFS_MKFS_PARANOID=0 to disable
in CI only after the full test suite passes.

### 7. Commit discipline
One logical change per commit. Format:
  component: short description (72 chars max)
  Examples:
    ods: add advfs_vol_header_t with CRC32C checksum field
    mkfs: write volume header, validate on write
    advfsdb: implement 'domain' command for domain root navigation
Never commit broken builds. Never commit to main — always use a feature branch.
Branch naming: spec/*, mkfs/*, tools/*, kernel/*, tests/*

### 8. Task queue is ground truth
The task queue is local-only (not published): _localreviews/agents/tasks/.
Before doing anything, read your task file there.
When complete: set "status": "done" in the JSON, then commit your work and open a PR.
PRs need: passing CI (make test), no lint errors, task JSON marked done.

### 9. Every commit gets a sashiko review
Run `make hooks` once per clone. The post-commit hook reviews each commit with
sashiko (linux profile for advfs-linux/, bsd profile for advfs-bsd/ and portable
code, both for include/advfs/ and lib/advfs/); pre-push refuses commits without a
clean review. Fix or waive findings as described in docs/process/devflow.md.
AI review output stays in _localreviews/ and is never committed.

### 10. Every source file is GPL-2.0-only
Each new .c, .h, script and Makefile starts with
`SPDX-License-Identifier: GPL-2.0-only` (line 2 after `/* $NetBSD$ */` or a
shebang, otherwise line 1). Never copy code under another license into the tree
without asking; HP's AdvFS source is GPLv2 only, so code derived from it cannot
be relicensed.

---

## Dependency Order — Enforced by Task Queue

```
include/advfs/ods.h           <- SpecAgent, Stage 0
         |
    tools/mkfs                <- mkfsAgent, Stage 1  (BLOCKED until ods.h structs exist)
         |
    tools/advfsdb             <- ToolsAgent, Stage 2 (BLOCKED until mkfs gate passes)
         |
    tools/fsck + tools/advfs-replay <- ToolsAgent, Stage 3 (BLOCKED until advfsdb gate passes)
         |
    advfs-bsd/module                 <- KernelAgent, Stage 4 (BLOCKED until Stage 3 gate passes)
```
tests/unit and tests/advfs-tests run in parallel from Stage 1 onward.

### Stage Gates
- Stage 0 gate: cc -std=c99 -Wall -pedantic include/advfs/ods.h compiles clean
- Stage 1 gate: tests/unit/test_mkfs exits 0 (creates image, advfsdb --verify passes)
- Stage 2 gate: advfsdb 'ls /' works on mkfs image AND reference image
- Stage 3 gate: advfs_replay brings dirty image to clean; fsck --verify exits 0
- Stage 4a gate: mount -t advfs -o ro works on VM; P0 xfstests pass
- Stage 4b gate: P0+P1 xfstests pass; fsstress 60s + advfsdb --verify clean

---

## Repository Layout vs NetBSD src Tree

| This repo              | NetBSD src destination            |
|------------------------|-----------------------------------|
| include/advfs/         | src/src/sys/external/gpl2/msfs/dist/msfs/                 |
| advfs-bsd/module/             | src/src/sys/external/gpl2/msfs/dist/msfs/                 |
| tools/mkfs/            | src/sbin/newfs_advfs/             |
| tools/advfsdb/         | src/usr.sbin/advfsdb/             |
| tools/fsck/            | src/sbin/fsck_advfs/              |
| tools/advfs-replay/    | src/sbin/advfs_replay/            |
| tests/advfs-tests/     | src/tests/fs/advfs/               |

Each tool directory has:
  Makefile         — standalone GNU make, for development on Debian host or NetBSD VM
  Makefile.netbsd  — uses bsd.prog.mk, for eventual NetBSD src tree integration

---

## Agent Roster

| Agent        | CLAUDE.md                   | Task prefix   | Blocked by              |
|--------------|-----------------------------|---------------|-------------------------|
| Orchestrator | CLAUDE.md (this file)       | orch_*        | nothing                 |
| SpecAgent    | include/advfs/CLAUDE.md     | spec_*        | nothing (starts first)  |
| mkfsAgent    | tools/mkfs/CLAUDE.md        | mkfs_*        | spec_vol_header done    |
| ToolsAgent   | tools/advfsdb/CLAUDE.md     | tools_*       | mkfs Stage 1 gate       |
| KernelAgent  | advfs-bsd/module/CLAUDE.md         | kernel_*      | Stage 3 gate            |
| TestAgent    | tests/CLAUDE.md             | test_*        | Stage 1 gate (parallel) |
| NVMeAgent    | (not created yet)           | nvme_*        | Stage A complete        |
| **LinuxKernelAgent** | advfs-linux/module/CLAUDE.md | kernel_linux_* | Debian VM ready + lib/advfs-compat merged |
| **LinuxTestAgent**   | advfs-linux/tests/CLAUDE.md | test_linux_* | LinuxKernelAgent step N-1 done |
| **LinuxReviewAgent** | (read-only, no CLAUDE.md) | review_linux_* | LinuxKernelAgent pushes diff |

Stage 11 agents follow Review-Before-Test (RBT) workflow.
See `planning/kernel_impl/08_agent_workflow.md` for the full process.

---

## Reference Material for Agents

1. OG NetBSD port code: https://github.com/advfs-netbsd/src branch advfs-2
   Key files to study first:
     src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h       -- original on-disk struct definitions (source of truth for field names)
     src/sys/external/gpl2/msfs/dist/msfs/bs_public.h    -- public API declarations
     src/sys/external/gpl2/msfs/dist/msfs/fs_dir.h       -- directory structures
     src/sys/external/gpl2/msfs/dist/msfs/advfs_vfsops.c -- VFS mount/unmount (partially de-CFS'd)
     src/sys/external/gpl2/msfs/dist/msfs/advfs_vnops.c  -- vnode operations (partially de-CFS'd)

2. HP-UX ODS documentation: docs/10_ods/ (kit from advfs-netbsd-port-kit)

3. NetBSD VFS/VOP reference: https://man.netbsd.org/vfs.9
   Key: NetBSD uses vrecycle() not vgone() for vnode recycling (already noted in OG commits)
   Key: private vnode data stored via pvoid (already noted in OG commits)
   Key: getnewvnode is gone in NetBSD — use vcache_get() or vfs_getnewvnode()

4. NetBSD KNF: docs/30_netbsd_port/knf.md
