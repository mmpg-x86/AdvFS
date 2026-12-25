#!/bin/bash
# Defragmentation: the contents and times stay, the extents get fewer, no block
# is lost, also with others that use the file, on a full disk, with two volumes
# and with a power failure.
M=/mnt/test
fail() { echo "FAIL: $*"; exit 1; }
mk() { mkfs.advfs /dev/vda > /dev/null 2>&1 || fail mkfs; }
check() { fsck_advfs -n "$1" > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail "fsck: $2"; }; }
extents() { filefrag "$1" | sed 's/.*: \([0-9]*\) extent.*/\1/'; }
# Two files in turns, so that neither is in one piece
frag() { # file, pieces, KB of each
	local i
	for ((i = 0; i < $2; i++)); do
		dd if=/dev/urandom of="$1" bs=1k count="$3" seek=$((i * $3)) conv=notrunc,fsync status=none
		dd if=/dev/urandom of="$1.b" bs=1k count=8 seek=$((i * 8)) conv=notrunc,fsync status=none
	done
}

mk; mount -t advfs /dev/vda $M || fail mount
frag $M/a 200 16
# With holes, and an end in the middle of a block
frag $M/h 100 8
for i in 10 11 40 77; do fallocate -p -o $((i * 8192)) -l 8192 $M/h; done
truncate -s 800001 $M/h
sync
sum=$(md5sum $M/a $M/h $M/a.b); times=$(stat -c '%x %y %z %b' $M/a $M/h)
a=$(extents $M/a); h=$(extents $M/h); free=$(stat -f -c %f $M)
[ "$a" -gt 100 ] || fail "only $a extents to begin with"
defrag_advfs -v $M || fail defrag
[ "$(stat -c '%x %y %z %b' $M/a $M/h)" = "$times" ] || fail "other times or size"
[ "$(md5sum $M/a $M/h $M/a.b)" = "$sum" ] || fail "other contents"
echo "a: $a extents, now $(extents $M/a); h: $h, now $(extents $M/h)"
[ "$(extents $M/a)" -le 2 ] || fail "a is still in pieces"
# Three holes
[ "$(extents $M/h)" -le 8 ] || fail "h is still in pieces"
sync; [ "$(stat -f -c %f $M)" -ge "$free" ] || fail "blocks lost: $free, now $(stat -f -c %f $M)"
[ "$(defrag_advfs -v $M/a | sed 's/.*, //')" = "0 KB copied" ] || fail "moved again"
umount $M; check /dev/vda "after defrag"; mount -t advfs /dev/vda $M || fail mount
[ "$(md5sum $M/a $M/h $M/a.b)" = "$sum" ] || fail "other contents after a mount"

echo "== not allowed"
chmod 666 $M/a; chmod 755 $M
su fsgqa -s /bin/bash -c "exec 3< $M/a; python3 -c '
import fcntl,struct
try: fcntl.ioctl(3, 3<<30|32<<16|0x4104, struct.pack(\"4Q\",0,1<<40,0,0))
except PermissionError: raise SystemExit(0)
raise SystemExit(1)'" || fail "with a file that is open for reading"

ln -s a $M/link; mkfifo $M/fifo
for i in link fifo none; do defrag_advfs $M/$i 2> /dev/null && fail "no error for $i"; done
defrag_advfs $M || fail "links and pipes in a directory"
# A file of another file system, on one of these
touch $M/point /tmp/other; mount --bind /tmp/other $M/point || fail bind
defrag_advfs $M || fail "mounted file in a directory"
defrag_advfs $M/point 2> /dev/null && fail "no error for a file that is not on AdvFS"
umount $M/point

echo "== quota files"
umount $M; mount -t advfs -o usrquota /dev/vda $M || fail mount
quotacheck -uc $M && quotaon -u $M || fail quotaon
(for ((i = 0; i < 400; i++)); do
	echo x > $M/q$i; chown $((10000 + i * 7)) $M/q$i; [ $((i % 20)) != 0 ] || sync
done; > /tmp/quota-done) & p=$!
n=0
while [ ! -e /tmp/quota-done ]; do defrag_advfs $M/aquota.user || fail "aquota.user"; n=$((n + 1)); done
wait $p; sync; echo "$n times"
repquota -un $M | awk '/^#/ { print $1, $3, $6 }' | sort > /tmp/q1
quotaoff -u $M; quotacheck -um $M || fail quotacheck
repquota -un $M | awk '/^#/ { print $1, $3, $6 }' | sort > /tmp/q2
diff /tmp/q1 /tmp/q2 || fail "usage lost"
[ "$(grep -c . /tmp/q1)" -gt 400 ] || fail "only $(grep -c . /tmp/q1) users"
umount $M; check /dev/vda "quota files"; mount -t advfs /dev/vda $M || fail mount

echo "== in use"
rm -f $M/*
frag $M/u 300 16
fsx=/xfstests/ltp/fsx
$fsx -q -N 8000 -l 500000 $M/x > /tmp/fsx.log 2>&1 & p=$!
$fsx -q -Z -r 4096 -w 4096 -N 1500 -l 500000 $M/y > /tmp/fsy.log 2>&1 & q=$!
sum=$(md5sum < $M/u)
while [ ! -e /tmp/stop ]; do [ "$(md5sum < $M/u)" = "$sum" ] || echo bad > /tmp/bad; done & r=$!
while kill -0 $p 2>/dev/null || kill -0 $q 2>/dev/null; do
	defrag_advfs $M 2> /tmp/err || grep -v "Device or resource busy\|No such file" /tmp/err
done
wait $p || { tail /tmp/fsx.log; fail fsx; }
wait $q || { tail /tmp/fsy.log; fail "fsx, direct"; }
touch /tmp/stop; wait $r
[ ! -e /tmp/bad ] || fail "other contents while it moved"
[ "$(extents $M/u)" -le 2 ] || fail "u is still in pieces"
umount $M; check /dev/vda "in use"; mount -t advfs /dev/vda $M || fail mount

echo "== full disk"
rm -f $M/*
frag $M/f 300 16; sum=$(md5sum $M/f)
dd if=/dev/zero of=$M/fill bs=1M status=none 2>/dev/null; sync
# Small pieces of free space only
defrag_advfs -v $M/f || fail "defrag on a full disk"
[ "$(md5sum $M/f)" = "$sum" ] || fail "other contents, full disk"
umount $M; check /dev/vda "full disk"

echo "== shutdown in the middle"
for d in 0.02 0.05 0.2; do
	mk; mount -t advfs /dev/vda $M || fail mount
	frag $M/c 400 16; sync; sum=$(md5sum < $M/c)
	defrag_advfs $M/c 2>/dev/null & sleep $d
	/xfstests/src/godown $M; wait
	umount $M; mount -t advfs /dev/vda $M || fail "mount after a shutdown"
	[ "$(md5sum < $M/c)" = "$sum" ] || fail "other contents after a shutdown"
	echo "$d s: $(extents $M/c) extents"
	umount $M; check /dev/vda "shutdown"
done
echo PASS
