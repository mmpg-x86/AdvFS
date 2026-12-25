#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# qemu-smoke.sh -- QEMU smoke test for advfs.ko, no root needed.
#
# Boots a debug kernel (GCC or LLVM build) in QEMU, with KVM if there is
# /dev/kvm, with a minimal busybox initramfs and two virtual disks, then runs
# insmod, mount, RW/mkdir/symlink/unlink, remount, advfsdb verify, rmmod, and
# KASAN/UBSAN/LOCKDEP/kmemleak/Oops checks.
#
# Usage:
#   scripts/qemu-smoke.sh <bzImage> <advfs.ko> [timeout_sec]
#
# The logs stay in $ADVFS_LOG_DIR, by default a new directory in results/:
# console.log, with source lines in console.log.decoded if the test
# failed, and run.txt, which says what was tested.
set -euo pipefail

if [ $# -lt 2 ]; then
	echo "usage: $0 <bzImage> <advfs.ko> [timeout_sec]" >&2
	exit 2
fi

ROOT=$(git rev-parse --show-toplevel)
BZIMAGE=$(realpath "$1")
KO_PATH=$(realpath "$2")
TIMEOUT=${3:-180}

[ -f "$BZIMAGE" ] || { echo "qemu-smoke: missing kernel: $BZIMAGE" >&2; exit 2; }
[ -f "$KO_PATH" ] || { echo "qemu-smoke: missing module: $KO_PATH" >&2; exit 2; }
command -v qemu-system-x86_64 >/dev/null || { echo "qemu-smoke: qemu-system-x86_64 not found" >&2; exit 2; }
command -v busybox >/dev/null || { echo "qemu-smoke: busybox not found" >&2; exit 2; }

BUILD=${BZIMAGE%/arch/x86/boot/bzImage}
# shellcheck source=scripts/qemu-lib.sh
. "$ROOT/scripts/qemu-lib.sh"
qemu_kvm_group "$0" "$@"
qemu_accel
qemu_check_config "$BUILD"

DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
LOGS=${ADVFS_LOG_DIR:-$DATA_DIR/results/smoke/$(date +%Y%m%d-%H%M%S)-$(basename "$BUILD")}
mkdir -p "$LOGS"
mkdir -p "$DATA_DIR/qemu"
WORK=$(mktemp -d "$DATA_DIR/qemu/smoke.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# Build the tools from the current sources in a copy of the tree. Tools left
# in the tree may be from another revision, and a module build leaves kernel
# objects in lib/ that the tools cannot be linked with.
mkdir "$WORK/src"
(cd "$ROOT" && git ls-files -z --cached --others --exclude-standard include lib tools |
	tar --null -T - -c) | tar -x -C "$WORK/src"
for t in mkfs advfsdb fsck; do
	make -C "$WORK/src/tools/$t" >"$WORK/make.log" 2>&1 ||
		{ echo "qemu-smoke: building $t failed" >&2; cat "$WORK/make.log" >&2; exit 2; }
done
MKFS="$WORK/src/tools/mkfs/mkfs_advfs"
ADVFSDB="$WORK/src/tools/advfsdb/advfsdb"
FSCK="$WORK/src/tools/fsck/fsck_advfs"

# Build a static-friendly minimal initramfs (copy shared libs for mkfs/advfsdb)
INITRD_DIR="$WORK/initrd"
mkdir -p "$INITRD_DIR"/{bin,sbin,dev,proc,sys,mnt/test,mnt/vdb,tmp,lib,lib64}
cp "$(command -v busybox)" "$INITRD_DIR/bin/busybox"
for cmd in sh mount umount mkdir rm ls cat dd sync echo grep head tail dmesg insmod rmmod lsmod poweroff touch ln mv stat df sleep tr printf sed wc rmdir md5sum cmp truncate fallocate sort chmod readlink mknod; do
	ln -sf busybox "$INITRD_DIR/bin/$cmd"
done
cp "$KO_PATH" "$INITRD_DIR/advfs.ko"
cp "$MKFS" "$INITRD_DIR/bin/mkfs_advfs"
cp "$ADVFSDB" "$INITRD_DIR/bin/advfsdb"
cp "$FSCK" "$INITRD_DIR/bin/fsck_advfs"

# mmapw FILE OFFSET TEXT: write TEXT through a shared mapping
cat > "$WORK/mmapw.c" <<'CEOF'
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
int main(int argc, char **argv)
{
	size_t off = argc == 4 ? strtoul(argv[2], NULL, 0) : 0;
	int fd = argc == 4 ? open(argv[1], O_RDWR) : -1;
	char *p;

	if (fd < 0)
		return 1;
	p = mmap(NULL, off + strlen(argv[3]), PROT_READ | PROT_WRITE,
	    MAP_SHARED, fd, 0);
	if (p == MAP_FAILED)
		return 1;
	memcpy(p + off, argv[3], strlen(argv[3]));
	return 0;
}
CEOF
"${CC:-cc}" -O1 -static -o "$INITRD_DIR/bin/mmapw" "$WORK/mmapw.c" ||
	{ echo "qemu-smoke: building mmapw failed" >&2; exit 2; }

copy_libs() {
	local bin=$1 lib
	for lib in $(ldd "$bin" 2>/dev/null | awk '/=> \// {print $3} /^\t\// {print $1}'); do
		[ -f "$lib" ] || continue
		mkdir -p "$INITRD_DIR/$(dirname "$lib")"
		cp -L "$lib" "$INITRD_DIR/$lib"
	done
}
copy_libs "$MKFS"
copy_libs "$ADVFSDB"
copy_libs "$FSCK"

cat > "$INITRD_DIR/init" <<'INITEOF'
#!/bin/sh
set -u
export PATH=/bin:/sbin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev

fail() {
	echo "ADVFS_SMOKE_FAIL: $*"
	echo "--- DMESG TAIL ---"
	dmesg | tail -n 80
	poweroff -f
	exit 1
}

echo "=== AdvFS QEMU Smoke Gate ==="
uname -a

mount -t debugfs debugfs /sys/kernel/debug
dmesg | grep -q "KernelAddressSanitizer initialized" && echo "ADVFS_CHECKS: KASAN on"
grep -q "debug_locks: *1" /proc/lockdep_stats && echo "ADVFS_CHECKS: lockdep on"
[ -f /sys/kernel/debug/kmemleak ] && echo "ADVFS_CHECKS: kmemleak on"

[ -b /dev/vda ] || fail "/dev/vda missing"
[ -b /dev/vdb ] || fail "/dev/vdb missing"

# Clear boot banner messages (e.g. "RCU lockdep checking is enabled")
# so step [7/7] scans only kernel messages emitted during the AdvFS test.
dmesg -c >/dev/null 2>&1 || true

# Memory that nothing points to any more. Looked at before the module is gone,
# as the stack traces have no names for its functions afterwards. What the boot
# left is cleared first, so that everything reported counts.
leaks() {
	[ -f /sys/kernel/debug/kmemleak ] || return 0
	# Objects are only reported once they are some seconds old
	sleep 6; echo scan > /sys/kernel/debug/kmemleak; sleep 6; echo scan > /sys/kernel/debug/kmemleak
	cat /sys/kernel/debug/kmemleak > /tmp/leaks
	[ -s /tmp/leaks ] || return 0
	cat /tmp/leaks
	return 1
}
[ ! -f /sys/kernel/debug/kmemleak ] || { echo scan > /sys/kernel/debug/kmemleak; echo clear > /sys/kernel/debug/kmemleak; }

echo "[1/7] insmod advfs.ko"
insmod /advfs.ko || fail "insmod failed"
lsmod | grep -q advfs || fail "advfs not in lsmod"

echo "[2/7] mkfs_advfs on /dev/vda (64M)"
# Newer versions ask before they overwrite a filesystem
FORCE=
mkfs_advfs 2>&1 | grep -q -e "-F" && FORCE=-F
# A size larger than the 64M device must be refused before anything is written
for pg in 0 16; do echo "keep-me" | dd of=/dev/vda bs=8192 seek=$pg conv=notrunc 2>/dev/null; done
mkfs_advfs $FORCE -s 128m -d smokedom -f default /dev/vda && fail "mkfs accepted a size larger than the device"
for pg in 0 16; do [ "$(dd if=/dev/vda bs=8192 skip=$pg count=1 2>/dev/null | head -c 7)" = "keep-me" ] || fail "refused mkfs still wrote page $pg"; done
# Stale signature of another filesystem (ext4 magic at byte 1080)
printf '\123\357' | dd of=/dev/vda bs=1 seek=1080 conv=notrunc 2>/dev/null
mkfs_advfs $FORCE -s 64m -d smokedom -f default /dev/vda || fail "mkfs failed"
advfsdb /dev/vda verify || fail "advfsdb verify pre-mount failed"

[ -z "$(dd if=/dev/vda bs=1 skip=1080 count=2 2>/dev/null | tr -d '\000')" ] || fail "mkfs left an old filesystem signature"

echo "[3/7] mount -t advfs /dev/vda /mnt/test"
mount -t advfs /dev/vda /mnt/test || fail "mount failed"

echo "[4/7] file/dir/symlink/write/fsync ops"
bmt=$(dmesg | sed -n 's/.*(vda): tag directory: .* BMT: [0-9]* pages from block \([0-9]*\).*/\1/p' | head -n 1)
echo "hello-advfs-7.1" > /mnt/test/hello.txt || fail "create/write failed"
mkdir /mnt/test/sub || fail "mkdir failed"
[ -d /mnt/test/sub ] || fail "sub is not a directory"
echo "in-sub" > /mnt/test/sub/file.txt || fail "create in a new directory failed"
mkdir /mnt/test/sub/deep /mnt/test/sub/deep/er || fail "nested mkdir failed"
echo "in-deeper" > /mnt/test/sub/deep/er/file.txt || fail "create in a nested directory failed"
[ "$(ls /mnt/test/sub | tr '\n' ' ')" = "deep file.txt " ] || fail "wrong listing of a new directory"
[ "$(stat -c %h /mnt/test/sub)" = 3 ] || fail "wrong link count on a directory with one subdirectory"
rmdir /mnt/test/sub 2>/dev/null && fail "rmdir removed a directory with files in it"
mkdir /mnt/test/gone && rmdir /mnt/test/gone || fail "rmdir of an empty directory failed"
[ ! -e /mnt/test/gone ] || fail "directory still there after rmdir"
mkdir /mnt/test/moved && mv /mnt/test/moved /mnt/test/sub/ || fail "move of a directory failed"
echo "in-moved" > /mnt/test/sub/moved/file.txt || fail "create in a moved directory failed"
[ "$(stat -c %h /mnt/test/sub)" = 4 ] || fail "wrong link count after moving a directory in"
# Removed directories must give their space back; step 6 checks the tags
free=$(stat -f -c %f /mnt/test)
n=0; while [ $n -lt 5 ]; do mkdir /mnt/test/loop && rmdir /mnt/test/loop || fail "mkdir/rmdir failed in round $n"; n=$((n + 1)); done
[ "$(stat -f -c %f /mnt/test)" = "$free" ] || fail "removed directories leaked space"
echo "temp-data" > /mnt/test/temp.txt || fail "temp write failed"
ln -s hello.txt /mnt/test/sym.txt || fail "symlink failed"
dd if=/dev/zero of=/mnt/test/big.bin bs=4096 count=256 conv=fsync 2>/dev/null || fail "1MB write or fsync failed"
sync
rm /mnt/test/temp.txt || fail "unlink failed"
sync
# Two files that grow in turns get one extent per page: 81 map entries each,
# which is the primary mcell and three more. Every page has its own content.
fragfree=$(stat -f -c %f /mnt/test)
n=0; while [ $n -lt 80 ]; do
	printf '%08191d\n' $n >> /mnt/test/frag.a && printf '%08191d\n' $((n + 1000)) >> /mnt/test/frag.b || fail "append $n failed"
	n=$((n + 1))
done
fragsum="$(md5sum < /mnt/test/frag.a) $(md5sum < /mnt/test/frag.b)"
mkfs_advfs $FORCE -s 64m -d smokedom -f default /dev/vda && fail "mkfs overwrote a mounted device"

# Copying the live device gives vdb the state a crash would leave: a journal
# with committed records and no clean marker. After a reformat, the first
# mount must not replay it.
cat /dev/vda > /dev/vdb || fail "device copy failed"
mkfs_advfs $FORCE -s 64m -d smokedom -f default /dev/vdb || fail "reformat failed"
dmesg -c >/tmp/dmesg.before
mount -t advfs /dev/vdb /mnt/vdb || fail "mount after reformat failed"
dmesg | grep -q "(vdb): log: [0-9]* pages" || fail "journal not set up on the reformatted volume"
dmesg | grep "transactions found" && fail "reformatted volume replayed the old journal"
log=$(dmesg | sed -n 's/.*log allocated \([0-9]*\) pages at block \([0-9]*\).*/\1 \2/p')
umount /mnt/vdb || fail "umount after reformat failed"
# Page 0 holds the clean marker; no old journal page may be left after it
[ -n "$log" ] || fail "journal was not allocated"
left=$(dd if=/dev/vdb bs=8192 skip=$((${log#* } + 1)) count=$((${log% *} - 1)) 2>/dev/null | tr -d '\000' | wc -c)
[ "$left" = 0 ] || fail "$left stale bytes left in the new journal"

# A volume smaller than its device must not use space past its own end
tr '\000' 'Z' </dev/zero | dd of=/dev/vdb bs=8192 count=8192 iflag=fullblock 2>/dev/null
mkfs_advfs $FORCE -s 8m -d smokedom -f default /dev/vdb || fail "small format failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount of small volume failed"
dd if=/dev/zero of=/mnt/vdb/fill bs=4096 count=4096 2>/dev/null && fail "16M fit on an 8M volume"
sync
umount /mnt/vdb || fail "umount of small volume failed"
[ "$(dd if=/dev/vdb bs=8192 skip=1024 count=7040 2>/dev/null | tr -d 'Z' | wc -c)" = 0 ] || fail "wrote past the end of the volume"
# But signatures of other file systems and of RAID in the last 1 MiB are cleared
[ "$(dd if=/dev/vdb bs=8192 skip=8064 2>/dev/null | tr -d '\000' | wc -c)" = 0 ] || fail "the end of the device was not cleared"

# More files than the BMT and the tag directory have room for at first
mkfs_advfs $FORCE -s 64m -d smokedom -f default /dev/vdb || fail "format for many files failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount for many files failed"
n=0; while [ $n -lt 1500 ]; do echo $n > /mnt/vdb/f$n || fail "file $n of 1500 failed"; n=$((n + 1)); done
umount /mnt/vdb && mount -t advfs /dev/vdb /mnt/vdb || fail "remount with 1500 files failed"
[ "$(ls /mnt/vdb | wc -l)" = 1500 ] || fail "files lost after the BMT grew"
n=0; while [ $n -lt 1500 ]; do [ "$(cat /mnt/vdb/f$n)" = $n ] || fail "wrong content in file $n"; n=$((n + 7)); done
used=$(($(stat -f -c '%c - %d' /mnt/vdb)))
rm /mnt/vdb/f* || fail "removing 1500 files failed"
[ $((used - ($(stat -f -c '%c - %d' /mnt/vdb)))) = 1500 ] || fail "statfs counts files wrong"
umount /mnt/vdb || fail "umount after many files failed"

echo "[5/7] umount + remount + verify persistence"
umount /mnt/test || fail "umount 1 failed"
mount -t advfs /dev/vda /mnt/test || fail "remount failed"
[ "$(cat /mnt/test/hello.txt)" = "hello-advfs-7.1" ] || fail "hello.txt content mismatch"
[ -L /mnt/test/sym.txt ] || fail "symlink lost after remount"
[ "$(cat /mnt/test/sub/file.txt)" = "in-sub" ] || fail "file in a directory lost after remount"
[ "$(cat /mnt/test/sub/deep/er/file.txt)" = "in-deeper" ] || fail "file in a nested directory lost after remount"
[ "$(cat /mnt/test/sub/moved/file.txt)" = "in-moved" ] || fail "file in a moved directory lost after remount"
[ "$(ls /mnt/test/sub | tr '\n' ' ')" = "deep file.txt moved " ] || fail "wrong directory listing after remount"
[ "$(stat -c %h /mnt/test/sub)" = 4 ] || fail "wrong directory link count after remount"
[ "$(stat -c %s /mnt/test/big.bin)" = "1048576" ] || fail "big.bin size mismatch"
[ "$(stat -c %s /mnt/test/frag.a)" = 655360 ] || fail "fragmented file has the wrong size after remount"
[ "$(md5sum < /mnt/test/frag.a) $(md5sum < /mnt/test/frag.b)" = "$fragsum" ] || fail "fragmented file content changed after remount"
rm /mnt/test/frag.a /mnt/test/frag.b || fail "unlink of a fragmented file failed"
[ "$(stat -f -c %f /mnt/test)" = "$fragfree" ] || fail "removed fragmented files leaked space"
umount /mnt/test || fail "umount 2 failed"

echo "[6/7] advfsdb verify post-RW + rmmod"
advfsdb /dev/vda verify || fail "advfsdb verify post-RW failed"
fsck_advfs /dev/vda || fail "fsck_advfs found errors"
# 2 reserved tags and the 10 files, directories and symlinks left on the volume
advfsdb /dev/vda verify | grep -q "numAllocTMaps=12$" || fail "removed files still count as allocated tags"
# The 12 primary mcells are all that is left in use on the first BMT page
advfsdb /dev/vda block "$bmt" as bmt | grep -q "freeMcellCnt  *16$" || fail "removed files leaked mcells"

# Several writers at once, each in its own directory. Their transactions
# change the same tag directory and BMT pages, and none may undo another's.
mkfs_advfs $FORCE -s 16m -d smokedom -f default /dev/vdb || fail "format for the parallel test failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount for the parallel test failed"
par() {
	d=/mnt/vdb/par$1
	mkdir $d || return 1
	i=0; while [ $i -lt 24 ]; do
		echo "par$1-$i" > $d/f$i || return 1
		[ $((i % 3)) != 0 ] || rm $d/f$i || return 1
		[ $((i % 6)) != 1 ] || printf '%08191d\n' $(($1 * 100 + i)) >> $d/big || return 1
		i=$((i + 1))
	done
}
parpids=""
for w in 1 2 3 4; do par $w & parpids="$parpids $!"; done
for pid in $parpids; do wait $pid || fail "a parallel writer failed"; done
umount /mnt/vdb || fail "umount after the parallel test failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount after the parallel test failed"
for w in 1 2 3 4; do
	d=/mnt/vdb/par$w
	[ "$(ls $d | wc -l)" = 17 ] || fail "parallel test: $d has $(ls $d | wc -l) names, not 17"
	i=0; while [ $i -lt 24 ]; do
		if [ $((i % 3)) = 0 ]; then
			[ ! -e $d/f$i ] || fail "parallel test: removed $d/f$i is back"
		else
			[ "$(cat $d/f$i)" = "par$w-$i" ] || fail "parallel test: wrong content in $d/f$i"
		fi
		i=$((i + 1))
	done
	want=$(for i in 1 7 13 19; do printf '%08191d\n' $((w * 100 + i)); done | md5sum)
	[ "$(md5sum < $d/big)" = "$want" ] || fail "parallel test: wrong content in $d/big"
done
umount /mnt/vdb || fail "second umount after the parallel test failed"
fsck_advfs /dev/vdb || fail "fsck_advfs found errors after the parallel test"

# Files with holes. Each step is done to a file on the volume and to one in
# memory, and both must read the same. Every block of the volume starts out
# full of Zs, so blocks that were not cleared show, and the neighbour has the
# blocks that follow, so a run that is too long hits it.
tr '\000' 'Z' </dev/zero | dd of=/dev/vdb bs=8192 count=4096 iflag=fullblock 2>/dev/null
mkfs_advfs $FORCE -s 32m -d smokedom -f default /dev/vdb || fail "format for the sparse test failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount for the sparse test failed"
mkdir /tmp/ref
page() { printf '%08191d\n' $1; }
both() { # name, command with FILE for the name
	for f in /tmp/ref/$1 /mnt/vdb/$1; do
		eval "$(echo "$2" | sed "s,FILE,$f,g")" 2>/dev/null || fail "sparse test: $2 failed on $f"
	done
}
same() {
	for f in /tmp/ref/*; do cmp $f /mnt/vdb/${f##*/} || fail "sparse test: ${f##*/} is wrong $1"; done
}
echo keep > /mnt/vdb/keep; sync
sparsefree=$(stat -f -c %f /mnt/vdb)
both s1 'page 1 > FILE'
both near 'for i in 2 3 4 5 6 7 8 9; do page $i; done > FILE'
sync
both s1 'page 11 | dd of=FILE bs=8192 seek=6 conv=notrunc'
both s1 'page 12 | dd of=FILE bs=8192 seek=3 conv=notrunc'
both s1 'printf x | dd of=FILE bs=1 seek=17000 conv=notrunc'
both s1 'printf y | dd of=FILE bs=1 seek=70100 conv=notrunc'
same "before sync"
sync
both s2 'page 21 | dd of=FILE bs=8192 seek=5 conv=notrunc'
# Holes that fill up between extents that are on disk already, so that the
# chain of extent mcells changes in the middle and then gets shorter
both s3 'i=1; while [ $i -lt 160 ]; do page $i | dd of=FILE bs=8192 seek=$i conv=notrunc; i=$((i + 2)); done'
sync
both s3 'for i in 80 6 2 40 100 0; do page $i | dd of=FILE bs=8192 seek=$i conv=notrunc; done'
sync
both s3 'i=120; while [ $i -lt 160 ]; do page $i | dd of=FILE bs=8192 seek=$i conv=notrunc; i=$((i + 2)); done'
# What is behind the end of a file must not come back when it grows
both t1 'for i in 1 2 3; do page $i; done > FILE'
sync
both t1 'truncate -s 5000 FILE && truncate -s 20000 FILE'
both t2 'for i in 1 2 3; do page $i; done > FILE'
sync
both t2 'truncate -s 100 FILE && printf z | dd of=FILE bs=1 seek=15000 conv=notrunc'
both t3 'printf short > FILE && truncate -s 100000 FILE'
both f1 'printf short > FILE && fallocate -l 50000 FILE'
# A shorter file gives its blocks back, also across extents and holes
sync
pages_free() { echo $(($(stat -f -c '%f * %s' /mnt/vdb) / 8192)); }
before=$(pages_free)
both t4 'for i in 1 2 3 4 5 6 7 8; do page $i; done > FILE'
both t4 'page 9 | dd of=FILE bs=8192 seek=20 conv=notrunc'
sync
[ "$(pages_free)" = $((before - 9)) ] || fail "sparse test: 9 pages did not take 9 blocks"
both t4 'truncate -s 130000 FILE'
[ "$(pages_free)" = $((before - 8)) ] || fail "truncate did not free the last extent"
both t4 'truncate -s 20000 FILE'
[ "$(pages_free)" = $((before - 3)) ] || fail "truncate did not free part of an extent"
both t4 'truncate -s 0 FILE'
[ "$(pages_free)" = "$before" ] || fail "truncate to 0 did not free everything"
both t4 'page 7 | dd of=FILE bs=8192 seek=2 conv=notrunc'
# Writes through a mapping, into holes too
both m1 'truncate -s 100000 FILE && mmapw FILE 0 start && mmapw FILE 45000 middle && mmapw FILE 99990 end'
same "before remount"
umount /mnt/vdb || fail "umount after the sparse test failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount after the sparse test failed"
same "after remount"
both s3 'page 33 | dd of=FILE bs=8192 seek=50 conv=notrunc'
both m1 'mmapw FILE 20000 again'
umount /mnt/vdb && fsck_advfs /dev/vdb || fail "fsck_advfs found errors after the sparse test"
mount -t advfs /dev/vdb /mnt/vdb || fail "second mount after the sparse test failed"
same "after the second remount"
[ "$(cat /mnt/vdb/keep)" = keep ] || fail "sparse test damaged another file"
for f in /tmp/ref/*; do rm /mnt/vdb/${f##*/} || fail "sparse test: unlink failed"; done
[ "$(stat -f -c %f /mnt/vdb)" = "$sparsefree" ] || fail "removed sparse files leaked space"
umount /mnt/vdb || fail "last umount after the sparse test failed"
fsck_advfs /dev/vdb || fail "fsck_advfs found errors after sparse files were removed"

# Every change of an inode or of the names in a directory shows in its times
mkfs_advfs $FORCE -s 16m -d smokedom -f default /dev/vdb || fail "format for the time test failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount for the time test failed"
mkdir /mnt/vdb/d1 /mnt/vdb/d2; echo 12345 > /mnt/vdb/f; echo x > /mnt/vdb/g
changed() { # command, then format (%Z ctime, %Y mtime) and file, for each time
	cmdline=$1; shift
	old=; for a in "$@"; do old="$old $(stat -c $a)"; done
	sleep 1.1
	(cd /mnt/vdb && eval "$cmdline") || fail "time test: $cmdline failed"
	for a in "$@"; do
		set -- $old; was=$1; shift; old="$*"
		[ "$(stat -c $a)" -gt "$was" ] || fail "time test: $cmdline did not change $a"
	done
}
cd /mnt/vdb
changed ': > d1/n' '%Z d1' '%Y d1'
changed 'ln f d1/l' '%Z d1' '%Y d1' '%Z f'
changed 'mv d1/l d2/l' '%Z d1' '%Y d1' '%Z d2' '%Y d2' '%Z f'
changed 'mv g d2/l' '%Z d2' '%Z f'
changed 'rm d2/l' '%Z d2' '%Y d2'
changed 'ln -s x d1/s' '%Z d1' '%Y d1'
changed 'mkdir d1/m' '%Z d1' '%Y d1'
changed 'rmdir d1/m' '%Z d1' '%Y d1'
changed 'truncate -s 3 f' '%Z f' '%Y f'
changed 'truncate -s 9 f' '%Z f' '%Y f'
changed 'chmod 600 f' '%Z f'
cd /
umount /mnt/vdb || fail "umount after the time test failed"
fsck_advfs /dev/vdb || fail "fsck_advfs found errors after the time test"

# Directories of more than one page. The names are links to one file, and the
# file next to them grows in between, so the pages are not in one extent.
mkfs_advfs $FORCE -s 16m -d smokedom -f default /dev/vdb || fail "format for the directory test failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount for the directory test failed"
names() { # from, to: that many names of about 40 bytes
	n=$1; while [ $n -lt $2 ]; do echo "name-$n-0123456789012345678901234567"; n=$((n + 1)); done
}
links() { # directory, from, to
	for l in $(names $2 $3); do ln /mnt/vdb/one $1/$l || fail "directory test: link $l failed"; done
}
listed() { # directory, from, to, when
	names $2 $3 | sort > /tmp/want; ls $1 | grep '^name-' | sort > /tmp/got
	cmp /tmp/want /tmp/got || fail "directory test: wrong names $4"
}
echo one > /mnt/vdb/one
links /mnt/vdb 0 200
dirfree=$(stat -f -c %f /mnt/vdb)
mkdir /mnt/vdb/many || fail "directory test: mkdir failed"
n=0; while [ $n -lt 400 ]; do
	links /mnt/vdb/many $n $((n + 50))
	page $n >> /mnt/vdb/gap && sync || fail "directory test: append failed"
	n=$((n + 50))
done
[ "$(stat -c %s /mnt/vdb/many)" -ge 24576 ] || fail "directory test: the directory did not grow"
listed /mnt/vdb/many 0 400 "before the crash"
# Names in a new page that only the journal and the copy have
links /mnt/vdb/many 400 460
sync /mnt/vdb/many || fail "directory test: fsync failed"
dd if=/dev/vdb of=/dev/vda bs=8192 count=2048 2>/dev/null || fail "directory test: crash copy failed"
mount -t advfs /dev/vda /mnt/test || fail "directory test: mount of the crash copy failed"
dmesg | grep -q "recovery redo agent" && fail "directory test: replay failed"
listed /mnt/test 0 200 "in the root after replay"
listed /mnt/test/many 0 460 "after replay"
for l in $(names 440 460); do [ "$(cat /mnt/test/many/$l)" = one ] || fail "directory test: $l is unreadable after replay"; done
umount /mnt/test || fail "directory test: umount after replay failed"
fsck_advfs /dev/vda || fail "fsck_advfs found errors in the directory test after replay"
# Longer names go where shorter ones were
size=$(stat -c %s /mnt/vdb/many)
for l in $(names 100 460); do rm /mnt/vdb/many/$l || fail "directory test: unlink failed"; done
long=$(printf '%0240d' 0)
n=0; while [ $n -lt 40 ]; do ln /mnt/vdb/one /mnt/vdb/many/$long$n || fail "directory test: long link failed"; n=$((n + 1)); done
[ "$(stat -c %s /mnt/vdb/many)" = "$size" ] || fail "directory test: free space in the directory was not used"
umount /mnt/vdb || fail "directory test: umount failed"
fsck_advfs /dev/vdb || fail "fsck_advfs found errors in the directory test"
mount -t advfs /dev/vdb /mnt/vdb || fail "directory test: second mount failed"
listed /mnt/vdb/many 0 100 "after remount"
[ "$(ls /mnt/vdb/many | wc -l)" = 140 ] || fail "directory test: long names are missing"
rmdir /mnt/vdb/many 2>/dev/null && fail "directory test: rmdir of a full directory"
rm -r /mnt/vdb/many && rm /mnt/vdb/gap || fail "directory test: rm failed"
[ "$(stat -f -c %f /mnt/vdb)" = "$dirfree" ] || fail "directory test: a removed directory leaked space"
umount /mnt/vdb || fail "directory test: last umount failed"
fsck_advfs /dev/vdb || fail "fsck_advfs found errors after the directory test"

# A copy of a mounted device is what a crash leaves behind: no clean marker,
# and the last transactions are both in the journal and in the copied pages.
# Replay must keep every file readable, and a name that took over the slot,
# tag and mcell of a removed file must not damage its neighbours.
mkfs_advfs $FORCE -s 16m -d smokedom -f default /dev/vdb || fail "format for the crash test failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount for the crash test failed"
mkdir /mnt/vdb/d || fail "crash test mkdir failed"
for f in p1 p2 p3 d/p4; do echo "data-$f" > /mnt/vdb/$f || fail "crash test create failed"; done
n=0; while [ $n -lt 4 ]; do
	printf '%08191d\n' $n >> /mnt/vdb/frag.a && printf '%08191d\n' $((n + 1000)) >> /mnt/vdb/frag.b || fail "crash test append failed"
	n=$((n + 1))
done
chown 7:8 /mnt/vdb/p3 || fail "crash test chown failed"
crashsum=$(md5sum < /mnt/vdb/frag.a)
sync
rm /mnt/vdb/p2 && echo "data-p5" > /mnt/vdb/p5 && sync || fail "crash test slot reuse failed"
# The fsync of the directory writes the journal, but nothing writes these inodes
# back before the copy is made
ln /mnt/vdb/p1 /mnt/vdb/d/l1 && ln /mnt/vdb/p1 /mnt/vdb/d/l2 && ln /mnt/vdb/p1 /mnt/vdb/d/l3 &&
	rm /mnt/vdb/d/l2 && mkdir -p /mnt/vdb/d/sub/a /mnt/vdb/d/sub/b && rmdir /mnt/vdb/d/sub/a &&
	mv /mnt/vdb/d/sub/b /mnt/vdb/d/b && ln -s some/target /mnt/vdb/d/s1 &&
	: > /mnt/vdb/d/new && : > /mnt/vdb/d/old && ln /mnt/vdb/d/old /mnt/vdb/d/old2 &&
	mv /mnt/vdb/d/new /mnt/vdb/d/old && mkdir /mnt/vdb/d/b/dev && mknod /mnt/vdb/d/b/dev/c c 250 300 &&
	mknod /mnt/vdb/d/b/dev/p p && sync /mnt/vdb/d || fail "crash test links failed"
dd if=/dev/vdb of=/dev/vda bs=8192 count=2048 2>/dev/null || fail "crash copy failed"
# A read-only mount has to replay the log as well, and may become writable
mount -t advfs -o ro /dev/vda /mnt/test || fail "read-only mount of a dirty volume failed"
[ "$(cat /mnt/test/p5)" = data-p5 ] && [ "$(stat -c %h /mnt/test/p1)" = 3 ] || fail "read-only mount did not replay the log"
echo x 2>/dev/null > /mnt/test/ro && fail "wrote to a read-only mount"
mount -o remount,rw /mnt/test && echo rw > /mnt/test/rw && sync || fail "remount read-write failed"
mount -o remount,ro /mnt/test || fail "remount read-only failed"
umount /mnt/test || fail "umount after remounts failed"
fsck_advfs /dev/vda || fail "fsck_advfs found errors after the remounts"
mount -t advfs /dev/vda /mnt/test && [ "$(cat /mnt/test/rw)" = rw ] && umount /mnt/test || fail "file written after the remount is lost"
dd if=/dev/vdb of=/dev/vda bs=8192 count=2048 2>/dev/null || fail "second crash copy failed"
umount /mnt/vdb || fail "umount of the crash test source failed"
mount -t advfs /dev/vda /mnt/test || fail "mount of the crash copy failed"
dmesg | grep -q "recovery: [1-9][0-9]* transactions found" || fail "crash copy was not replayed"
[ "$(ls /mnt/test | tr '\n' ' ')" = "d frag.a frag.b p1 p3 p5 " ] || fail "wrong names after replay: $(ls /mnt/test | tr '\n' ' ')"
for f in p1 p3 p5 d/p4; do [ "$(cat /mnt/test/$f)" = "data-$f" ] || fail "content of $f lost in replay"; done
[ "$(md5sum < /mnt/test/frag.a)" = "$crashsum" ] || fail "fragmented file content lost in replay"
[ "$(stat -c %u:%g /mnt/test/p3)" = 7:8 ] || fail "owner lost in replay"
links="$(cd /mnt/test/d && stat -c '%n %h %a %F' ../p1 . b l1 l3 old old2 s1 sub | tr '\n' ',')"
[ "$links" = "../p1 3 644 regular file,. 4 755 directory,b 3 755 directory,l1 3 644 regular file,l3 3 644 regular file,old 1 644 regular empty file,old2 1 644 regular empty file,s1 1 777 symbolic link,sub 2 755 directory," ] ||
	fail "wrong links or modes after replay: $links"
[ "$(cd /mnt/test/d/b/dev && stat -c '%F %t:%T' c p | tr '\n' ',')" = "character special file fa:12c,fifo 0:0," ] ||
	fail "device files lost in replay"
[ "$(readlink /mnt/test/d/s1)" = some/target ] || fail "symlink lost in replay"
# Check what recovery wrote before anything changes it, and let --repair loose
# on a volume with fragmented files: it has nothing to fix there.
umount /mnt/test || fail "umount after replay failed"
fsck_advfs /dev/vda || fail "fsck_advfs found errors right after replay"
fsck_advfs --repair /dev/vda | grep -q "nothing to fix" || fail "repair changed a good volume"
mount -t advfs /dev/vda /mnt/test || fail "mount after repair failed"
[ "$(md5sum < /mnt/test/frag.a)" = "$crashsum" ] || fail "repair damaged a fragmented file"
echo "data-p6" > /mnt/test/p6 || fail "create after replay failed"
umount /mnt/test || fail "second umount after replay failed"
mount -t advfs /dev/vda /mnt/test || fail "mount after replay failed"
for f in p1 p3 p5 p6 d/p4; do [ "$(cat /mnt/test/$f)" = "data-$f" ] || fail "content of $f lost after replay and remount"; done
umount /mnt/test || fail "last umount failed"
advfsdb /dev/vda verify || fail "advfsdb verify after replay failed"
fsck_advfs /dev/vda || fail "fsck_advfs found errors after replay"
leaks || fail "kmemleak found leaked memory"
rmmod advfs || fail "rmmod failed"

echo "[7/7] sanitizer dmesg scan"
# Lockdep stops at its first report: a run is only clean if it is still on
if [ -f /proc/lockdep_stats ]; then
	grep -q "debug_locks: *1" /proc/lockdep_stats || fail "lockdep turned itself off"
fi
leaks || fail "kmemleak found memory that was still in use at rmmod"
if { cat /tmp/dmesg.before; dmesg; } | grep -qE "$(cat /bugpat)"; then
	echo "ADVFS_SMOKE_FAIL: kernel sanitizer/bug output detected"
	{ cat /tmp/dmesg.before; dmesg; } | grep -E "$(cat /bugpat)" | head -n 40
	poweroff -f
	exit 1
fi

echo "ADVFS_SMOKE_PASS"
poweroff -f
INITEOF
chmod +x "$INITRD_DIR/init"
printf '%s\n' "$KERNEL_BUG_PAT" > "$INITRD_DIR/bugpat"

(cd "$INITRD_DIR" && find . | cpio -o -H newc --quiet | gzip -1 > "$WORK/initrd.cpio.gz")

# Create 2 small virtual disks (64M each) for smoke testing
truncate -s 64M "$WORK/disk0.img"
truncate -s 64M "$WORK/disk1.img"

LOG="$LOGS/console.log"
{
	echo "commit $(git -C "$ROOT" describe --always --dirty --abbrev=12)"
	echo "kernel $BZIMAGE"
	echo "module $KO_PATH $(sha256sum < "$KO_PATH" | cut -c1-16)"
	echo "accel $QEMU_ACCEL_NAME"
} > "$LOGS/run.txt"
echo "Booting QEMU $QEMU_ACCEL_NAME ($BZIMAGE + $(basename "$KO_PATH"), timeout ${TIMEOUT}s)..."
timeout "$TIMEOUT" qemu-system-x86_64 \
	"${QEMU_ACCEL[@]}" \
	-smp 4 \
	-m 4096 \
	-display none \
	-serial "file:$LOG" \
	-no-reboot \
	-kernel "$BZIMAGE" \
	-initrd "$WORK/initrd.cpio.gz" \
	-append "console=ttyS0 panic=-1 no5lvl nokaslr loglevel=8 printk.time=1 panic_on_oops=1 kmemleak=on" \
	-drive "file=$WORK/disk0.img,format=raw,if=virtio,cache=writeback" \
	-drive "file=$WORK/disk1.img,format=raw,if=virtio,cache=writeback" \
	>"$LOGS/qemu.log" 2>&1 || true

grep -E '===|\[[0-9]/7\]|ADVFS_SMOKE_|ADVFS_CHECKS|Linux version' "$LOG" || tail -n 50 "$LOG"

echo "Logs: $LOGS"
if grep -q "ADVFS_SMOKE_PASS" "$LOG"; then
	echo "PASS: QEMU $QEMU_ACCEL_NAME smoke gate clean ($BZIMAGE)"
	exit 0
fi

qemu_decode "$LOG" "$BUILD" "$KO_PATH"
echo "FAIL: QEMU $QEMU_ACCEL_NAME smoke gate failed ($BZIMAGE)" >&2
tail -n 60 "$LOG" >&2
exit 1
