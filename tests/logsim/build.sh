#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# build.sh - build the journal simulator, see README.md
#
# usage: build.sh <directory> [new-commit [old-commit]]
#
# The new module is the one of the working tree if no commit is given, or if it
# is "-". The old one is by default the last that did not start the numbers of
# the log again before they wrap. <directory> must not exist. It gets "sim",
# and "sim-san" with the address and undefined behaviour sanitizers.
set -eu

OUT=${1:?usage: build.sh <directory> [new-commit [old-commit]]}
NEW=${2:--}
OLD=${3:-41b2490}
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
CC=${CC:-gcc}

# Print a file of the working tree or of a commit
show()
{
	if [ "$1" = - ]; then cat "$REPO/$2"; else git -C "$REPO" show "$1:$2"; fi
}

mkdir "$OUT"
OUT=$(cd "$OUT" && pwd)
mkdir "$OUT/include" "$OUT/include/advfs"
if [ "$NEW" = - ]; then
	cp "$REPO"/include/advfs/*.h "$OUT/include/advfs/"
else
	for f in $(git -C "$REPO" ls-tree --name-only "$NEW" include/advfs/); do
		show "$NEW" "$f" > "$OUT/include/advfs/${f##*/}"
	done
fi

CFLAGS="-std=gnu11 -g -Wall -Wno-unused -Wno-address -Wno-address-of-packed-member"
CFLAGS="$CFLAGS -Werror=implicit-function-declaration"
SAN="-O1 -fsanitize=address,undefined -fno-sanitize=alignment"
MOD=advfs-linux/module

for d in new old; do
	[ $d = new ] && commit=$NEW || commit=$OLD
	mkdir "$OUT/$d"
	for f in advfs_log.c advfs_recovery.c; do
		show "$commit" $MOD/$f > "$OUT/$d/$f"
	done
	# The functions the two files have for each other and for the module
	show "$commit" $MOD/advfs_internal.h > "$OUT/$d/module.h"
	{
		echo '#include "kernel.h"'
		grep -E '^#define (FTX_MAX_|ADVFS_FTX_MAX_|ADVFS_LOG_[A-Z]*_PAGES)' \
			"$OUT/$d/module.h" | sed 's,/\*.*,,'
		grep '^int advfs_log_clear_torn(' "$OUT/$d/module.h" || :
	} > "$OUT/$d/advfs_internal.h"

	# Every global function gets new_ or old_ in front of its name
	$CC $CFLAGS -O0 -w -I"$OUT/$d" -I"$HERE" -I"$OUT/include" \
		-c "$HERE/module.c" -o "$OUT/$d/names.o"
	nm --defined-only -g "$OUT/$d/names.o" |
		awk -v d=$d '{ print $3, d "_" $3 }' > "$OUT/$d/names"
	for v in fast san; do
		[ $v = san ] && opt=$SAN || opt=-O2
		# The old module prints a block number as 32 bits
		$CC $CFLAGS -Wno-format $opt -I"$OUT/$d" -I"$HERE" -I"$OUT/include" \
			-c "$HERE/module.c" -o "$OUT/$d/$v.o"
		objcopy --redefine-syms="$OUT/$d/names" "$OUT/$d/$v.o"
	done
done

cd "$OUT"
$CC $CFLAGS -O2 -I"$HERE" -Iinclude "$HERE/sim.c" new/fast.o old/fast.o -o sim
$CC $CFLAGS $SAN -I"$HERE" -Iinclude "$HERE/sim.c" new/san.o old/san.o -o sim-san
echo "built $OUT/sim and $OUT/sim-san"
