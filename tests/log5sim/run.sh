#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# run.sh - many histories in parallel, see README.md
#
# usage: run.sh <sim> [histories [first-seed]]
#
# Prints the failures, and ends with 1 if there are any. JOBS is the number of
# processes.
set -eu

SIM=${1:?usage: run.sh <sim> [histories [first-seed]]}
COUNT=${2:-100000}
FIRST=${3:-1}
JOBS=${JOBS:-$(nproc)}
STEP=$((COUNT / JOBS / 4 + 1))

s=$FIRST
while [ "$s" -lt $((FIRST + COUNT)) ]; do
	e=$((s + STEP - 1))
	[ $e -lt $((FIRST + COUNT)) ] || e=$((FIRST + COUNT - 1))
	echo "$s $e"
	s=$((e + 1))
done | xargs -P "$JOBS" -I{} sh -c '
	out=$("$0" $1 2>&1)
	rc=$?
	[ $rc -ne 0 ] || exit 0
	echo "$out" | grep -v " mounts, "
	[ $rc -eq 1 ] || echo "sim $1 has crashed"
	exit 1' "$SIM" {} && echo "no failures" || exit 1
