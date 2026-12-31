#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Volumes of older builds with this one, see tests/machines/oldnew.py. For
# scripts/qemu-xfstests.sh, which runs it in a VM. ADVFS_TEST_IMAGES has the volumes,
# oldnew.py, list.py and fill.py of tests/old-volumes, and settings. The volumes that this
# build makes get into the results.
set -u
[ -f /images/settings ] || { echo "Not run: no volumes"; exit 0; }
. /images/settings
mkdir -p /out/new /mnt/test
python3 /images/oldnew.py check "$FORMAT" /images/volumes || exit 1
[ -z "${BUILD:-}" ] || python3 /images/oldnew.py make "$FORMAT" "$BUILD" /out/new
