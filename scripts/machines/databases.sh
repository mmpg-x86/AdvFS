#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# databases.sh -- PostgreSQL and MySQL all the time, with db.sh. Needs no drive.
#
# A turn is for version 4, version 5 or the layout of Tru64 (t64): the main and the concurrency tests of PostgreSQL, then
# CUT_SECS seconds of load and power cuts for each of the two. Once a day and version also
# the long suites: recovery and backup of PostgreSQL, InnoDB of MySQL.
MACHINE=databases
. "$(dirname "$(realpath "$0")")/common.sh"
CUT_SECS=${CUT_SECS:-3600} L=mainline-advfs-gcc-long
TAP=(src/test/recovery src/bin/pg_basebackup src/bin/pg_rewind src/bin/pg_combinebackup
    src/bin/pg_verifybackup src/bin/pg_checksums src/bin/pg_ctl src/bin/initdb)
export QEMU_CPUS=4 QEMU_MEM=${QEMU_MEM:-5000}

db() { # v4|v5|t64, seconds, what, arguments
	local f=$1 secs=$2 what=$3 mod=main tools=main ko td null commit cmd label=$1-$3
	shift 3
	[ "$f" != v5 ] || { mod=v5 tools=v5tools; }
	room
	ko=$(module $mod $L) && td=$(tooldir $tools) && null=$(nullblk $L) || { sleep 600; return 1; }
	commit=${ko#"$CT/build/$mod-"} commit=${commit:0:8}
	RUN=$CT/runs/$MACHINE/$(date +%m%d-%H%M%S)-$label
	mkdir -p "${RUN%/*}"
	now "$label: $commit on $L"
	echo "$RUN" > "$CT/state/$MACHINE.run"
	cmd="cd $HARNESS; NULL_BLK=$null QEMU_CPUS=$QEMU_CPUS QEMU_MEM=$QEMU_MEM scripts/machines/db.sh -t $secs $what $f $(K $L) $ko $td $*"
	(cd "$HARNESS" && NULL_BLK=$null scripts/machines/db.sh -t "$secs" -o "$RUN" "$what" "$f" \
	    "$(K $L)" "$ko" "$td" "$@") > "$RUN.log" 2>&1
	mv "$RUN.log" "$RUN/run.log" 2>/dev/null
	BAD=$(triage "$RUN" "$label" "$cmd #")
	rm -f "$CT/state/$MACHINE.run"
	say "$label: $BAD to look at"
	echo "$(date '+%F %T') $label $commit $L: $(awk '{ n[$1]++ } END { for (r in n) printf "%s=%d ", r, n[r] }' "$RUN/summary.txt" 2>/dev/null)bad=$BAD" >> "$CT/state/$MACHINE.history"
	"$HARNESS/scripts/machines/status.sh" > /dev/null || true
	prune
	[ -f "$RUN/summary.txt" ] || sleep 300
}

while :; do
	reload
	update
	# As soon as db.sh knows them
	t64=; ! grep -q "|t64|" "$HARNESS/scripts/machines/db.sh" || t64=t64
	for f in v4 v5 $t64; do
		db $f 5400 pg-regress 1
		db $f 5400 pg-isolation 1
		db $f "$CUT_SECS" cuts-pg
		db $f "$CUT_SECS" cuts-mysql
		day=$CT/state/databases-long-$f
		[ -z "$(find "$day" -mmin -1380 2>/dev/null)" ] || continue
		touch "$day"
		db $f 14400 pg-tap "${TAP[@]}"
		# alter_kill fails on ext4, too
		db $f 14400 mysql --suite=innodb --skip-test=alter_kill
	done
	[ "${ONCE:-0}" = 0 ] || break
done
exit
