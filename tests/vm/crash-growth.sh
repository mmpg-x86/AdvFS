#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Crash at every single write while the BMT and the tag directory grow. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-growth.sh
#
# dm-log-writes records what reaches the device during the growth. After every
# recorded write the state of the device is mounted, which replays the journal.
# Every file from before the last sync must be there and the volume must take
# new files.
set -u
MB=16
DEV=/dev/vda LOG=/dev/vdb M=/mnt/test
REPLAY=/xfstests/src/log-writes/replay-log
RBMT=32	# its first page
bad=0 torn_ones=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }

# Newer versions of mkfs_advfs do not overwrite a filesystem without -F
FORCE=
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
format() { /opt/advfs/mkfs_advfs $FORCE -s ${MB}m -d crash -f default $DEV >/dev/null || exit 1; }
make_files() { # first, last
	local n
	for ((n = $1; n <= $2; n++)); do : > $M/f$n || fail "create of f$n"; done
}
pages() { dmesg | sed -n 's/.*tag directory: \([0-9]*\) pages.*BMT: \([0-9]*\) pages.*/\1+\2/p' | tail -n 1; }

# check <image> <what is torn>: mount it, look for the files and make new ones.
# The variables are those of scenario.
check() {
	local img=$1 torn=$2
	cat "$img" > $DEV
	dmesg -c > /dev/null
	if ! mount -t advfs $DEV $M; then
		fail "$name, write $e$torn: does not mount"; dmesg | grep advfs; return
	fi
	if dmesg | grep -q "read-only"; then
		fail "$name, write $e$torn: mounted read-only"; dmesg | grep advfs
	fi
	[ "$(pages)" = "$p" ] || {
		p=$(pages); echo "write $e$torn: $p pages"
		gzip -1 < "$img" > "/out/${name%% *}-write$e${torn:+-torn}.img.gz"
	}
	synced=$(awk -v e=$e -v s="$first" '$1 < e { s = $2 } END { print s }' /tmp/synced)
	have=$(ls $M | grep -c '^f')
	[ "$have" -ge "$synced" ] || fail "$name, write $e$torn: $have files, $synced were synced"
	[ "$(stat -c %F $M/f* 2>/tmp/err | grep -c 'regular')" = "$have" ] ||
	    { fail "$name, write $e$torn: unreadable files"; head -n 3 /tmp/err; }
	for n in 1 2 3; do echo "$n $e" > $M/new$n || fail "$name, write $e$torn: no new file"; done
	umount $M
	mount -t advfs $DEV $M && [ "$(cat $M/new1 $M/new2 $M/new3)" = "1 $e
2 $e
3 $e" ] || fail "$name, write $e$torn: new files lost"
	umount $M
	if ! /opt/advfs/fsck_advfs $DEV > /tmp/fsck.log 2>&1; then
		fail "$name, write $e$torn: fsck"; grep ERR /tmp/fsck.log | head -n 5
	fi
}

# scenario <name> <files before> <files during the recording>
scenario() {
	local name=$1 first=$2 last=$(($2 + $3)) sectors entries e synced have p n
	echo "== $name"
	format
	mount -t advfs $DEV $M || exit 1
	make_files 1 "$first"
	umount $M
	cat $DEV | head -c ${MB}M > /tmp/base.img

	sectors=$((MB * 2048))
	dmsetup create lw --table "0 $sectors log-writes $DEV $LOG" || exit 1
	mount -t advfs /dev/mapper/lw $M || exit 1
	: > /tmp/marks
	for ((n = first + 1; n <= last; n += 8)); do
		make_files $n $((n + 7))
		sync -f $M
		dmsetup message lw 0 mark "s$((n + 7))"
		echo $((n + 7)) >> /tmp/marks
	done
	umount $M
	dmsetup remove lw

	entries=$($REPLAY --log $LOG --num-entries)
	: > /tmp/synced
	while read -r n; do
		e=$($REPLAY --log $LOG --find --end-mark "s$n" | head -n 1)
		echo "${e%%@*} $n" >> /tmp/synced
	done < /tmp/marks
	echo "$entries writes recorded"

	dd if=/tmp/base.img of=/tmp/rbmt.old bs=8k skip=$RBMT count=1 status=none
	p=0
	for ((e = 1; e <= entries; e++)); do
		$REPLAY --log $LOG --replay /tmp/base.img --start-entry $((e - 1)) --limit 1 \
		    >/dev/null || { fail "replay of write $e"; break; }
		check /tmp/base.img ""
		# The same with only the first four sectors of the RBMT written:
		# the cells of the maps, without the ones chained to them
		dd if=/tmp/base.img of=/tmp/rbmt.new bs=8k skip=$RBMT count=1 status=none
		if ! cmp -s /tmp/rbmt.new /tmp/rbmt.old; then
			cp /tmp/base.img /tmp/torn.img
			dd if=/tmp/rbmt.old of=/tmp/torn.img bs=512 skip=4 \
			    seek=$((RBMT * 16 + 4)) count=12 conv=notrunc status=none
			check /tmp/torn.img " (RBMT torn)"
			torn_ones=$((torn_ones + 1))
		fi
		cp /tmp/rbmt.new /tmp/rbmt.old
		[ $bad -lt 10 ] || { echo "too many failures"; return; }
	done
}

scenario "BMT" 488 24
scenario "tag directory" 950 16
[ $torn_ones -gt 0 ] || fail "no write of the RBMT seen"
echo "$torn_ones torn writes, $bad failures"
[ $bad = 0 ]
