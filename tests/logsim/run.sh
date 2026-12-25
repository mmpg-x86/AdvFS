#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# run.sh - many histories in parallel, see README.md
#
# usage: run.sh <sim> [histories-per-kind [first-seed]]
#
# Runs the kinds of histories that the new module has to pass: only the new
# module, and the old one followed by the new one. JOBS is the number of
# processes. Prints the failures, and ends with 1 if there are any.
set -eu

SIM=${1:?usage: run.sh <sim> [histories-per-kind [first-seed]]}
COUNT=${2:-20000}
FIRST=${3:-1}
JOBS=${JOBS:-$(nproc)}
STEP=1000

for who in new old-first; do
	for start in mixed end limit low; do
		opt="-w $who"
		[ $start = mixed ] || opt="$opt -s $start"
		s=$FIRST
		while [ "$s" -lt $((FIRST + COUNT)) ]; do
			e=$((s + STEP))
			[ $e -le $((FIRST + COUNT)) ] || e=$((FIRST + COUNT))
			echo "$opt $s $e"
			s=$e
		done
	done
done | xargs -P "$JOBS" -I{} sh -c '
	out=$("$0" $1 2>&1) && exit 0
	echo "sim $1:"
	echo "$out" | grep -v "^mounts" | head -20
	exit 1' "$SIM" {} && echo "no failures" || exit 1
