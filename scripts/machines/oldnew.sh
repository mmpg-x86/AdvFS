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
tree=${1:-main} format=v4 tools=main
[ "$tree" = main ] || { format=v5; tools=v5tools; }
OLD=$CT/oldnew
in=$CT/state/oldnew-$format
rm -r -f "${in:?}"
mkdir -p "$in/volumes" "$OLD"
# Each takes half a minute. The newest 10 builds, and 10 others
builds=$(cd "$OLD" && printf '%s\n' "$format"-*.clean.list | grep -v '[*]' | sed 's/\.clean\.list$//' | sort)
for b in $(tail -n 10 <<< "$builds"; head -n -10 <<< "$builds" | shuf -n 10); do
	cp -l "$OLD/$b".* "$in/volumes/"
done
cp "$HARNESS/tests/machines/oldnew.py" "$HARNESS/tests/old-volumes/"{list,fill}.py "$in/"
printf 'FORMAT=%s\nBUILD=%s\n' "$format" "new-$RANDOM" > "$in/settings"
kernel=${KERNEL:-mainline-advfs-gcc-debug}
keep() { # the volumes of a build that passes
	grep -q '^pass .*sh$' "$RUN/summary.txt" 2>/dev/null || return
	# The tree can have moved while this has waited, so run() has to say what it was
	local f b
	b=$(git -C "$T/$tree" show -s --format=%cd --date=format:%y%m%d "$commit")-$commit
	for f in "$RUN"/*machine-oldnew*/new/*; do
		cp -n "$f" "$OLD/$(sed "s/-new-[0-9]*\./-$b./" <<< "${f##*/}")"
	done
}
AFTER=keep ADVFS_TEST_IMAGES=$in run "oldnew-$format" ct "$tree" "$kernel" $tools -j 1 -t 7200 -s 1G -- tests/vm/machine-oldnew.sh
grep -q '^pass .*sh$' "$RUN/summary.txt" 2>/dev/null || exit 1
