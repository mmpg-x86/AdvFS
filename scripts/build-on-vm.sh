#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Copy fs_research to shared dir and build on VM
set -e
REPO="$(cd "$(dirname "$0")/.." && pwd)"
SHARED="$HOME/research/advfs/shared"
SSH="ssh -p 2222 -i $HOME/.ssh/netbsd_vm -o StrictHostKeyChecking=no root@localhost"

echo "Syncing to shared dir..."
rsync -a --exclude='.git' --exclude='*.o' "$REPO/" "$SHARED/fs_research/"

echo "Building on VM..."
$SSH "export PATH=\$PATH:/usr/pkg/bin:/usr/pkg/sbin && cd /mnt/shared/fs_research && make all"
