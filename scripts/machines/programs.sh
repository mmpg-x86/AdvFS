#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# programs.sh -- Kernel builds, git, SQLite and a container on AdvFS and on ext4
#
# Usage: scripts/machines/programs.sh [main|v5] [part...]
# $ADVFS_DATA_DIR/suites/programs has linux.tar.xz and debs/, see tests/machines/programs.py.
MACHINE=${MACHINE:-programs}
. "$(dirname "$(realpath "$0")")/common.sh"
tree=${1:-main} format=v4 tools=main
shift || true
[ "$tree" = main ] || { format=v5; tools=v5tools; }
in=$DATA/suites/programs-$format
mkdir -p "$in"
ln -f "$DATA/suites/programs/linux.tar.xz" "$in/"
cp -r "$DATA/suites/programs/debs" "$HARNESS/tests/machines/programs.py" "$in/"
printf 'FORMAT=%s\nPARTS="%s"\n' "$format" "$*" > "$in/settings"
QEMU_CPUS=8 QEMU_MEM=6000 ADVFS_TEST_IMAGES=$in run "programs-$format" ct "$tree" \
    "${KERNEL:-mainline-advfs-gcc-debug}" $tools -j 1 -t 21600 -s 16G -- tests/vm/machine-programs.sh
grep -q '^pass .*sh$' "$RUN/summary.txt" 2>/dev/null || exit 1
