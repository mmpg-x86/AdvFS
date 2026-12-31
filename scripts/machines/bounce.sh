#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# bounce.sh -- A volume goes from the newest build to older ones and back, with crashes
#
# Usage: scripts/machines/bounce.sh <tree> <seconds> <seed> <commit of main>...
#
# The older builds must have been used by the machines, so that they are in $CT/build. See
# tests/machines/bounce.py. MODULE is another advfs.ko to use as the newest.
MACHINE=${MACHINE:-bounce}
. "$(dirname "$(realpath "$0")")/common.sh"
tree=${1:?tree} work=${2:?seconds} seed=${3:?seed}
shift 3
kernel=${KERNEL:-mainline-advfs-gcc-debug}
IMG=$(mktemp -d "$CT/state/images.XXXXXX")
for c; do
	ko=$(find "$CT/build" -maxdepth 1 -name "main-$c*-$kernel.ko" | head -n 1)
	fsck=$(find "$CT/build" -path "*/tools-main-$c*/tools/fsck/fsck_advfs" | head -n 1)
	[ -f "$ko" ] && [ -f "$fsck" ] || { say "no build of $c for $kernel"; exit 2; }
	mkdir -p "$IMG/old/$c"
	cp "$ko" "$IMG/old/$c/advfs.ko"
	cp "$fsck" "$IMG/old/$c/fsck_advfs"
done
cp "$HARNESS/tests/machines/bounce.py" "$IMG/"
[ -z "${MODULE:-}" ] || cp "$MODULE" "$IMG/new.ko"
printf 'WORK=%s\nSEED=%s\n' "$work" "$seed" > "$IMG/settings"
QEMU_CPUS=4 ADVFS_TEST_IMAGES=$IMG run bounce ct "$tree" "$kernel" "${TOOLS:-$tree}" -j 1 -t $((work + 900)) -s 320M -- \
    tests/vm/crash-oldnew.sh
rm -r "${IMG:?}"
echo "$RUN"
grep -q '^pass .*sh$' "$RUN/summary.txt" 2>/dev/null
