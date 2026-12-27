#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# check.sh <directory>: judge the volumes of tests/tru64-image in it.  Also
# damages a copy of one, as a judge that finds nothing is no judge.
set -u
cd "$(dirname "$0")" || exit 1
dir=$1
bad=0
n=0
for first in "$dir"/v[34]-*.img; do
	case=${first##*/}
	case=${case%.img}
	set -- "$first"
	case $case in
	*.2) continue ;;
	*.1) case=${case%.1}; set -- "$first" "${first%.1.img}.2.img" ;;
	esac
	# These have pages of version 2, which fixfdmn does not know
	case $case in *raised*) continue ;; esac
	n=$((n + 1))
	out=$(./judge.sh "$@")
	rc=$?
	# It counts the header of the record as data, so it misses the end of a
	# property list that needs only 4 bytes of a second mcell
	if [ "$case" = v3-proplists ] && [ $rc -eq 1 ] &&
	    [ "$(echo "$out" | grep -c 'FOUND')" -eq 1 ] &&
	    echo "$out" | grep -q 'Missing Head of prop list'; then
		rc=0
	fi
	if [ $rc -ne 0 ]; then
		echo "$case:"
		echo "$out" | head -n 20
		bad=$((bad + 1))
	fi
done
[ $n -gt 0 ] || { echo "no volumes in $dir"; exit 1; }

# The bitmap of the storage is at block 112 in version 3: set other bits
mkdir -p build/run
cp "$dir/v3-basic.img" build/run/bad.img || exit 1
printf '\125\252\125\252' | dd of=build/run/bad.img bs=1 \
    seek=$((112 * 512 + 2000)) conv=notrunc status=none || exit 1
if ./judge.sh build/run/bad.img >build/run/bad.out; then
	echo "the judge does not see damage in the storage bitmap"
	bad=$((bad + 1))
fi

# The kernel's recovery and the repair program have to understand each other
for v in 3 4; do
	cp "$dir/v$v-dirtylog.img" build/run/replayed.img || exit 1
	if ! ./recover build/run/replayed.img >build/run/replayed.out 2>&1 ||
	    cmp -s "$dir/v$v-dirtylog.img" build/run/replayed.img ||
	    ! ./judge.sh build/run/replayed.img >>build/run/replayed.out; then
		echo "v$v-dirtylog after the recovery:"
		cat build/run/replayed.out
		bad=$((bad + 1))
	fi
done
echo "$n domains judged, $bad failures"
[ $bad -eq 0 ]
