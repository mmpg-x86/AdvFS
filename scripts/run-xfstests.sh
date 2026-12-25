#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# run-xfstests.sh — Run xfstests against AdvFS on the Debian VM
#
# Usage: ./scripts/run-xfstests.sh [xfstests-args...]
#   e.g.: ./scripts/run-xfstests.sh -g quick
#         ./scripts/run-xfstests.sh generic/452
#         ./scripts/run-xfstests.sh -g quick -E /opt/xfstests/exclude_ro.txt
#
# Run from the repo root: cd ~/research/advfs && ./fs_research/scripts/run-xfstests.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(dirname "$SCRIPT_DIR")"
ADVFS_ROOT="$(dirname "$REPO_ROOT")"

SSH="ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -i ~/.ssh/advfs_vm tester@192.168.122.165"

XFSTESTS_ARGS="${*:--g quick -E /opt/xfstests/exclude_ro.txt}"

$SSH "
  set -e
  export PATH=/sbin:/usr/sbin:/usr/local/bin:/usr/local/sbin:\$PATH

  # Create loop images
  dd if=/dev/zero of=/tmp/xfs-test.img bs=1M count=256 2>/dev/null
  dd if=/dev/zero of=/tmp/xfs-scratch.img bs=1M count=256 2>/dev/null
  LOOP_TEST=\$(sudo losetup --find --show /tmp/xfs-test.img)
  LOOP_SCRATCH=\$(sudo losetup --find --show /tmp/xfs-scratch.img)

  # Format test device
  sudo mkfs.advfs \$LOOP_TEST

  # Load module
  sudo rmmod advfs 2>/dev/null || true
  sudo insmod /mnt/shared/fs_research/advfs-linux/module/advfs.ko

  # Prepare mount points
  sudo mkdir -p /mnt/test /mnt/scratch

  # Run xfstests
  cd /opt/xfstests
  export FSTYP=advfs
  export TEST_DEV=\$LOOP_TEST
  export TEST_DIR=/mnt/test
  export SCRATCH_DEV=\$LOOP_SCRATCH
  export SCRATCH_MNT=/mnt/scratch
  export MKFS_OPTIONS=-F
  export MOUNT_OPTIONS=\"-o ro\"
  sudo -E ./check $XFSTESTS_ARGS 2>&1 || true

  # Cleanup
  sudo umount /mnt/test 2>/dev/null || true
  sudo umount /mnt/scratch 2>/dev/null || true
  sudo losetup -d \$LOOP_TEST \$LOOP_SCRATCH 2>/dev/null || true
  sudo rmmod advfs 2>/dev/null || true
  rm -f /tmp/xfs-test.img /tmp/xfs-scratch.img
"
