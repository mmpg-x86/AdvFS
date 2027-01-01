#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Attributes of files that are wrong on disk: a symlink without an end, and a
# directory with a link count that is too low, as the first version of the
# module has left them. And attributes that cannot be read: only that file gives an
# error, and one that never had any gets the defaults. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/damaged-inode.sh
set -u
D=/dev/vda M=/mnt/test
bad=0
fail() { echo "FAIL: $*"; bad=$((bad + 1)); }
umount $M 2>/dev/null

/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
/opt/advfs/mkfs_advfs ${F:-} -s 64m -d damage -f default $D > /dev/null || exit 1

# inode.py <uid> size|nlink <value>: the inodes are found by their owner
#   or mode, or record for the length of the record with its header
# inode.py <text> fill: the block that starts with it gets no zero byte
cat > /tmp/inode.py <<'P'
import struct, sys
key, what = sys.argv[1:3]
with open("/dev/vda", "r+b") as f:
    data = f.read(64 << 20)
    if what == "fill":
        at = data.index(key.encode())
        assert at % 8192 == 0
        f.seek(at)
        f.write(b"x" * 8192)
        sys.exit()
    # advfs_fs_stat_t: mode at 8, uid, gid at 12, size at 24, nlink at 84.
    # Its header is in front of it.
    want, at, n = struct.pack("<II", int(key), int(key)), -1, 0
    while (at := data.find(want, at + 1)) >= 0:
        off = at - 12 + {"record": -4, "mode": 8, "size": 24, "nlink": 84}[what]
        f.seek(off)
        f.write(struct.pack({"size": "<q", "record": "<H"}.get(what, "<I"),
                            int(sys.argv[3])))
        n += 1
    print(what, "changed in", n, "places")
    sys.exit(n == 0)
P

mount -t advfs $D $M || exit 1
ln -s "this-is-the-target-$(seq -s- 40)" $M/long
ln -s "another-target-$(seq -s- 40)" $M/huge
chown -h 1234567:1234567 $M/long
chown -h 1234568:1234568 $M/huge
mkdir -p $M/dir/a $M/dir/b $M/dir/c $M/other
echo kept > $M/dir/file
chown 2345678:2345678 $M/dir
umount $M

python3 /tmp/inode.py this-is-the-target- fill || exit 1
python3 /tmp/inode.py another-target- fill || exit 1
python3 /tmp/inode.py 1234567 size 4000 || exit 1
python3 /tmp/inode.py 1234568 size 8192 || exit 1
python3 /tmp/inode.py 2345678 nlink 2 || exit 1
mount -t advfs $D $M || exit 1

n=$(python3 -c 'import os; print(len(os.readlink("'$M/long'")))')
[ "$n" = 4000 ] || fail "readlink gives $n bytes, not 4000"
python3 -c 'import os; print(len(os.readlink("'$M/huge'")))' 2>/tmp/err &&
	fail "readlink of a symlink of 8 KB"
grep -q "clean" /tmp/err || { fail "other error"; tail -n 1 /tmp/err; }
rm $M/long $M/huge || fail "the symlinks cannot be deleted"

rmdir $M/dir/a || fail "rmdir a"
mv $M/dir/b $M/other/ || fail "mv b"
mv -T $M/other/b $M/dir/c || fail "mv over c"
rmdir $M/dir/c || fail "rmdir c"
[ "$(stat -c %h $M/dir)" -ge 2 ] || fail "dir has $(stat -c %h $M/dir) links"
echo 3 > /proc/sys/vm/drop_caches
[ "$(cat $M/dir/file)" = kept ] || fail "file is gone"
umount $M
mount -t advfs $D $M || exit 1
[ "$(cat $M/dir/file)" = kept ] || fail "file is gone after a mount"

# What cannot be the attributes of a file, and none at all
u=3456780
for i in mode long short none; do
	mkdir $M/$i; echo $i > $M/$i/name; chown $u:$u $M/$i
	u=$((u + 1))
done
umount $M
python3 /tmp/inode.py 3456780 mode 493 || exit 1	# without a type
python3 /tmp/inode.py 3456781 record 500 || exit 1	# more than there is room for
python3 /tmp/inode.py 3456782 record 20 || exit 1
python3 /tmp/inode.py 3456783 record 0 || exit 1
dmesg -C
mount -t advfs $D $M || { fail "no mount with damaged files"; exit 1; }
for i in mode long short; do
	stat $M/$i > /tmp/out 2>&1 && fail "$i: $(cat /tmp/out)"
	grep -q "clean" /tmp/out || fail "$i: other error: $(cat /tmp/out)"
done
[ "$(dmesg | grep -c "damaged BMTR_FS_STAT")" = 3 ] ||
	{ fail "messages"; dmesg | grep advfs; }
[ "$(stat -c "%F %a" $M/none)" = "regular file 444" ] || fail "none: $(stat $M/none)"
[ "$(cat $M/dir/file)" = kept ] || fail "file is gone with damaged ones"
ls $M > /dev/null || fail "ls"
echo new > $M/new && [ "$(cat $M/new)" = new ] || fail "a new file"
umount $M
mount -t advfs -o ro $D $M || { fail "no read-only mount"; exit 1; }
sync $M/none || fail "fsync of a file without attributes, read-only"
umount $M
echo "$bad failures"
[ $bad = 0 ]
