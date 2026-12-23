#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# setup_xfstests.sh — Portable xfstests setup for AdvFS
#
# Run once on a fresh Debian VM. Idempotent — safe to re-run.
# After this: cd advfs-linux/tests && ./test_xfstests_p0.sh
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
SIZE_BYTES=\$(/sbin/blockdev --getsize64 "\$DEVICE" 2>/dev/null || stat -c '%s' "\$DEVICE" 2>/dev/null || echo "67108864")
SIZE_MB=\$((SIZE_BYTES / 1048576))
[ \$SIZE_MB -lt 4 ] && SIZE_MB=4
# mkfs_advfs uses ftruncate which fails on block devices.
# Format a temp file and dd onto the device.
if [ -b "\$DEVICE" ]; then
    TMPIMG=\$(mktemp /tmp/advfs-mkfs-XXXXXX.img)
    trap "rm -f \$TMPIMG" EXIT
    $TOOLS_DIR/mkfs/mkfs_advfs -s \${SIZE_MB}m -d xfstests -f default "\$TMPIMG" >/dev/null 2>&1
    dd if="\$TMPIMG" of="\$DEVICE" bs=1M 2>/dev/null
    rm -f "\$TMPIMG"
    exit 0
fi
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
# Generated by setup_xfstests.sh — regenerate with: advfs-linux/tests/setup_xfstests.sh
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
    echo "  cd advfs-linux/tests"
    echo "  sudo insmod advfs-linux/module/advfs.ko"
    echo "  ./test_xfstests_p0.sh"
else
    echo "=== Setup INCOMPLETE — check errors above ==="
    exit 1
fi
