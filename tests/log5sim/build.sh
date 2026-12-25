#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# build.sh - build the model of the log of version 5, see README.md
#
# usage: build.sh <directory> [option of the compiler...]
#
# <directory> gets "sim" with the model in log5.c, and "ksim" with the log of the
# module, advfs_log5.c. "sim-san" and "ksim-san" are the same with the address and
# undefined behaviour sanitizers.
set -eu

OUT=${1:?usage: build.sh <directory> [option of the compiler...]}
shift
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
LOG=${LOG:-$REPO/lib/advfs/advfs5_log.c}	# for mutants.sh
KLOG=${KLOG:-$REPO/advfs-linux/module/advfs_log5.c}
mkdir -p "$OUT/module"
cp "$KLOG" "$OUT/module/advfs_log5.c"
cp "$REPO/advfs-linux/module/advfs_log5.h" "$OUT/module/"
echo '#include "kernel5.h"' >"$OUT/module/advfs_internal.h"
mkdir -p "$OUT/module/linux"
echo '#include "kernel5.h"' >"$OUT/module/linux/buffer_head.h"

build()
{
	name=$1
	what=$2
	shift 2
	${CC:-gcc} -std=gnu11 -g -Wall -Wno-address-of-packed-member \
		-I"$OUT/module" -I"$HERE" \
		-I"$REPO/include" -I"$REPO/lib/advfs/include" "$@" \
		"$HERE/$what.c" "$HERE/disk.c" "$HERE/sim.c" "$LOG" \
		"$REPO/lib/advfs/advfs5_run.c" "$REPO/lib/advfs/advfs5_blk.c" \
		"$REPO/lib/advfs/advfs5_crc.c" -o "$OUT/$name"
}

# The checksums of x86 are much faster than those in C
! grep -qs sse4_2 /proc/cpuinfo || set -- -msse4.2 "$@"
SAN="-O1 -fsanitize=address,undefined -fno-sanitize=alignment"
build sim log5 -O2 "$@"
build sim-san log5 $SAN "$@"
build ksim module5 -O2 "$@"
build ksim-san module5 $SAN "$@"
