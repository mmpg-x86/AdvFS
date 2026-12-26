#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# advfs-volume: list, add, remove and cancel volumes of a mounted filesystem. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/volume-tool.sh
# kernel modules: dm-delay
set -u
M=/mnt/test W=/mnt/v5
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=4g none $W || exit 1
bad=0
fail() { echo "FAIL: $*"; tail -n 5 /tmp/out; bad=$((bad + 1)); }
# tool <exit status> <text in the output> <argument> ...
tool() {
	local want=$1 text=$2 rc
	shift 2
	/opt/advfs/advfs-volume "$@" > /tmp/out 2>&1 < /dev/null
	rc=$?
	[ $rc = "$want" ] || { fail "$ver: $*: exit status $rc, not $want"; return 1; }
	grep -qF -- "$text" /tmp/out || { fail "$ver: $*: no \"$text\""; return 1; }
}
device() { truncate -s "$2" "$W/$1.img"; losetup -f --show "$W/$1.img"; }
sums() { (cd $M/d && sha256sum -- * | sha256sum); }
state() { /opt/advfs/advfs-volume list $M | awk -v n="$1" '$1 == n { print $2 " " $3 }'; }
# Mount it again with what the tool has printed
again() {
	local opt
	opt=$(sed -n 's/^  -o //p' /tmp/cmd)
	[ -n "$opt" ] || { fail "$ver: no option"; return 1; }
	umount $M && mount -t advfs -o "$extra$opt" "$A" $M || fail "$ver: mount -o $opt"
}

refused() {	# what must not get lost, or cannot work
	tool 1 "not on a mounted AdvFS" list /tmp
	tool 1 "not a block device" add /dev/null $M
	tool 1 "losetup" add $W/2.img $M
	tool 1 "nothing written" add "$A" $M
	tool 1 "No such file" add /dev/nothing $M
	tool 1 "colon" add "$B:x" $M
	mkfs.ext4 -q "$B" || fail "mkfs.ext4"
	sum=$(sha256sum < $W/2.img)
	tool 1 "ext2, ext3 or ext4 on it, use -F" add "$B" $M
	mkdir -p /mnt/other
	mount -o ro,noload "$B" /mnt/other && {
		tool 1 "mounted" add -F "$B" $M
		umount /mnt/other
	}
	tool 1 "no volume of this filesystem" remove "$B" $M
	tool 1 "none with this number" remove 9 $M
	tool 1 "is not removed" remove 1 $M
	tool 1 "" cancel 1 $M
	mount -o remount,ro $M
	tool 1 "Read-only" add -F "$B" $M
	mount -o remount,rw $M
	tool 2 "usage" add "$B"
	tool 2 "usage" add -n 0 "$B" $M
	tool 2 "usage" list
	tool 2 "usage" move 1 $M
}

run() {		# version, option of mkfs, option of mount
	ver=$1 extra=$3
	echo "== version $ver"
	A=$(device 1 300m) B=$(device 2 400m)
	# shellcheck disable=SC2086
	/opt/advfs/mkfs_advfs -F $2 "$A" > /tmp/out 2>&1 || { fail "mkfs"; return; }
	mount -t advfs -o "${extra}rw" "$A" $M || { fail "mount"; return; }
	mkdir $M/d
	for i in $(seq 20); do head -c 10m /dev/urandom > "$M/d/$i"; done
	refused
	[ "$(sha256sum < $W/2.img)" = "$sum" ] || fail "$ver: written to a disk that was refused"
	# A slow disk, so that there is time to stop a removal
	dmsetup create slow --table "0 $((400 * 2048)) delay $B 0 0"
	tool 0 "is volume 2 now" add -F /dev/mapper/slow $M || return
	# And a third one, as the option is another one then
	C=$(device 3 100m)
	tool 0 "is volume 7 now" add -F -n 7 "$C" $M
	cp /tmp/out /tmp/cmd
	[ "$(state 2)" = "in use" ] || fail "$ver: state $(state 2)"
	tool 0 "/dev/" list -b $M
	cat /tmp/out
	for i in $(seq 21 45); do head -c 10m /dev/urandom > "$M/d/$i"; done
	sum=$(sums)
	again || return
	[ "$(sums)" = "$sum" ] || fail "$ver: contents after the mount"

	tool 0 "Volume 7 is removed" remove "$C" $M
	[ "$(sums)" = "$sum" ] || fail "$ver: contents without volume 7"

	# There is no room for all of it
	tool 1 "enough room" remove 2 $M
	[ "$(state 2)" = "in use" ] || fail "$ver: state $(state 2) without room"
	rm $M/d/{1..30}
	sync
	sum=$(sums)
	dmsetup suspend slow
	dmsetup reload slow --table "0 $((400 * 2048)) delay $B 0 400"
	dmsetup resume slow
	echo 3 > /proc/sys/vm/drop_caches
	/opt/advfs/advfs-volume remove /dev/mapper/slow $M > /tmp/out 2>&1 &
	kid=$!
	for _ in $(seq 300); do
		grep -q "Ctrl-C cancels" /tmp/out && break
		sleep 0.2
	done
	sleep 1.5
	# The shell lets it ignore SIGINT
	kill -TERM $kid 2>/dev/null
	wait $kid
	rc=$?
	cat /tmp/out
	if [ $rc = 0 ]; then
		fail "$ver: the removal was over before it could be cancelled"
	else
		grep -q "it was cancelled" /tmp/out || fail "$ver: cancelled: $rc"
		[ "$(state 2)" = "in use" ] || fail "$ver: state $(state 2), cancelled"
	fi
	[ "$(sums)" = "$sum" ] || fail "$ver: contents after that"
	dmsetup suspend slow
	dmsetup reload slow --table "0 $((400 * 2048)) delay $B 0 0"
	dmsetup resume slow

	tool 0 "Volume 2 is removed" remove /dev/mapper/slow $M
	cat /tmp/out
	[ -z "$(state 2)" ] || fail "$ver: it is still in the list"
	dmsetup remove slow || fail "$ver: the device is busy"
	[ "$(sums)" = "$sum" ] || fail "$ver: contents at the end"
	umount $M
	/opt/advfs/fsck_advfs -n "$A" > /tmp/out 2>&1 || fail "$ver: fsck_advfs"
	losetup -d "$A" "$B" "$C"
	rm $W/*.img
}

ver=
for v in ${VERSIONS:-4 5}; do
	case $v in
	4) run 4 "" "" ;;
	5) run 5 "-x v5" experimental, ;;
	esac
done
echo "$bad failures"
[ $bad = 0 ]
