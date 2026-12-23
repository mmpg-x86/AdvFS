# Linux Kernel Module Development Guidelines — Stage 11

These guidelines extend the project's existing rules (CLAUDE.md, AGENT_HANDBOOK.md,
TDD policy) for Linux kernel module development. Read those first — everything in
them still applies. This document covers what is different or new for kernel work.

---

## 1. Branching Strategy

Extend existing branch naming (CLAUDE.md rule 7) for kernel module work:

```
kernel/linux-super         — advfs_super.c (fill_super, kill_sb)
kernel/linux-inode         — advfs_inode.c (iget, fill_inode)
kernel/linux-dir           — advfs_dir.c (iterate_shared, lookup)
kernel/linux-file          — advfs_file.c (generic_file_read_iter)
kernel/linux-aops          — advfs_aops.c (read_folio)
kernel/linux-io            — advfs_io_kern.c (advfs_io_ops_t backend)
tests/linux-module         — kernel module test harness
docs/linux-*               — design docs, findings, blog posts
```

### Rules

- **One VFS operation set per branch.** Never mix super + dir in one branch.
  This keeps PRs reviewable and prevents the merge disasters we had in Stage 3
  (see blog post 10).
- **Each branch must pass `make` inside the VM before push.** The module must
  compile. `insmod` + `rmmod` must succeed with no KASAN/LOCKDEP output.
- **PRs require:** passing module build, insmod/rmmod clean, no new dmesg
  warnings, reviewer sign-off per the existing review checklist (+ Section 7).
- **`main` is protected.** Only the user merges after review. Agents push to
  feature branches. The maintainer protocol (MAINTAINER.md) applies: one merge
  at a time, `make qa` between each.

### Commit Format

Same as CLAUDE.md rule 7:
```
kernel: implement fill_super and mount for read-only advfs

Reads the fake superblock from volume 0, validates ODS version,
and initializes the advfs_domain structure. Uses sb_bread for I/O.
```

Component prefix: `kernel:` for all `sys/advfs_linux/` changes.

---

## 2. TDD for Kernel Modules

Existing TDD policy (docs/process/tdd_policy.md) requires tests before
implementation. For kernel code, we can't use Unity directly. Instead:

### Three-Layer Testing

**Layer 1: Userspace unit tests (existing, no change)**
Test shared `lib/advfs/` code on the host. Covers ODS parsing, extent mapping,
BMT navigation. Run with `make test` — no VM needed.

**Layer 2: Kernel module smoke tests (new)**
Shell scripts in `tests/linux-module/test_*.sh` that run inside the VM:
- Build module → `insmod` → check dmesg for errors → `rmmod`
- Create advfs image (mkfs) → mount → verify files → unmount
- Check KASAN/LOCKDEP output after each operation

Format: executable scripts, exit 0 = pass, non-zero = fail.

Test-agent writes these BEFORE the kernel code exists. They fail initially
(module doesn't exist / doesn't compile). This is the TDD red phase.

**Layer 3: xfstests**
Standard FS conformance suite. Run after basic mount/read works.
Uses `--scratch 2` disks (TEST_DEV + SCRATCH_DEV). Not TDD — these are
regression/conformance tests run after the green phase.

### TDD Workflow Example

```
1. test-agent writes: tests/linux-module/test_mount.sh
     → expects: insmod succeeds, mount -t advfs works, dmesg clean
     → FAILS (module doesn't exist)

2. kernel-agent implements: sys/advfs_linux/advfs_super.c
     → test_mount.sh passes

3. reviewer checks: no new KASAN output, no LOCKDEP warnings
     → sign-off or findings

4. if findings: test-agent writes regression test for the finding
     → kernel-agent fixes → test passes
```

### Test Script Template

```bash
#!/usr/bin/env bash
# test_mount.sh — Verify advfs module loads and basic mount works
set -euo pipefail

PASS=0; FAIL=1
MODULE="advfs"
DMESG_BEFORE=$(sudo dmesg --raw | wc -l)

cleanup() {
    sudo umount /mnt/advfs-test 2>/dev/null || true
    sudo rmmod "$MODULE" 2>/dev/null || true
}
trap cleanup EXIT

# Build module
make -C /lib/modules/$(uname -r)/build M=$HOME/fs_research/sys/advfs_linux modules \
    || { echo "FAIL: module build failed"; exit $FAIL; }

# Load module
sudo insmod $HOME/fs_research/sys/advfs_linux/advfs.ko \
    || { echo "FAIL: insmod failed"; exit $FAIL; }

# Check dmesg for errors
DMESG_NEW=$(sudo dmesg --raw | tail -n +$((DMESG_BEFORE+1)))
if echo "$DMESG_NEW" | grep -qiE "BUG:|WARNING:|KASAN:|UBSAN:|lockdep"; then
    echo "FAIL: kernel errors after insmod:"
    echo "$DMESG_NEW" | grep -iE "BUG:|WARNING:|KASAN:|UBSAN:|lockdep"
    exit $FAIL
fi

# Create test image and mount
mkfs_advfs -s 100M /tmp/advfs-test.img \
    || { echo "FAIL: mkfs failed"; exit $FAIL; }

sudo mkdir -p /mnt/advfs-test
sudo mount -t advfs -o ro,loop /tmp/advfs-test.img /mnt/advfs-test \
    || { echo "FAIL: mount failed"; exit $FAIL; }

# Verify mount
mount | grep -q "advfs" || { echo "FAIL: advfs not in mount table"; exit $FAIL; }

echo "PASS: module loaded, mounted, dmesg clean"
exit $PASS
```

---

## 3. Kernel-Specific Code Rules

Extend the lib/ contract (AGENT_HANDBOOK §5) to `sys/advfs_linux/`:

### Forbidden

- No userspace headers (`stdio.h`, `stdlib.h`, `string.h`)
- No `malloc`/`free` (use `kzalloc`/`kfree`)
- No stack allocations > 256 bytes (kernel stack is 8 KiB)
- No VLAs (some kernel configs use `-fno-vla`)
- No floating point in kernel context
- No `printk` without the `"advfs: "` prefix (use `pr_info`/`pr_warn`/`pr_err`)
- No direct bio/submit_bio in Phase 1 — use `sb_bread` only

### Required Patterns

```c
/* Error paths: goto err pattern, never return early without cleanup */
int
advfs_fill_inode(struct inode *inode)
{
	struct buffer_head *bh;
	int error;

	bh = sb_bread(inode->i_sb, block);
	if (!bh)
		return -EIO;

	error = advfs_parse_bmt(bh->b_data, bh->b_size, &info);
	if (error)
		goto err_brelse;

	/* ... use info ... */

	brelse(bh);
	return 0;

err_brelse:
	brelse(bh);
	return error;
}
```

```c
/* iget pattern: always call iget_failed on error */
struct inode *
advfs_iget(struct super_block *sb, unsigned long ino)
{
	struct inode *inode;

	inode = iget_locked(sb, ino);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode->i_state & I_NEW))
		return inode;

	error = advfs_fill_inode(inode);
	if (error) {
		iget_failed(inode);
		return ERR_PTR(error);
	}

	unlock_new_inode(inode);
	return inode;
}
```

### Required: Use lib/advfs/ for ODS Parsing

Do NOT reimplement on-disk structure parsing in kernel code. The shared library
(`lib/advfs/`) handles ODS navigation and validation. The kernel module provides
an `advfs_io_ops_t` backend that uses `sb_bread`:

```c
/* advfs_io_kern.c — kernel I/O backend */
static int
kern_read(void *ctx, uint64_t offset, void *buf, size_t len)
{
	struct super_block *sb = ctx;
	struct buffer_head *bh;
	sector_t block = offset / sb->s_blocksize;

	bh = sb_bread(sb, block);
	if (!bh)
		return ADVFS_E_IO;

	memcpy(buf, bh->b_data + (offset % sb->s_blocksize), len);
	brelse(bh);
	return 0;
}
```

This keeps the ODS logic testable in userspace (Layer 1 tests) while the kernel
module only handles Linux VFS integration.

### Logging

Define `pr_fmt` at the top of every `.c` file to include the device name:

```c
#define pr_fmt(fmt) "advfs (%s): " fmt
```

Then use standard `pr_*` macros — the prefix is added automatically:

```c
pr_info("mounted domain %s (ODS v%u)\n", sb->s_id, name, version);
pr_warn("unexpected mcell chain depth %u, clamping\n", sb->s_id, depth);
pr_err("failed to read volume header: %d\n", sb->s_id, error);
pr_debug("fill_inode tag=%u.%u bmt_blk=%u\n", sb->s_id, tag.num, tag.seq, blk);
```

Or define a per-superblock helper macro for convenience:

```c
#define advfs_info(sb, fmt, ...) \
	pr_info("advfs (%s): " fmt, (sb)->s_id, ##__VA_ARGS__)
```

`pr_debug` output is controlled by dynamic debug — zero cost when disabled.

---

## 4. Review Checklist Extension

Add to `docs/50_validation/code_review_checklist.md` as Section 7:

### Section 7 — Linux Kernel Module

- [ ] No sleeping in atomic context (runtime: DEBUG_ATOMIC_SLEEP)
- [ ] All locks acquired in consistent order (runtime: LOCKDEP)
- [ ] No memory leaks on error paths (runtime: KMEMLEAK)
- [ ] `brelse()` called on every `sb_bread()` return, including error paths
- [ ] `iget_failed()` called if `advfs_fill_inode()` fails after `iget_locked()`
- [ ] No direct I/O (bio/submit_bio) in Phase 1 — `sb_bread` only
- [ ] Module cleans up fully in `kill_sb` (no dangling allocations)
- [ ] `dmesg` clean after insmod + rmmod cycle (no KASAN, no LOCKDEP, no leaks)
- [ ] No stack allocations > 256 bytes
- [ ] All on-disk field access goes through `lib/advfs/` validation functions
- [ ] Error codes: kernel functions return `-errno`, lib/ returns `ADVFS_E_*`
- [ ] `pr_*` logging uses `"advfs: "` prefix consistently

---

## 5. Git Workflow for Agents

### Local Bare Repo

All VMs push/pull via the local bare repo on the host:
```
git clone tester@192.168.122.1:/srv/git/fs_research.git ~/fs_research
```

The user syncs between the bare repo and gitlab manually:
```bash
# On host:
./scripts/sync-git.sh pull          # get agent commits
./scripts/sync-git.sh push          # push working copy to bare repo
./scripts/sync-git.sh push-origin   # push to gitlab (manual decision)
```

### Agent Push Rules

- Always work on a feature branch (never push to `main`)
- Branch name must match your domain: `kernel/linux-*`, `tests/linux-*`, etc.
- Commit message format: `component: short description (72 chars max)`
- Push only when: module compiles, tests pass, dmesg clean
- One logical change per commit — no "WIP" or "fixup" commits on push

---

## 6. Documentation and Blog Requirements

### When to Write a Blog Post

- **Interesting KASAN/LOCKDEP finding** — like post 11 "Bugs the Compiler Found".
  Real kernel bugs caught by sanitizers are valuable research data.
- **Review feedback that changes design** — like post 12 "Three Rounds of Review".
  When a code review surfaces a fundamental issue, document the decision.
- **Kernel VFS surprise** — when Linux VFS behavior differs from what we expected
  based on NetBSD or the Tru64 original. These are learning moments.
- **Incident report** — when something breaks badly (like post 10 "The Merge
  Disaster"). Document what happened, why, and what process change prevents it.

### Blog Post Format

Follow existing conventions (see blog/README.md):
- YAML frontmatter: title, date, authors, tags, series: advfs-netbsd, part: N
- Real code and real findings only — no placeholders
- Before/after code blocks for bug fixes
- Summary tables for multi-finding posts
- Footer with commit/branch references

### Documentation Requirements

- Every new VFS operation gets a comment block explaining the Linux VFS
  contract it fulfills (what the VFS expects, what we return, edge cases)
- Design decisions that differ from `docs/40_design/linux_vfs_driver.md` get
  updated in that doc with rationale
- New kernel-specific validation rules get added to the review checklist

---

## 7. Module Source Layout

```
sys/advfs_linux/
├── advfs_super.c       — fill_super, kill_sb, mount
├── advfs_inode.c       — iget_locked, advfs_fill_inode
├── advfs_dir.c         — iterate_shared (readdir), lookup
├── advfs_file.c        — generic_file_read_iter
├── advfs_aops.c        — read_folio (page cache)
├── advfs_io_kern.c     — advfs_io_ops_t backend (sb_bread)
├── advfs_inode_info.h  — struct advfs_inode_info
├── Kbuild              — kernel build system integration
└── Makefile            — standalone build for development

tests/linux-module/
├── test_insmod.sh      — basic insmod/rmmod + dmesg clean
├── test_mount.sh       — mount advfs image, verify mount table
├── test_readdir.sh     — ls on mounted advfs, compare against advfsdb
├── test_read.sh        — read file contents, verify against known data
├── test_stress.sh      — fio + dmesg check (KASAN/LOCKDEP under load)
└── run_all.sh          — run all tests, report pass/fail summary
```

---

## 8. Development VM Quick Reference

```bash
# Start golden VM
./scripts/start-debian-vm.sh golden

# SSH in
./scripts/ssh-debian-vm.sh golden

# Start with scratch disks (for xfstests)
./scripts/start-debian-vm.sh golden --scratch 2

# Start with GDB stub
./scripts/start-debian-vm.sh golden --debug

# Clone for agent work
./scripts/clone-vm.sh agent-1
./scripts/start-debian-vm.sh agent-1

# Inside VM: build module
cd ~/fs_research/sys/advfs_linux
make -C /lib/modules/$(uname -r)/build M=$(pwd) modules

# Inside VM: test module
sudo insmod advfs.ko
sudo dmesg | tail -5
sudo rmmod advfs

# Inside VM: run test suite
cd ~/fs_research/tests/linux-module
./run_all.sh

# Sync agent work to host
# (on host):
./scripts/sync-git.sh pull
```
