#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# oldnew.sh -- Volumes that earlier builds have written, with the newest one
#
# Usage: scripts/machines/oldnew.sh [main|v5]
#
# Reads, changes and checks copies of all volumes in $CT/oldnew, and adds volumes of this
# build. A build that fails adds none. Version 5 can still change on disk, so that a failure
# there is only something to know. Machine 1 runs this for each new commit.
MACHINE=${MACHINE:-oldnew}
. "$(dirname "$(realpath "$0")")/common.sh"
tree=${1:-main} format=v4
[ "$tree" = main ] || format=v5
OLD=$CT/oldnew
commit=$(git -C "$T/$tree" rev-parse --short=10 HEAD)
in=$CT/state/oldnew-$format
rm -r -f "${in:?}"
mkdir -p "$in/volumes" "$OLD"
cp -l "$OLD/$format"-* "$in/volumes/" 2>/dev/null
cp "$HARNESS/tests/machines/oldnew.py" "$HARNESS/tests/old-volumes/"{list,fill}.py "$in/"
printf 'FORMAT=%s\nBUILD=%s\n' "$format" "$(git -C "$T/$tree" show -s --format=%cd --date=format:%y%m%d HEAD)-$commit" > "$in/settings"
kernel=${KERNEL:-mainline-advfs-gcc-debug}
keep() { # the volumes of a build that passes
	grep -q '^pass .*sh$' "$RUN/summary.txt" 2>/dev/null && cp -n "$RUN"/*machine-oldnew*/new/* "$OLD/"
}
AFTER=keep ADVFS_TEST_IMAGES=$in run "oldnew-$format" ct "$tree" "$kernel" "$tree" -j 1 -t 7200 -s 1G -- tests/vm/machine-oldnew.sh
grep -q '^pass .*sh$' "$RUN/summary.txt" 2>/dev/null || exit 1
