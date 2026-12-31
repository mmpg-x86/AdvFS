#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Mount volumes of Tru64 and compare all files with a listing. For
# scripts/qemu-xfstests.sh, with the directory of the images:
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-images.sh
# CASE.img is a domain of one volume, CASE.1.img and CASE.2.img one of two, and
# so on. The third volume and later ones are loop devices, and images over 2 GB.
# CASE.SET.list has the files of a fileset, one in a line, sorted:
#   path|type|mode|uid|gid|size|nlink|mtime|rdev or link target|md5
# CASE.SET.xattr has the property lists: "path: name=0x<value>"
# CASE.SET.norecovery.list is what is there without a replay of the log, and
# CASE.SET.list what is there with it.
# Files that can be read with O_DIRECT have to have the same contents then.
set -u
M=/mnt/test bad=0 n=0
# With "user." in front these names are too long for Linux
long='^[^:]*: [^=]{251,}='
umount $M 2>/dev/null
ls /images/*.list > /dev/null || exit 77
cat > /tmp/list.py <<'P'
import hashlib, mmap, os, stat, sys
top = sys.argv[1]
def direct(path):
    """The md5 of what is read without the page cache"""
    try:
        fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
    except OSError:
        return None                     # not for this file
    h = hashlib.md5()
    buf = mmap.mmap(-1, 1 << 17)
    at = 0
    while n := os.preadv(fd, [buf], at):
        h.update(buf[:n])
        at += n
        if at % 512:
            break
    os.close(fd)
    return h.hexdigest()
def line(path):
    st = os.lstat(path)
    kind = {stat.S_IFREG: "f", stat.S_IFDIR: "d", stat.S_IFLNK: "l", stat.S_IFCHR: "c",
            stat.S_IFBLK: "b", stat.S_IFIFO: "p", stat.S_IFSOCK: "s"}[stat.S_IFMT(st.st_mode)]
    extra = md5 = ""
    if kind == "f":
        h = hashlib.md5()
        with open(path, "rb") as f:
            while True:
                b = f.read(1 << 17)
                if not b:
                    break
                h.update(b)
        md5 = h.hexdigest()
        if direct(path) not in (None, md5):
            md5 = "something else with O_DIRECT"
    elif kind == "l":
        extra = os.readlink(path)
    elif kind in "cb":
        extra = "%d:%d" % (os.major(st.st_rdev), os.minor(st.st_rdev))
    return "|".join((path[len(top):] or "/", kind, "%04o" % stat.S_IMODE(st.st_mode),
                     str(st.st_uid), str(st.st_gid), str(st.st_size), str(st.st_nlink),
                     "%d.%09d" % (st.st_mtime_ns // 10**9, st.st_mtime_ns % 10**9),
                     extra, md5))
out = [line(top)]
for d, dirs, files in os.walk(top, onerror=lambda e: print("ERROR", e)):
    for name in dirs + files:
        try:
            out.append(line(os.path.join(d, name)))
        except OSError as e:
            out.append("ERROR %s" % e)
sys.stdout.buffer.write("".join(l + "\n" for l in sorted(out)).encode(errors="surrogateescape"))
P
cat > /tmp/xattr.py <<'P'
import os, sys
top = sys.argv[1]
for d, dirs, files in os.walk(top):
    for path in [d] + [os.path.join(d, f) for f in files]:
        for name in os.listxattr(path, follow_symlinks=False):
            print("%s: %s=0x%s" % (path[len(top):] or "/", name.removeprefix("user."),
                                   os.getxattr(path, name, follow_symlinks=False).hex()))
P
put() { # image, device: only the blocks that are not zero, as some are large
	blkdiscard -q -z -f "$2" && dd if="$1" of="$2" bs=64k conv=sparse,notrunc status=none || exit 1
}
for img in /images/*.img; do
	case $img in *.[2-9].img) continue ;; esac
	case=$(basename "$img" .img) opt= dev=/dev/vda
	# All of a very large one would take too long over 9p
	if [ "$(stat -c %s "$img")" -gt $((2 << 30)) ]; then
		dev=$(losetup -r -f --show "$img") || exit 1
	else
		put "$img" $dev
	fi
	if [ -e "/images/${case%.1}.2.img" ]; then
		case=${case%.1} opt=,volumes=/dev/vdb
		put "/images/$case.2.img" /dev/vdb
		for more in /images/"$case".[3-9].img; do
			[ -e "$more" ] || break
			cp --sparse=always "$more" /tmp/
			opt=$opt:$(losetup -f --show "/tmp/${more##*/}") || exit 1
		done
	fi
	for list in /images/"$case".*.list; do
		set=${list#/images/"$case".} set=${set%.list}
		more=$opt
		if [ "${set%.norecovery}" != "$set" ]; then
			set=${set%.norecovery} more=$opt,norecovery
		fi
		n=$((n + 1))
		dmesg -C
		if ! mount -t advfs -o "fileset=$set$more" "$dev" $M 2>/dev/null; then
			echo "FAIL: $case $set: no mount"; dmesg | tail -n 5
			bad=$((bad + 1)); continue
		fi
		python3 /tmp/list.py $M > /tmp/is
		# Reclaim of the pages while the volume is mounted
		echo 3 > /proc/sys/vm/drop_caches
		sort "$list" > /tmp/should; sort /tmp/is > /tmp/is.sorted
		if ! diff /tmp/should /tmp/is.sorted > /tmp/diff; then
			echo "FAIL: $case $set: $(grep -c '^[<>]' /tmp/diff) lines differ"
			head -n "${TRU64_LINES:-8}" /tmp/diff; dmesg | tail -n 5
			bad=$((bad + 1))
		fi
		xattr=${list%.list}.xattr
		if [ -e "$xattr" ]; then
			python3 /tmp/xattr.py $M > /tmp/is
			if ! diff <(grep -Ev "$long" "$xattr" | LC_ALL=C sort) <(LC_ALL=C sort /tmp/is) > /tmp/diff; then
				echo "FAIL: $case $set: $(grep -c '^[<>]' /tmp/diff) properties differ"
				head -n "${TRU64_LINES:-8}" /tmp/diff | cut -c1-300
				dmesg | tail -n 5
				bad=$((bad + 1))
			fi
		fi
		umount $M || exit 1
	done
	losetup -D
	rm -f /tmp/*.img
done
echo "$n filesets, $bad failures"
[ $bad = 0 ]
