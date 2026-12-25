#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Move the files of an old volume to a new one with advfs-migrate, as root. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/migrate.sh
# With ADVFS_TEST_IMAGES=tests/tru64-image/images (from "make tru64") it also
# moves the volumes in the layout of Tru64, and compares the files with their
# listings.
set -u
A=/tmp/old B=/tmp/new bad=0 n=0
umount /mnt/test /mnt/scratch 2>/dev/null
mkdir -p $A $B

fail()
{
	echo "FAIL: $*"
	bad=$((bad + 1))
}

new()		# an empty volume in $B
{
	umount $B 2>/dev/null
	mkfs_advfs -F /dev/vdb > /tmp/mkfs.log 2>&1 && mount -t advfs /dev/vdb $B ||
		{ echo "FAIL: no new volume"; cat /tmp/mkfs.log; exit 1; }
}

expect()	# <exit status> <text> <arguments>: run it
{
	local want=$1 text=$2 rc
	shift 2
	advfs-migrate "$@" > /tmp/log 2>&1
	rc=$?
	if [ $rc != "$want" ] || ! grep -q -- "$text" /tmp/log; then
		fail "advfs-migrate $*: exit status $rc"
		tail -n 12 /tmp/log | cut -c1-200
	fi
}

echo "== a volume of the Linux module"
mkfs_advfs -F /dev/vda > /dev/null 2>&1 && mount -t advfs /dev/vda $A || exit 1
cd $A || exit 1
echo hi > f; chown 12:34 f; chmod 6755 f
echo x > g; chown 5000:6000 g; chmod 4711 g; ln g g2
mknod c c 5 1300; mknod b b 259 70000; chown 7:8 b
mkfifo p; chown 3:4 p; chmod 4640 p; ln p p2
ln -s target l; chown -h 9:10 l
python3 - <<'P' || exit 1
import os, socket, struct
socket.socket(socket.AF_UNIX).bind('s')
with open('cap', 'wb') as f:
    f.write(b'program')
os.setxattr('cap', 'security.capability',
            struct.pack('<IIIII', 0x02000001, 1 << 13, 0, 0, 0))
os.setxattr('g', 'trusted.t', b'1')
os.setxattr('g', 'user.u', b'x' * 200)
os.setxattr('l', 'trusted.link', b'2', follow_symlinks=False)
os.mkdir('d')
os.chown('d', 1, 2)
os.chmod('d', 0o7775)
with open('sparse', 'wb') as f:
    f.seek(5 << 20)
    f.write(b'end')
    f.truncate(100 << 20)
for i in range(300):
    with open('d/%d' % i, 'wb') as f:
        f.write(os.urandom(i * 77))
P
setfacl -m u:44:rwx d g && setfacl -m u:46:r p && setfacl -d -m u:45:r d || exit 1
touch -d '1999-01-02 03:04:05.123456' f d
chown 77:88 .; chmod 1777 .
cd /
new
expect 8 "in use" /dev/vda $B
# A crash instead of an unmount: the last changes are in the journal
sync
touch $A/late
sync
dd if=/dev/vda of=/tmp/crash.img bs=1M iflag=direct status=none
umount $A
expect 8 "not a mounted AdvFS volume" /dev/vda /tmp
expect 0 " 0 differences, 0 things" /dev/vda $B
getfattr -d -m - $B > /tmp/log 2>/dev/null
[ -s /tmp/log ] && fail "something is left: $(cat /tmp/log)"
expect 0 " 0 differences, 0 things" -c /dev/vda $B
expect 8 "belongs to another user" /dev/vda $B
# And it is on the disk
umount $B
mount -t advfs /dev/vdb $B || exit 1
expect 0 " 0 differences, 0 things" -c /dev/vda $B
echo more >> $B/f
expect 4 "/f: 8 bytes in place of 3" -c /dev/vda $B
new
expect 0 " 0 differences, 0 things" /tmp/crash.img $B
[ -e $B/late ] || fail "the last file is missing"
rm /tmp/crash.img

echo "== a run that is interrupted"
new
dd if=/dev/urandom of=/tmp/big bs=1M count=100 status=none
mount -t advfs /dev/vda $A && cp /tmp/big $A/ && umount $A || exit 1
rm /tmp/big
advfs-migrate /dev/vda $B > /tmp/log 2>&1 &
for i in $(seq 200); do
	[ -s $B/big ] && break
	sleep 0.05
done
kill -9 $!
wait $! 2>/dev/null
expect 8 "an earlier run was interrupted" /dev/vda $B
expect 8 "an earlier run was interrupted" -c /dev/vda $B
# Nor is it a good source
umount $B
expect 8 "a copy itself, and it was interrupted" /dev/vdb $B
new
expect 0 " 0 differences, 0 things" /dev/vda $B
umount $B

if ls /images/*.list > /dev/null 2>&1; then
	echo "== volumes in the layout of Tru64"
	cat > /tmp/list.py <<'P'
import hashlib, os, stat, sys
top = sys.argv[1].encode()
KIND = {stat.S_IFREG: 'f', stat.S_IFDIR: 'd', stat.S_IFLNK: 'l',
        stat.S_IFIFO: 'p', stat.S_IFSOCK: 's'}
def line(path):
    st = os.lstat(path)
    kind = KIND.get(stat.S_IFMT(st.st_mode), '?')
    size, extra, md5 = str(st.st_size), '', ''
    if kind == 'f':
        h = hashlib.md5()
        with open(path, 'rb') as f:
            while b := f.read(1 << 17):
                h.update(b)
        md5 = h.hexdigest()
    elif kind == 'l':
        extra = os.fsdecode(os.readlink(path))
    # These differ from one file system to another
    if kind == 'd':
        size = ''
    mode = stat.S_IMODE(st.st_mode)
    return '|'.join((os.fsdecode(path[len(top):]) or '/', kind, '%04o' % mode,
                     str(st.st_uid), str(st.st_gid), size, str(st.st_nlink),
                     '%d.%09d' % divmod(st.st_mtime_ns, 10**9), extra, md5))
out = [line(top)]
for d, dirs, files in os.walk(top):
    out += [line(os.path.join(d, name)) for name in dirs + files]
sys.stdout.buffer.write(''.join(l + '\n' for l in out).encode(
    errors='surrogateescape'))
P
	for list in /images/*.list; do
		case=$(basename "$list" .list)
		case $case in
		*.norecovery) set=${case#*.} set=${set%.norecovery} ;;
		*dirtylog.*) continue ;;	# needs a replay of the log
		*) set=${case#*.} ;;
		esac
		case=${case%%.*}
		vols=("/images/$case.img")
		[ -e "${vols[0]}" ] ||
			vols=(-V "/images/$case.2.img" "/images/$case.1.img")
		n=$((n + 1))
		new
		advfs-migrate -i -f "$set" "${vols[@]}" $B > /tmp/log 2>&1
		rc=$?
		# What the tool says is lost, and nothing else
		lost=$(grep -c "special file left out\|extended attributes\|has a size but no blocks" \
			/tmp/log)
		if [ $rc != 0 ] && { [ $rc != 4 ] || [ "$lost" = 0 ]; } &&
		    ! grep -q "log" /tmp/log; then
			fail "$case $set: exit status $rc"
			tail -n 8 /tmp/log | cut -c1-200
		fi
		python3 /tmp/list.py $B | LC_ALL=C sort > /tmp/is
		# Devices have no meaning here, and our times are microseconds
		LC_ALL=C sort "$list" | awk -F'|' -v OFS='|' '$2 != "c" && $2 != "b" {
			if ($2 == "d") $6 = ""
			$8 = substr($8, 1, length($8) - 3) "000"
			print }' > /tmp/should
		if ! diff /tmp/should /tmp/is > /tmp/diff; then
			fail "$case $set: $(grep -c '^[<>]' /tmp/diff) lines differ"
			head -n 8 /tmp/diff | cut -c1-200
		fi
	done
	echo "$n filesets"
fi
umount $B 2>/dev/null
fsck_advfs -n /dev/vdb > /tmp/log 2>&1 || { fail "fsck"; tail -n 5 /tmp/log; }
echo "$bad failures"
[ $bad = 0 ]
