#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# run.sh - many histories in parallel, see README.md
#
# usage: run.sh <directory of build.sh> [histories [first-seed]]
#
# JOBS is the number of processes. Prints the failures, and ends with 1 if there
# are any.
set -eu

DIR=${1:?usage: run.sh <directory of build.sh> [histories [first-seed]]}
COUNT=${2:-20000}
FIRST=${3:-1}
JOBS=${JOBS:-$(nproc)}
STEP=200

s=$FIRST
while [ "$s" -lt $((FIRST + COUNT)) ]; do
	for sim in sim sim sim-few sim-san; do
		echo "$sim $s"
		s=$((s + STEP))
	done
done | xargs -P "$JOBS" -L 1 sh -c '
	out=$("$0/$2" "$3" "$1" 2>&1) && exit 0
	echo "$2: $out" | head -20
	exit 1' "$DIR" "$STEP" && echo "no failures" || exit 1
