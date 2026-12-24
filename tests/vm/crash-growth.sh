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
bad=0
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

	p=0
	for ((e = 1; e <= entries; e++)); do
		$REPLAY --log $LOG --replay /tmp/base.img --start-entry $((e - 1)) --limit 1 \
		    >/dev/null || { fail "replay of write $e"; break; }
		cat /tmp/base.img > $DEV
		dmesg -c > /dev/null
		if ! mount -t advfs $DEV $M; then
			fail "$name, write $e: does not mount"; dmesg | grep advfs; continue
		fi
		if dmesg | grep -q "read-only"; then
			fail "$name, write $e: mounted read-only"; dmesg | grep advfs
		fi
		[ "$(pages)" = "$p" ] || {
			p=$(pages); echo "write $e: $p pages"
			gzip -1 < /tmp/base.img > "/out/${name%% *}-write$e.img.gz"
		}
		synced=$(awk -v e=$e -v s="$first" '$1 < e { s = $2 } END { print s }' /tmp/synced)
		have=$(ls $M | grep -c '^f')
		[ "$have" -ge "$synced" ] || fail "$name, write $e: $have files, $synced were synced"
		[ "$(stat -c %F $M/f* 2>/tmp/err | grep -c 'regular')" = "$have" ] ||
		    { fail "$name, write $e: unreadable files"; head -n 3 /tmp/err; }
		for n in 1 2 3; do echo "$n $e" > $M/new$n || fail "$name, write $e: no new file"; done
		umount $M
		mount -t advfs $DEV $M && [ "$(cat $M/new1 $M/new2 $M/new3)" = "1 $e
2 $e
3 $e" ] || fail "$name, write $e: new files lost"
		umount $M
		if ! /opt/advfs/fsck_advfs $DEV > /tmp/fsck.log 2>&1; then
			fail "$name, write $e: fsck"; grep ERR /tmp/fsck.log | head -n 5
		fi
		[ $bad -lt 10 ] || { echo "too many failures"; return; }
	done
}

scenario "BMT" 488 24
scenario "tag directory" 950 16
echo "$bad failures"
[ $bad = 0 ]
