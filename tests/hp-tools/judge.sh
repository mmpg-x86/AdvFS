#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# judge.sh <volume>...: what HP's fixfdmn finds in a domain.  Give all of its
# volumes.  They are only read.
#
# Prints the findings.  The exit status is 0 if there are none, 1 if there are
# some, and 2 if fixfdmn could not do its work.  Its log stays in build/run, in
# a directory for each domain, or in $JUDGE_RUN.
set -u
here=$(cd "$(dirname "$0")" && pwd)
[ $# -gt 0 ] || { echo "usage: judge.sh <volume>..." >&2; exit 2; }
[ -x "$here/fixfdmn" ] || { echo "no fixfdmn: see README.md" >&2; exit 2; }
for v; do realpath -e "$v" || exit 2; done >/dev/null
name=$(basename "$1" .img)-$(realpath "$@" | cksum | cut -d' ' -f1)
run=${JUDGE_RUN:-$here/build/run/$name}
mkdir -p "$run/fdmns/domain" || exit 2
n=0
for v; do
	n=$((n + 1))
	ln -sfn "$(realpath "$v")" "$run/fdmns/domain/vol$n" || exit 2
done

log=$run/fixfdmn.domain.log
: >"$log"
ADVFS_FDMNS=$run/fdmns timeout "${JUDGE_SECONDS:-300}" "$here/fixfdmn" -n \
    -d "$run" domain </dev/null >"$run/out" 2>&1
rc=$?
# It always empties the log, in memory, and says how it found the root tag file
grep -v '| \(INFO\|SUMMARY\) |\|the log is marked as empty\|rootTagVolume via\|^$' \
    "$log" | cut -d'|' -f2- >"$run/found"
cat "$run/found"
if [ $rc -ne 0 ] || ! grep -q '| Completed' "$log"; then
	echo "fixfdmn did not get to its end, exit status $rc:"
	tail -n 5 "$run/out"
	exit 2
fi
[ ! -s "$run/found" ]
