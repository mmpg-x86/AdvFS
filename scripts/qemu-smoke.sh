#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# qemu-smoke.sh -- Unprivileged QEMU TCG pre-flight smoke gate for advfs.ko.
#
# Boots a Linux 7.1+ debug kernel (GCC or LLVM build) in software-emulated
# QEMU (no KVM, no sudo needed) with a minimal busybox initramfs and two
# virtual disks, then runs insmod, mount, RW/mkdir/symlink/unlink, remount,
# advfsdb verify, rmmod, and KASAN/UBSAN/LOCKDEP/Oops dmesg checks.
#
# Usage:
#   scripts/qemu-smoke.sh <bzImage> <advfs.ko> [timeout_sec]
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

MKFS="$ROOT/tools/mkfs/mkfs_advfs"
ADVFSDB="$ROOT/tools/advfsdb/advfsdb"
if [ ! -x "$MKFS" ] || [ ! -x "$ADVFSDB" ]; then
	make -C "$ROOT" all-gcc >/dev/null
fi

DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
mkdir -p "$DATA_DIR/qemu"
WORK=$(mktemp -d "$DATA_DIR/qemu/smoke.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# Build a static-friendly minimal initramfs (copy shared libs for mkfs/advfsdb)
INITRD_DIR="$WORK/initrd"
mkdir -p "$INITRD_DIR"/{bin,sbin,dev,proc,sys,mnt/test,mnt/vdb,tmp,lib,lib64}
cp "$(command -v busybox)" "$INITRD_DIR/bin/busybox"
for cmd in sh mount umount mkdir rm ls cat dd sync echo grep head tail dmesg insmod rmmod lsmod poweroff touch ln mv stat df sleep tr printf sed wc; do
	ln -sf busybox "$INITRD_DIR/bin/$cmd"
done
cp "$KO_PATH" "$INITRD_DIR/advfs.ko"
cp "$MKFS" "$INITRD_DIR/bin/mkfs_advfs"
cp "$ADVFSDB" "$INITRD_DIR/bin/advfsdb"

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

echo "=== AdvFS QEMU TCG Smoke Gate ==="
uname -a

[ -b /dev/vda ] || fail "/dev/vda missing"
[ -b /dev/vdb ] || fail "/dev/vdb missing"

# Clear boot banner messages (e.g. "RCU lockdep checking is enabled")
# so step [7/7] scans only kernel messages emitted during the AdvFS test.
dmesg -c >/dev/null 2>&1 || true

echo "[1/7] insmod advfs.ko"
insmod /advfs.ko || fail "insmod failed"
lsmod | grep -q advfs || fail "advfs not in lsmod"

echo "[2/7] mkfs_advfs on /dev/vda (64M)"
# A size larger than the 64M device must be refused before anything is written
for pg in 0 16; do echo "keep-me" | dd of=/dev/vda bs=8192 seek=$pg conv=notrunc 2>/dev/null; done
mkfs_advfs -s 128m -d smokedom -f default /dev/vda && fail "mkfs accepted a size larger than the device"
for pg in 0 16; do [ "$(dd if=/dev/vda bs=8192 skip=$pg count=1 2>/dev/null | head -c 7)" = "keep-me" ] || fail "refused mkfs still wrote page $pg"; done
# Stale signature of another filesystem (ext4 magic at byte 1080)
printf '\123\357' | dd of=/dev/vda bs=1 seek=1080 conv=notrunc 2>/dev/null
mkfs_advfs -s 64m -d smokedom -f default /dev/vda || fail "mkfs failed"
advfsdb /dev/vda verify || fail "advfsdb verify pre-mount failed"

[ -z "$(dd if=/dev/vda bs=1 skip=1080 count=2 2>/dev/null | tr -d '\000')" ] || fail "mkfs left an old filesystem signature"

echo "[3/7] mount -t advfs /dev/vda /mnt/test"
mount -t advfs /dev/vda /mnt/test || fail "mount failed"

echo "[4/7] file/dir/symlink/write/fsync ops"
echo "hello-advfs-7.1" > /mnt/test/hello.txt || fail "create/write failed"
mkdir /mnt/test/sub || fail "mkdir failed"
[ -d /mnt/test/sub ] || fail "sub is not a directory"
echo "temp-data" > /mnt/test/temp.txt || fail "temp write failed"
ln -s hello.txt /mnt/test/sym.txt || fail "symlink failed"
dd if=/dev/zero of=/mnt/test/big.bin bs=4096 count=256 2>/dev/null || fail "1MB write failed"
sync
rm /mnt/test/temp.txt || fail "unlink failed"
sync
mkfs_advfs -s 64m -d smokedom -f default /dev/vda && fail "mkfs overwrote a mounted device"

# Copying the live device gives vdb the state a crash would leave: a journal
# with committed records and no clean marker. After a reformat, the first
# mount must not replay it.
cat /dev/vda > /dev/vdb || fail "device copy failed"
mkfs_advfs -s 64m -d smokedom -f default /dev/vdb || fail "reformat failed"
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
mkfs_advfs -s 8m -d smokedom -f default /dev/vdb || fail "small format failed"
mount -t advfs /dev/vdb /mnt/vdb || fail "mount of small volume failed"
dd if=/dev/zero of=/mnt/vdb/fill bs=4096 count=4096 2>/dev/null && fail "16M fit on an 8M volume"
sync
umount /mnt/vdb || fail "umount of small volume failed"
[ "$(dd if=/dev/vdb bs=8192 skip=1024 2>/dev/null | tr -d 'Z' | wc -c)" = 0 ] || fail "wrote past the end of the volume"

echo "[5/7] umount + remount + verify persistence"
umount /mnt/test || fail "umount 1 failed"
mount -t advfs /dev/vda /mnt/test || fail "remount failed"
[ "$(cat /mnt/test/hello.txt)" = "hello-advfs-7.1" ] || fail "hello.txt content mismatch"
[ -L /mnt/test/sym.txt ] || fail "symlink lost after remount"
[ "$(stat -c %s /mnt/test/big.bin)" = "1048576" ] || fail "big.bin size mismatch"
umount /mnt/test || fail "umount 2 failed"

echo "[6/7] advfsdb verify post-RW + rmmod"
advfsdb /dev/vda verify || fail "advfsdb verify post-RW failed"
# 2 reserved tags and the 4 files, directories and symlinks left on the volume
advfsdb /dev/vda verify | grep -q "numAllocTMaps=6$" || fail "removed files still count as allocated tags"
rmmod advfs || fail "rmmod failed"

echo "[7/7] sanitizer dmesg scan"
SAN_PAT="BUG:|WARNING:|KASAN:|UBSAN:|Oops:|Call Trace:|possible circular locking|inconsistent lock state|general protection|unable to handle|null-ptr-deref"
if { cat /tmp/dmesg.before; dmesg; } | grep -qE "$SAN_PAT"; then
	echo "ADVFS_SMOKE_FAIL: kernel sanitizer/bug output detected"
	{ cat /tmp/dmesg.before; dmesg; } | grep -E "$SAN_PAT" | head -n 40
	poweroff -f
	exit 1
fi

echo "ADVFS_SMOKE_PASS"
poweroff -f
INITEOF
chmod +x "$INITRD_DIR/init"

(cd "$INITRD_DIR" && find . | cpio -o -H newc --quiet | gzip -1 > "$WORK/initrd.cpio.gz")

# Create 2 small virtual disks (64M each) for smoke testing
truncate -s 64M "$WORK/disk0.img"
truncate -s 64M "$WORK/disk1.img"

LOG="$WORK/console.log"
echo "Booting QEMU TCG ($BZIMAGE + $(basename "$KO_PATH"), timeout ${TIMEOUT}s)..."
timeout "$TIMEOUT" qemu-system-x86_64 \
	-accel tcg,thread=multi \
	-cpu EPYC-v4 \
	-smp 4 \
	-m 4096 \
	-display none \
	-serial "file:$LOG" \
	-no-reboot \
	-kernel "$BZIMAGE" \
	-initrd "$WORK/initrd.cpio.gz" \
	-append "console=ttyS0 panic=-1 no5lvl nokaslr loglevel=4" \
	-drive "file=$WORK/disk0.img,format=raw,if=virtio,cache=writeback" \
	-drive "file=$WORK/disk1.img,format=raw,if=virtio,cache=writeback" \
	>"$WORK/qemu.err" 2>&1 || true

grep -E '===|\[[0-9]/7\]|ADVFS_SMOKE_|Linux version' "$LOG" || tail -n 50 "$LOG"

if grep -q "ADVFS_SMOKE_PASS" "$LOG"; then
	echo "PASS: QEMU TCG smoke gate clean ($BZIMAGE)"
	exit 0
fi

echo "FAIL: QEMU TCG smoke gate failed ($BZIMAGE)" >&2
tail -n 60 "$LOG" >&2
exit 1
