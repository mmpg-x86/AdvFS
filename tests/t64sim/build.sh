#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# build.sh - build the simulator for the log of Tru64, see README.md
#
# usage: build.sh <directory> [option of the compiler...]
#
# <directory> gets "sim", "sim-few", which keeps few pages in memory and writes few
# of them to their places at once, and "sim-san" with the address and undefined behaviour
# sanitizers. $MODULE is where the code of the module is, for mutants.
set -eu

OUT=${1:?usage: build.sh <directory> [option of the compiler...]}
shift
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
MODULE=${MODULE:-$REPO/advfs-linux/module}
mkdir -p "$OUT/module/linux"
for f in advfs_tru64.h advfs_tru64_buf.c advfs_tru64_jnl.c advfs_tru64_log.c; do
	cp "$MODULE/$f" "$OUT/module/"
done
echo '#include "kernel.h"' >"$OUT/module/advfs_internal.h"
for f in bio shrinker; do
	: >"$OUT/module/linux/$f.h"
done
mkdir -p "$OUT/module/linux/sched"
: >"$OUT/module/linux/sched/mm.h"
: >"$OUT/module/linux/sched/signal.h"

# The same replay, but only with the rule of fsck_advfs for a damaged log
L=$OUT/module/advfs_tru64_log.c
sed -e 's/^int t64_replay(/int t64_replay_fsck(/' \
	-e '/log->later |= later && t64_newer_ours(log);/d' \
	"$L" >"$OUT/module/log_fsck.c"
[ "$(diff "$L" "$OUT/module/log_fsck.c" | grep -c '^<')" = 2 ] || {
	echo "the rule for our own logs is not where it was" >&2
	exit 1
}

build()
{
	name=$1
	shift
	${CC:-gcc} -std=gnu11 -g -Wall -Wno-address-of-packed-member \
		-Wno-unused-but-set-variable -Wno-unused-function \
		-I"$OUT/module" -I"$HERE" -I"$REPO/include" \
		-I"$REPO/lib/advfs/include" "$@" "$HERE/sim.c" \
		"$OUT/module/advfs_tru64_buf.c" \
		"$OUT/module/advfs_tru64_log.c" \
		"$OUT/module/log_fsck.c" \
		"$REPO/lib/advfs/advfs_t64_log.c" -o "$OUT/$name"
}

build sim -O2 "$@"
J=$OUT/module/advfs_tru64_jnl.c
cp "$J" "$OUT/jnl.c"
sed -e 's/^\(#define MAX_PLACE\t*\).*/\13U/' \
	-e 's/^\(#define MAX_PINNED\t*\).*/\130U/' "$OUT/jnl.c" >"$J"
build sim-few -O2 "$@"
mv "$OUT/jnl.c" "$J"
build sim-san -O1 -fsanitize=address,undefined -fno-sanitize=alignment "$@"
