#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# build.sh - build the model of the log of version 5, see README.md
#
# usage: build.sh <directory> [option of the compiler...]
#
# <directory> gets "sim", and "sim-san" with the address and undefined behaviour
# sanitizers.
set -eu

OUT=${1:?usage: build.sh <directory> [option of the compiler...]}
shift
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
LOG=${LOG:-$REPO/lib/advfs/advfs5_log.c}	# for mutants.sh
mkdir -p "$OUT"

build()
{
	name=$1
	shift
	${CC:-gcc} -std=gnu11 -g -Wall -Wno-address-of-packed-member \
		-I"$REPO/include" -I"$REPO/lib/advfs/include" "$@" \
		"$HERE/log5.c" "$HERE/sim.c" "$LOG" "$REPO/lib/advfs/advfs5_run.c" \
		"$REPO/lib/advfs/advfs5_blk.c" "$REPO/lib/advfs/advfs5_crc.c" -o "$OUT/$name"
}

# The checksums of x86 are much faster than those in C
! grep -qs sse4_2 /proc/cpuinfo || set -- -msse4.2 "$@"
build sim -O2 "$@"
build sim-san -O1 -fsanitize=address,undefined -fno-sanitize=alignment "$@"
