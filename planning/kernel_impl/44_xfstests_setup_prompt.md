# xfstests Infrastructure — Portable Setup + Phase 3 Gate Integration

**Purpose:** Create a fully portable, self-contained xfstests setup that works
on any fresh Debian VM with the AdvFS source tree. All setup scripts,
wrappers, configs, and exclude lists are committed to the repo so any new
VM can run xfstests with a single command.

**Usage:** `Read planning/kernel_impl/44_xfstests_setup_prompt.md and follow the instructions.`

---

## Isolation Rules

```bash
cd ~/fs_research
git checkout -b tests/xfstests-setup main
# Test infrastructure + scripts. No kernel code changes.
```

## Context

xfstests has been a gate requirement since Phase 1 (roadmap section 2.7)
but was never set up. The existing `test_xfstests_p0.sh` is a stub that
fails with "xfstests not at /opt/xfstests". We need:

1. A portable setup script committed to the repo
2. mkfs/fsck/mount wrappers that xfstests can call
3. Updated test_xfstests_p0.sh that actually runs xfstests
4. An exclude list for features AdvFS doesn't support yet
5. An initial run report documenting what passes/fails/NOTRUN

**Everything must be portable:** a fresh Debian VM with the AdvFS source
tree should be able to run `./setup_xfstests.sh` and then
`./test_xfstests_p0.sh` with zero manual configuration.

## What to Create

### 1. `tests/linux-module/setup_xfstests.sh` — One-Time VM Setup

This script is idempotent (safe to run multiple times). It:
- Installs build dependencies
- Builds xfstests from source (or finds existing install)
- Builds AdvFS userspace tools (mkfs, advfsdb)
- Installs filesystem wrappers (mkfs.advfs, fsck.advfs, mount.advfs)
- Creates persistent test image files
- Writes the xfstests local.config

```bash
#!/usr/bin/env bash
# setup_xfstests.sh — Portable xfstests setup for AdvFS
#
# Run once on a fresh Debian VM. Idempotent — safe to re-run.
# After this: cd tests/linux-module && ./test_xfstests_p0.sh
#
# Prerequisites: Debian/Ubuntu with apt, ~2GB disk for xfstests + images
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
XFSTESTS_DIR="/opt/xfstests"
IMAGES_DIR="/opt/advfs-test-images"
TOOLS_DIR="$REPO_ROOT/tools"

echo "=== AdvFS xfstests setup ==="
echo "Repo: $REPO_ROOT"
echo "xfstests: $XFSTESTS_DIR"
echo ""

# ---- Step 1: Install dependencies ----
echo "[1/7] Installing build dependencies..."
sudo apt-get update -qq
sudo apt-get install -y -qq \
    git build-essential autoconf automake libtool pkg-config \
    libaio-dev libattr1-dev libacl1-dev uuid-dev \
    e2fsprogs xfsprogs btrfs-progs fio dbench \
    libgdbm-dev libcap-dev libblkid-dev \
    python3 bc dump indent 2>/dev/null || true
echo "  Dependencies installed"

# ---- Step 2: Build xfstests ----
echo "[2/7] Building xfstests..."
if [ -x "$XFSTESTS_DIR/check" ]; then
    echo "  xfstests already built at $XFSTESTS_DIR"
else
    if [ ! -d "$XFSTESTS_DIR" ]; then
        echo "  Cloning xfstests..."
        sudo git clone --depth=1 \
            https://git.kernel.org/pub/scm/fs/xfs/xfstests-dev.git \
            "$XFSTESTS_DIR" 2>&1 || {
            echo "  Git clone failed — trying Debian package..."
            sudo apt-get install -y xfstests 2>/dev/null || {
                echo "FATAL: Cannot install xfstests"
                echo "  Manual: git clone https://git.kernel.org/pub/scm/fs/xfs/xfstests-dev.git $XFSTESTS_DIR"
                exit 1
            }
        }
    fi
    if [ -f "$XFSTESTS_DIR/Makefile" ]; then
        echo "  Building..."
        cd "$XFSTESTS_DIR"
        sudo make -j$(nproc) 2>&1 | tail -3
        cd "$REPO_ROOT"
    fi
fi
echo "  xfstests ready: $(ls $XFSTESTS_DIR/check 2>/dev/null && echo OK || echo MISSING)"

# ---- Step 3: Build AdvFS tools ----
echo "[3/7] Building AdvFS userspace tools..."
cd "$REPO_ROOT"
make -C tools/mkfs clean 2>/dev/null || true
make -C tools/mkfs 2>&1 | tail -3
make -C tools/advfsdb clean 2>/dev/null || true
make -C tools/advfsdb 2>&1 | tail -3

[ -x tools/mkfs/mkfs_advfs ] || { echo "FATAL: mkfs_advfs build failed"; exit 1; }
[ -x tools/advfsdb/advfsdb ] || { echo "FATAL: advfsdb build failed"; exit 1; }
echo "  mkfs_advfs: OK"
echo "  advfsdb: OK"

# ---- Step 4: Install filesystem wrappers ----
echo "[4/7] Installing filesystem wrappers..."

# mkfs.advfs — xfstests calls: mkfs.advfs [options] <device>
sudo tee /usr/local/bin/mkfs.advfs > /dev/null << MKFS_WRAPPER
#!/bin/bash
# mkfs.advfs wrapper for xfstests
# Translates xfstests mkfs invocation to mkfs_advfs
DEVICE="\${@: -1}"
if [ ! -b "\$DEVICE" ] && [ ! -f "\$DEVICE" ]; then
    echo "mkfs.advfs: \$DEVICE: not a block device or file" >&2
    exit 1
fi
SIZE_BYTES=\$(blockdev --getsize64 "\$DEVICE" 2>/dev/null || stat -c '%s' "\$DEVICE" 2>/dev/null || echo "67108864")
SIZE_MB=\$((SIZE_BYTES / 1048576))
[ \$SIZE_MB -lt 4 ] && SIZE_MB=4
exec $TOOLS_DIR/mkfs/mkfs_advfs -s \${SIZE_MB}m -d xfstests -f default "\$DEVICE"
MKFS_WRAPPER
sudo chmod +x /usr/local/bin/mkfs.advfs

# fsck.advfs — xfstests expects fsck.FSTYP for post-test checks
sudo tee /usr/local/bin/fsck.advfs > /dev/null << FSCK_WRAPPER
#!/bin/bash
# fsck.advfs wrapper — runs advfsdb verify
# xfstests calls: fsck.advfs [-a|-p|-n|-y] <device>
# We ignore the flags and just verify
DEVICE=""
for arg in "\$@"; do
    case "\$arg" in
        -*) ;; # skip flags
        *) DEVICE="\$arg" ;;
    esac
done
[ -z "\$DEVICE" ] && exit 0
exec $TOOLS_DIR/advfsdb/advfsdb "\$DEVICE" verify 2>/dev/null
FSCK_WRAPPER
sudo chmod +x /usr/local/bin/fsck.advfs

# mount.advfs — some xfstests call mount.FSTYP explicitly
# This just calls mount -t advfs
sudo tee /usr/local/sbin/mount.advfs > /dev/null << MOUNT_WRAPPER
#!/bin/bash
# mount.advfs wrapper — pass through to mount -t advfs
exec /bin/mount -t advfs "\$@"
MOUNT_WRAPPER
sudo chmod +x /usr/local/sbin/mount.advfs

echo "  mkfs.advfs:  /usr/local/bin/mkfs.advfs"
echo "  fsck.advfs:  /usr/local/bin/fsck.advfs"
echo "  mount.advfs: /usr/local/sbin/mount.advfs"

# ---- Step 5: Create persistent test images ----
echo "[5/7] Creating test images..."
sudo mkdir -p "$IMAGES_DIR"

if [ ! -f "$IMAGES_DIR/test.img" ]; then
    sudo dd if=/dev/zero of="$IMAGES_DIR/test.img" bs=1M count=256 status=none
    echo "  test.img: 256M (new)"
else
    echo "  test.img: $(du -h $IMAGES_DIR/test.img | awk '{print $1}') (existing)"
fi

if [ ! -f "$IMAGES_DIR/scratch.img" ]; then
    sudo dd if=/dev/zero of="$IMAGES_DIR/scratch.img" bs=1M count=512 status=none
    echo "  scratch.img: 512M (new)"
else
    echo "  scratch.img: $(du -h $IMAGES_DIR/scratch.img | awk '{print $1}') (existing)"
fi

sudo mkdir -p /mnt/advfs-test /mnt/advfs-scratch

# ---- Step 6: Write xfstests local.config ----
echo "[6/7] Writing xfstests local.config..."

# The config uses variables that are resolved at test time, not setup time.
# Loop devices are set up by test_xfstests_p0.sh, not here.
sudo tee "$XFSTESTS_DIR/local.config" > /dev/null << XFSTESTS_CONFIG
# AdvFS xfstests configuration
# Generated by setup_xfstests.sh — regenerate with: tests/linux-module/setup_xfstests.sh
export FSTYP=advfs
export TEST_DIR=/mnt/advfs-test
export SCRATCH_MNT=/mnt/advfs-scratch
# TEST_DEV and SCRATCH_DEV are set by the test runner
# (loop devices created from $IMAGES_DIR/*.img)
XFSTESTS_CONFIG

echo "  local.config written to $XFSTESTS_DIR/local.config"

# ---- Step 7: Smoke test ----
echo "[7/7] Smoke test..."

# Check all pieces exist
READY=true
[ -x "$XFSTESTS_DIR/check" ] || { echo "  MISSING: $XFSTESTS_DIR/check"; READY=false; }
[ -x /usr/local/bin/mkfs.advfs ] || { echo "  MISSING: mkfs.advfs"; READY=false; }
[ -x /usr/local/bin/fsck.advfs ] || { echo "  MISSING: fsck.advfs"; READY=false; }
[ -f "$IMAGES_DIR/test.img" ] || { echo "  MISSING: test.img"; READY=false; }
[ -f "$IMAGES_DIR/scratch.img" ] || { echo "  MISSING: scratch.img"; READY=false; }

# Quick mkfs wrapper test
SMOKE_IMG=$(mktemp /tmp/advfs-smoke-XXXXXX.img)
dd if=/dev/zero of="$SMOKE_IMG" bs=1M count=16 status=none
SMOKE_LOOP=$(sudo losetup --find --show "$SMOKE_IMG")
if mkfs.advfs "$SMOKE_LOOP" 2>/dev/null; then
    echo "  mkfs.advfs wrapper: OK"
else
    echo "  mkfs.advfs wrapper: FAILED"
    READY=false
fi
if fsck.advfs "$SMOKE_LOOP" 2>/dev/null; then
    echo "  fsck.advfs wrapper: OK"
else
    echo "  fsck.advfs wrapper: FAILED (may be OK if verify not supported on raw device)"
fi
sudo losetup -d "$SMOKE_LOOP"
rm -f "$SMOKE_IMG"

echo ""
if $READY; then
    echo "=== Setup complete ==="
    echo ""
    echo "To run xfstests:"
    echo "  cd tests/linux-module"
    echo "  sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko"
    echo "  ./test_xfstests_p0.sh"
else
    echo "=== Setup INCOMPLETE — check errors above ==="
    exit 1
fi
```

### 2. `tests/linux-module/test_xfstests_p0.sh` — Rewrite

Replace the existing stub with a working test that manages loop devices,
runs xfstests, and parses results:

```bash
#!/usr/bin/env bash
# test_xfstests_p0.sh — Run xfstests -g quick against AdvFS
# Phase 3 gate test. Requires setup_xfstests.sh to have been run.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
source "$SCRIPT_DIR/helpers.sh"

XFSTESTS_DIR="/opt/xfstests"
IMAGES_DIR="/opt/advfs-test-images"
EXCLUDE_FILE="$SCRIPT_DIR/xfstests-exclude.txt"

# Cleanup
xfstests_cleanup() {
    sudo umount /mnt/advfs-test 2>/dev/null || true
    sudo umount /mnt/advfs-scratch 2>/dev/null || true
    [ -n "${TEST_LOOP:-}" ] && sudo losetup -d "$TEST_LOOP" 2>/dev/null || true
    [ -n "${SCRATCH_LOOP:-}" ] && sudo losetup -d "$SCRATCH_LOOP" 2>/dev/null || true
    sudo rmmod advfs 2>/dev/null || true
}
trap xfstests_cleanup EXIT

save_dmesg_pos

# ---- Prerequisites ----
[ -x "$XFSTESTS_DIR/check" ] || {
    echo "FAIL: xfstests not installed. Run: ./setup_xfstests.sh"
    exit $FAIL
}
[ -f "$IMAGES_DIR/test.img" ] || {
    echo "FAIL: test images not created. Run: ./setup_xfstests.sh"
    exit $FAIL
}

# ---- Build and load module ----
build_and_load || exit $FAIL

# ---- Set up loop devices ----
# Reset images to clean state
sudo dd if=/dev/zero of="$IMAGES_DIR/test.img" bs=1M count=256 status=none
sudo dd if=/dev/zero of="$IMAGES_DIR/scratch.img" bs=1M count=512 status=none

TEST_LOOP=$(sudo losetup --find --show "$IMAGES_DIR/test.img")
SCRATCH_LOOP=$(sudo losetup --find --show "$IMAGES_DIR/scratch.img")

echo "TEST_DEV=$TEST_LOOP  SCRATCH_DEV=$SCRATCH_LOOP"

# ---- Format both devices ----
mkfs.advfs "$TEST_LOOP" 2>&1 || { echo "FAIL: mkfs TEST_DEV"; exit $FAIL; }
mkfs.advfs "$SCRATCH_LOOP" 2>&1 || { echo "FAIL: mkfs SCRATCH_DEV"; exit $FAIL; }

# ---- Write config with actual loop devices ----
sudo tee "$XFSTESTS_DIR/local.config" > /dev/null << EOF
export FSTYP=advfs
export TEST_DEV=$TEST_LOOP
export TEST_DIR=/mnt/advfs-test
export SCRATCH_DEV=$SCRATCH_LOOP
export SCRATCH_MNT=/mnt/advfs-scratch
export MKFS_OPTIONS=""
export MOUNT_OPTIONS=""
export FSCK_OPTIONS=""
EOF

sudo mkdir -p /mnt/advfs-test /mnt/advfs-scratch

# ---- Build exclude list ----
EXCLUDE_ARGS=""
if [ -f "$EXCLUDE_FILE" ]; then
    # Filter comments and blanks
    RUNTIME_EXCLUDE="/tmp/advfs-xfstests-exclude-$$.txt"
    grep -v '^\s*#' "$EXCLUDE_FILE" | grep -v '^\s*$' > "$RUNTIME_EXCLUDE" || true
    if [ -s "$RUNTIME_EXCLUDE" ]; then
        EXCLUDE_ARGS="-X $RUNTIME_EXCLUDE"
        echo "Excluding $(wc -l < $RUNTIME_EXCLUDE) tests from $EXCLUDE_FILE"
    fi
fi

# ---- Run xfstests ----
RESULTS_DIR="/tmp/advfs-xfstests-results-$$"
mkdir -p "$RESULTS_DIR"

echo ""
echo "Running xfstests -g quick..."
echo "Results: $RESULTS_DIR"
echo ""

cd "$XFSTESTS_DIR"
XFSTESTS_RC=0
# shellcheck disable=SC2086
sudo -E RESULT_BASE="$RESULTS_DIR" \
    ./check -g quick $EXCLUDE_ARGS 2>&1 | \
    tee "$RESULTS_DIR/output.log" || XFSTESTS_RC=$?

cd "$SCRIPT_DIR"

# ---- Parse results ----
echo ""
echo "=== xfstests results ==="
PASSED=$(grep -c ' [0-9]*s$' "$RESULTS_DIR/output.log" 2>/dev/null || echo 0)
FAILED=$(grep -c '\[failed' "$RESULTS_DIR/output.log" 2>/dev/null || echo 0)
NOTRUN=$(grep -c '\[not run\]' "$RESULTS_DIR/output.log" 2>/dev/null || echo 0)
echo "Passed: $PASSED"
echo "Failed: $FAILED"
echo "Not run: $NOTRUN"

if [ "$FAILED" -gt 0 ]; then
    echo ""
    echo "Failed tests:"
    grep '\[failed' "$RESULTS_DIR/output.log" || true
fi

# Save results for report
cp "$RESULTS_DIR/output.log" "$SCRIPT_DIR/results/xfstests-latest.log" 2>/dev/null || true

# ---- Sanitizer check ----
check_dmesg || exit $FAIL

# ---- Verdict ----
if [ "$FAILED" -gt 0 ]; then
    echo ""
    echo "FAIL: $FAILED xfstests failures"
    echo "See: $RESULTS_DIR/output.log"
    exit $FAIL
fi

echo ""
echo "PASS: test_xfstests_p0 — $PASSED passed, $NOTRUN not run, 0 failed"
exit $PASS
```

### 3. `tests/linux-module/xfstests-exclude.txt` — Feature Exclusion List

Start with known unsupported features. The test agent should expand this
after the initial run based on NOTRUN reasons and actual failure analysis.

```
# xfstests-exclude.txt — Tests excluded for unsupported AdvFS features
# Format: one test per line (e.g., generic/001)
# Lines starting with # are comments
#
# This file is committed to the repo. To update:
#   1. Run test_xfstests_p0.sh without excludes
#   2. Categorize failures as "bug" vs "unsupported feature"
#   3. Add "unsupported feature" tests here with a comment
#   4. File bugs for real failures
#
# Exclusion categories:
#   XATTR    — extended attributes (Phase 5.1)
#   FALLOCATE — fallocate(2) not implemented
#   ODIRECT  — O_DIRECT not wired in advfs_file_fops
#   QUOTA    — quotas not implemented (Phase 5.3)
#   ACL      — POSIX ACLs not implemented (Phase 5.4)
#   FIEMAP   — fiemap ioctl not implemented
#   SYMLINK  — symlink creation not implemented
#   REFLINK  — reflink/clone not implemented (Phase 5.2)
#   TMPFILE  — O_TMPFILE not supported
#   RENAME   — RENAME_EXCHANGE/RENAME_WHITEOUT not supported
#
# Run ./test_xfstests_p0.sh to verify. Failed tests NOT in this file
# are real bugs that need kernel fixes.
```

Leave the actual test numbers empty for now — the test agent populates
them after the first run. The categories above are the guide.

### 4. `tests/linux-module/results/xfstests-initial-run.md` — First Run Report

After running xfstests for the first time, produce this report:

```markdown
# xfstests Initial Run — AdvFS

Date: <date>
Branch: <branch> at <commit>
Kernel: <kernel version>
xfstests: <version/commit>

## Summary

| Metric | Count |
|--------|-------|
| Total tests run | |
| Passed | |
| Failed | |
| Not run | |
| Excluded | |
| Runtime | |

## Failed Tests — Real Bugs (not excluded)

| Test | What it tests | Error summary | Priority |
|------|---------------|---------------|----------|
| generic/NNN | ... | ... | P0/P1/P2 |

## Failed Tests — Unsupported Features (add to exclude list)

| Test | Required feature | AdvFS phase | Action |
|------|-----------------|-------------|--------|
| generic/NNN | xattr | Phase 5.1 | Exclude |
| generic/NNN | fallocate | Not planned | Exclude |

## Not Run (missing prerequisites)

| Test | _require check | Notes |
|------|---------------|-------|
| generic/NNN | _require_xattr | Expected |

## Passed Tests (notable)

List any surprising passes — tests we expected to fail but passed.

## Assessment

- Can we pass -g quick with exclude list? YES/NO
- Real bugs found: <N>
- Tests to add to exclude list: <N>
- Estimated fix effort for real bugs: <assessment>
```

---

## Portability Requirements

Everything must work on a fresh Debian VM with ONLY the AdvFS source tree:

1. **`setup_xfstests.sh` is self-contained** — installs all deps, builds
   xfstests, builds tools, creates wrappers. No manual steps.

2. **Wrappers use absolute paths to the repo** — computed at setup time
   from `$REPO_ROOT`. If the repo moves, re-run `setup_xfstests.sh`.

3. **Test images are in `/opt/advfs-test-images/`** not `/tmp/` — survive
   VM reboot. `test_xfstests_p0.sh` re-zeros them before each run for
   clean state.

4. **`xfstests-exclude.txt` is in the repo** — shared across VMs via git.
   Any VM can pull the latest exclude list.

5. **`local.config` is regenerated per run** — `test_xfstests_p0.sh` writes
   it with the actual loop device paths (which change each run).

6. **No hardcoded VM-specific paths** — everything derived from `$SCRIPT_DIR`
   and standard locations (`/opt/xfstests`, `/usr/local/bin`).

To set up a new VM:
```bash
# On the new VM:
git clone <repo> ~/fs_research
cd ~/fs_research
make -C tools/mkfs
make -C tools/advfsdb
make -C /lib/modules/$(uname -r)/build M=$PWD/sys/advfs_linux modules
cd tests/linux-module
./setup_xfstests.sh
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
./test_xfstests_p0.sh
```

---

## Running the First Pass

After `setup_xfstests.sh` succeeds:

1. **Run with empty exclude list first** to see everything:
```bash
sudo insmod ~/fs_research/sys/advfs_linux/advfs.ko
./test_xfstests_p0.sh 2>&1 | tee /tmp/xfstests_first_run.log
```

2. **Categorize every failure** as either:
   - **Real bug** → file it, don't exclude
   - **Unsupported feature** → add to `xfstests-exclude.txt` with category comment

3. **Re-run with exclude list** to verify zero failures on supported features.

4. **Write the initial run report** to `results/xfstests-initial-run.md`.

---

## Commit

```
tests: add portable xfstests infrastructure for AdvFS

New files:
- setup_xfstests.sh: one-command VM setup (idempotent, portable)
  Installs xfstests, builds AdvFS tools, creates mkfs/fsck/mount
  wrappers, sets up test images and local.config
- xfstests-exclude.txt: unsupported feature exclusions (expandable)
- results/xfstests-initial-run.md: first run analysis

Updated:
- test_xfstests_p0.sh: complete rewrite — manages loop devices,
  runs xfstests -g quick, parses results, supports exclude list

Portable: fresh Debian VM → setup_xfstests.sh → test_xfstests_p0.sh

```

Branch: `tests/xfstests-setup`
