#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# mutants.sh - does the simulator find bugs that are put in on purpose?
#
# usage: mutants.sh <directory> [histories]
#
# log5.c has some of them as BUG, the others are changes of advfs5_log.c. Prints
# how many histories fail with each, and whether tests/unit/test_log5 does. Ends
# with 1 if nothing finds one that should be found. Nothing has to find 6.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
OUT=${1:?usage: mutants.sh <directory> [histories]}
COUNT=${2:-100000}
missed=0

# Change the code of the module, for the bugs that are in there
change()
{
	case $1 in
	1)	sed 's/i < g->ring - scan->used;/i <= g->max_flight * g->max_seg \&\& &/' ;;
	2)	sed 's/^\(\t\tif (state == ADVFS5_LOG_OK && s.seq > seq\) &&$/\1)\n\t\t\ti = g->ring;\n&/' ;;
	17)	sed 's/anchor.durable_seq >= seq/anchor.durable_seq >= seq \&\& 0/' ;;
	23)	sed 's/ || ADVFS_R64(h.pos) != pos//' ;;
	24)	sed 's/ADVFS_R32(f.crc_crc) != before/(void)before, 0/' ;;
	25)	sed 's/^\t\treturn ADVFS5_LOG_NEWER;/\t\treturn ADVFS5_LOG_TAIL;/' ;;
	26)	sed 's/^\t\t\tscan->bad_page = io->bad_page;/&\n\t\tif (state == ADVFS5_LOG_IO)\n\t\t\treturn state;/' ;;
	27)	sed 's/damage = scan->bad_page != ADVFS5_LOG_NO_PAGE/damage = 0/' ;;
	*)	cat ;;
	esac
}

while read -r n what; do
	mkdir -p "$OUT/$n"
	LOG="$OUT/$n/advfs5_log.c"
	export LOG
	change "$n" <"$REPO/lib/advfs/advfs5_log.c" >"$LOG"
	case $n in
	1 | 2 | 17 | 23 | 24 | 25 | 26 | 27)
		! cmp -s "$LOG" "$REPO/lib/advfs/advfs5_log.c" || {
			echo "$n: advfs5_log.c is not as expected" >&2
			exit 2
		} ;;
	esac
	sh "$HERE/build.sh" "$OUT/$n" -DBUG="$n"
	found=$(sh "$HERE/run.sh" "$OUT/$n/sim" "$COUNT" 2>&1 |
		sed -n 's/^FAIL \(seed [0-9]*\):.*/\1/p; /has crashed$/p' |
		sort -u | wc -l)
	${CC:-gcc} -I"$REPO/include" -I"$REPO/lib/advfs/include" \
		"$REPO/tests/unit/test_log5.c" "$LOG" \
		"$REPO/lib/advfs/advfs5_run.c" "$REPO/lib/advfs/advfs5_crc.c" \
		-o "$OUT/$n/unit"
	unit=
	"$OUT/$n/unit" >/dev/null || unit=", and test_log5"
	echo "$n: $found of $COUNT$unit: $what"
	[ "$found" -gt 0 ] || [ "$unit" ] || [ "$n" = 6 ] || missed=1
done <<LIST
1 the search behind a missing segment ends after as many largest segments as can be under way
2 it stops at the first segment that it finds
3 the first segment of an epoch is not durable before the anchors
4 different anchors are not made the same before a recovery
5 no flush between the replay and the anchors
6 a mount does not begin a new epoch (the checksums of the segments before find it too)
7 no free unit in front of the tail
8 blocks go to their place before their segment is durable
9 a change during that write does not need the whole block
10 no flush before the tail moves
11 only anchor A is written
12 a freed block gets file data at once
13 no limit for the segments under way
14 file data are not flushed before the transaction that shows them
15 no checksum of the segment before
16 blocks go to their place before anything says that their segment was durable
17 recovery does not look at that number in the anchors
18 a recovery writes the better anchor first
19 a freed block gets file data before anything says that its release was durable
20 a recovery does not flush what it has read, which can be only in the cache of the device
21 a block counts as flushed if it arrives during the flush
22 a recovery writes a wrong segment number into the blocks
23 the place of a segment is not checked
24 the checksum of the checksums is not checked
25 a segment of a type that is not known counts as torn
26 a page that cannot be read always refuses the mount
27 a page that cannot be read is reported as other damage
LIST
exit $missed
