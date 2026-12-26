#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# fuzz-mounts.sh -- Mount damaged volumes in VMs, and keep those that harm the kernel
#
# Usage: scripts/fuzz-mounts.sh [-m minutes] [-s seed] [-b "4 16 64"] \
#            <bzImage> <advfs.ko> <folder>
#
# One VM at a time runs for each size of blocks, in KiB, so three with the default.
# These are volumes of version 5. With "old" instead of a size it takes the volumes in
# tests/old-volumes, ours of version 4 and those with the format of Tru64, which must
# not change by a single byte.
# The kernel should have KASAN and lockdep. When a VM has crashed or hangs, another
# one goes on. Needs no root, and what scripts/qemu-xfstests.sh needs, which runs
# the VMs. ADVFS_TOOLS_DIR names the tools of another tree: with an fsck_advfs that
# knows version 5, a volume without an error must be mounted and have none after it.
#
# In a new directory in the folder:
#   result.txt      what was done and found. The last line starts with PASS or FAIL.
#   <KiB>k-<n>/, old-<n>/
#                   for each VM its settings, the console log and what else
#                   qemu-xfstests.sh writes
#   found/          for each volume that harmed the kernel the image, and a text with
#                   the changes in it and the reason:
#     report        KASAN, lockdep, a WARN or another report of the kernel
#     hang, crash   the mount or a program does not end, or the VM is dead
#     differs       fsck_advfs and the module do not agree, or a mount has written
#                   where it must not
# The minutes are those in which damaged volumes are mounted. Each VM first fills a
# volume, which takes some minutes more with KASAN.
#
# The images are sparse files. After the first 100 only the patches are kept, from
# which tests/fuzz/mount/damage.py makes them.
#
# The exit status is 0 only if nothing was found.
set -euo pipefail

ROOT=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
MINUTES=20 SEED=1 SIZES="4 16 64"
die() { echo "fuzz-mounts: $*" >&2; exit 2; }
while getopts m:s:b: opt; do
	case $opt in
	m) MINUTES=$OPTARG ;;
	s) SEED=$OPTARG ;;
	b) SIZES=$OPTARG ;;
	*) die "bad option" ;;
	esac
done
shift $((OPTIND - 1))
[ $# = 3 ] || die "usage: $0 [-m minutes] [-s seed] [-b sizes] <bzImage> <advfs.ko> <folder>"
[ -f "$1" ] || die "missing kernel: $1"
[ -f "$2" ] || die "missing module: $2"
[ -d "$3" ] || die "no such folder: $3"
KERNEL=$(realpath "$1") KO=$(realpath "$2")
OUT=$(realpath "$3")/fuzz-mounts-$(date +%Y%m%d-%H%M%S)
mkdir "$OUT" "$OUT/found"
DAMAGE=$ROOT/tests/fuzz/mount/damage.py
cd "$ROOT"

# So that the VMs that start together do not build them at the same time
TOOLS=${ADVFS_TOOLS_DIR:-$ROOT/tools}
for d in "$TOOLS"/{mkfs,fsck,advfs-replay} "$ROOT/tools/defrag"; do
	make -s -C "$d" > /dev/null
done

keep() {	# directory of a VM, its name, patch, what
	local base to="$OUT/found/$2-$4"
	base=$(sed -n '1s/^base //p' "$3" | tr -d '\0')
	sed '/^$/q' "$3" > "$to.txt"
	cp "$3" "$to.patch"
	if [ "$(find "$OUT/found" -name '*.img' | wc -l)" -lt 100 ]; then
		python3 "$DAMAGE" apply "$1/$base" "$3" "$to.img" ||
			echo "no image could be made" >> "$to.txt"
	fi
}

lane() {	# KiB of a block, or old
	local name=${1}k n=0 left all=$((MINUTES * 60)) used vm dir in res rc f
	[ "$1" != old ] || name=old
	while left=$all; [ "$left" -gt 30 ]; do
		[ "$left" -le 1200 ] || left=1200
		vm=$name-$n
		in=$OUT/$vm/settings
		mkdir -p "$in"
		cp "$DAMAGE" "$in/"
		[ "$1" != old ] || cp tests/old-volumes/*.img.xz "$in/"
		echo "SEED=$((SEED + n)) SECONDS_LEFT=$left KIB=$1" > "$in/settings"
		# Time for a slow start, to fill the volume, and for the check of leaks
		# at the end
		ADVFS_TEST_IMAGES="$in" scripts/qemu-xfstests.sh -j 1 \
		    -t $((left + 1500)) -o "$OUT/$vm" "$KERNEL" "$KO" \
		    tests/vm/v5-damage.sh > "$OUT/$vm/run.log" 2>&1 || true
		dir=$OUT/$vm/tests-vm-v5-damage.sh
		res=$(awk '{ print $1; exit }' "$OUT/$vm/summary.txt" 2>/dev/null || echo error)
		rc=$(cat "$dir/status" 2>/dev/null || echo none)
		if [ "$rc" = 77 ]; then
			echo "$vm: skip: this kernel cannot mount this size of blocks"
			return
		fi
		if [ ! -f "$dir/rounds.txt" ] && [ ! -f "$dir/now.patch" ]; then
			echo "$vm: error: no damaged volume was used, see $OUT/$vm"
			return
		fi
		for f in "$dir"/{report,hang,differs}-*.patch; do
			[ ! -f "$f" ] || keep "$dir" "$vm" "$f" "$(basename "$f" .patch)"
		done
		# Whatever has ended the VM, this volume was in use
		if [ -f "$dir/now.patch" ]; then
			keep "$dir" "$vm" "$dir/now.patch" crash
			tail -n 40 "$dir/console.log" | tr -d '\r' >> "$OUT/found/$vm-crash.txt"
		fi
		f="$(find "$OUT/found" -name "$vm-*.txt" | wc -l) found"
		# Also what no round has seen
		if [ -f "$dir/kernel-bugs.txt" ]; then
			f+=", the kernel reported a bug"
		elif [ "$(cat "$dir/leaks" 2>/dev/null)" = found ]; then
			f+=", memory was lost"
		elif [ "$res" != pass ] && [ "$f" = "0 found" ]; then
			f+=", but the test did not pass: $res"
		fi
		echo "$vm: $res: $(cat "$dir/rounds.txt" 2>/dev/null || echo 0 0 0)" |
			awk -v f="$f" '{ print $1, $2, $3 " volumes, " $4 " mounted, " $5 \
			    " without an error for fsck, " f }'
		# A VM that dies at once counts too, so this ends
		used=$(awk '{ print $4 }' "$dir/rounds.txt" 2>/dev/null || true)
		[ "${used:-0}" -ge 60 ] || used=60
		all=$((all - used)) n=$((n + 1))
	done
}

{
	echo "commit $(git describe --always --dirty --abbrev=12), kernel $KERNEL"
	echo "module $KO $(sha256sum < "$KO" | cut -c1-16), tools $TOOLS"
	echo "$MINUTES minutes, first seed $SEED, blocks of (KiB): $SIZES"
} | tee "$OUT/result.txt"
for bs in $SIZES; do lane "$bs" | tee -a "$OUT/result.txt" & done
wait
found=$(find "$OUT/found" -name '*.txt' | wc -l)
if ! grep -q ' volumes, ' "$OUT/result.txt"; then
	last="FAIL: no VM has worked"
elif [ "$found" -gt 0 ] ||
    grep -qE ': error:|, the kernel|, memory was|, but the' "$OUT/result.txt"; then
	last="FAIL: $found volumes in $OUT/found"
else
	last="PASS: $(awk '/ volumes, / { n += $3; m += $5 }
	    END { print n " volumes, " m " mounted" }' "$OUT/result.txt"), nothing found"
fi
echo "$last" | tee -a "$OUT/result.txt"
[ "${last%%:*}" = PASS ]
