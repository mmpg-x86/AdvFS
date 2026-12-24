#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# qemu-xfstests.sh -- Run xfstests against advfs.ko in QEMU, one VM per test.
#
# Needs no root and no KVM. The guest runs from an initramfs, with the host's
# /usr and the built xfstests tree mounted read-only over 9p. The test and
# scratch devices are sparse image files that are removed after each test. A
# crash or a hang only costs the test that caused it.
#
# Usage:
#   scripts/qemu-xfstests.sh [-j VMs] [-t seconds] [-s size] [-o results-dir] \
#       <bzImage> <advfs.ko> -g <group> | generic/NNN...
#
# results-dir/summary.txt has one line per test: result, seconds, test.
#   pass, fail, notrun   as reported by ./check
#   crash                the guest died before the test ended
#   timeout              no result after -t seconds; TCG is slow, so this can
#                        be a hang or only a slow test. state.txt in the
#                        test's directory shows what it was doing.
#   error                the guest could not start the test
set -euo pipefail

JOBS=16
LIMIT=300
SIZE=1G
OUT=
die() { echo "qemu-xfstests: $*" >&2; exit 2; }

while getopts j:t:s:o: opt; do
	case $opt in
	j) JOBS=$OPTARG ;;
	t) LIMIT=$OPTARG ;;
	s) SIZE=$OPTARG ;;
	o) OUT=$OPTARG ;;
	*) die "bad option" ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 3 ] || die "usage: $0 [-j VMs] [-t sec] [-s size] [-o dir] <bzImage> <advfs.ko> -g <group> | generic/NNN..."

ROOT=$(git rev-parse --show-toplevel)
DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
XFSTESTS_DIR="${XFSTESTS_DIR:-$DATA_DIR/xfstests}"
BZIMAGE=$(realpath "$1")
KO=$(realpath "$2")
shift 2
[ -f "$BZIMAGE" ] || die "missing kernel: $BZIMAGE"
[ -f "$KO" ] || die "missing module: $KO"
[ -x "$XFSTESTS_DIR/ltp/fsx" ] || die "xfstests is not built in $XFSTESTS_DIR"
BUILD=${BZIMAGE%/arch/x86/boot/bzImage}

if [ "$1" = -g ]; then
	[ $# = 2 ] || die "-g takes one group"
	mapfile -t TESTS < <(awk -v g="$2" '/^[0-9]/ { for (i = 2; i <= NF; i++) if ($i == g) { print "generic/" $1; break } }' \
	    "$XFSTESTS_DIR/tests/generic/group.list")
else
	TESTS=("$@")
fi
[ ${#TESTS[@]} -gt 0 ] || die "no tests selected"

OUT=${OUT:-$DATA_DIR/results/qemu-xfstests-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT" "$DATA_DIR/qemu"
OUT=$(realpath "$OUT")
[ ! -e "$OUT/summary.txt" ] || die "$OUT already has results"
WORK=$(mktemp -d "$DATA_DIR/qemu/xfstests.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

make -s -C "$ROOT/tools/mkfs" >/dev/null
make -s -C "$ROOT/tools/fsck" >/dev/null

I="$WORK/initrd"
mkdir -p "$I"/{dev,proc,sys,run,tmp,usr,etc,root,home/fsgqa,mnt/test,mnt/scratch,xfstests,out,opt/advfs,var/tmp,var/lib}
for d in bin sbin lib lib64; do ln -s "usr/$d" "$I/$d"; done
cp "$(command -v busybox)" "$I/opt/busybox"
cp "$KO" "$I/opt/advfs.ko"
cp "$ROOT/tools/mkfs/mkfs_advfs" "$I/opt/advfs/mkfs_advfs"
cp "$ROOT/tools/fsck/fsck_advfs" "$I/opt/advfs/fsck_advfs"
# mkfs_advfs has no default for its options
cat > "$I/opt/advfs/mkfs.advfs" <<'MKFS'
#!/bin/bash
dev=${@: -1}
exec /opt/advfs/mkfs_advfs -s "$(($(blockdev --getsize64 "$dev") / 1048576))m" -d xfstests -f default "$dev"
MKFS
# fsck(8) and xfstests pass options that fsck_advfs does not have
cat > "$I/opt/advfs/fsck.advfs" <<'FSCK'
#!/bin/bash
exec /opt/advfs/fsck_advfs "${@: -1}"
FSCK
# There is no udevd in the guest. dmsetup makes the device nodes itself, but
# xfstests would wait for udevd to report them and then fail the test.
printf '#!/bin/sh\nexit 0\n' > "$I/opt/advfs/udevadm"
chmod +x "$I/opt/advfs"/{fsck.advfs,mkfs.advfs,udevadm}
for m in dm-bufio dm-flakey dm-snapshot; do
	f=$(find "$BUILD/drivers/md" -name "$m.ko" -print -quit 2>/dev/null)
	[ -z "$f" ] || cp "$f" "$I/opt/"
done
for f in alternatives ld.so.cache ld.so.conf ld.so.conf.d nsswitch.conf mke2fs.conf perl pam.d security login.defs services protocols; do
	[ ! -e "/etc/$f" ] || cp -a "/etc/$f" "$I/etc/" 2>/dev/null || true
done
cat > "$I/etc/passwd" <<'PASSWD'
root:x:0:0:root:/root:/bin/bash
daemon:x:1:1:daemon:/:/usr/sbin/nologin
nobody:x:65534:65534:nobody:/:/usr/sbin/nologin
fsgqa:x:2000:2000::/home/fsgqa:/bin/bash
fsgqa2:x:2001:2001::/home/fsgqa:/bin/bash
123456-fsgqa:x:2002:2002::/home/fsgqa:/bin/bash
PASSWD
awk -F: '{ print $1 ":x:" $3 ":" }' "$I/etc/passwd" > "$I/etc/group"
printf 'sys:x:3:\nbin:x:2:\n' >> "$I/etc/group"
awk -F: '{ print $1 ":*:20000:0:99999:7:::" }' "$I/etc/passwd" > "$I/etc/shadow"
echo advfs-vm > "$I/etc/hostname"
printf '127.0.0.1 localhost advfs-vm\n' > "$I/etc/hosts"
ln -s /proc/mounts "$I/etc/mtab"
cat > "$I/etc/xfstests.config" <<'CONFIG'
export FSTYP=advfs
export TEST_DEV=/dev/vda
export TEST_DIR=/mnt/test
export SCRATCH_DEV=/dev/vdb
export SCRATCH_MNT=/mnt/scratch
export RESULT_BASE=/tmp/results
CONFIG

cat > "$I/init" <<'INIT'
#!/opt/busybox sh
B=/opt/busybox
$B mount -t proc proc /proc
$B mount -t sysfs sysfs /sys
$B mount -t devtmpfs devtmpfs /dev
$B mkdir -p /dev/shm /dev/pts
$B mount -t tmpfs tmpfs /dev/shm
$B mount -t devpts devpts /dev/pts
$B mount -t tmpfs tmpfs /tmp
$B mount -t tmpfs tmpfs /run
$B mount -t debugfs debugfs /sys/kernel/debug
$B ln -sf /proc/self/fd /dev/fd
$B ln -sf /proc/self/fd/0 /dev/stdin
$B ln -sf /proc/self/fd/1 /dev/stdout
$B ln -sf /proc/self/fd/2 /dev/stderr
P=trans=virtio,version=9p2000.L,msize=262144
$B mount -t 9p -o ro,cache=loose,$P usr /usr || $B poweroff -f
$B mount -t 9p -o ro,cache=loose,$P xfstests /xfstests || $B poweroff -f
$B mount -t 9p -o $P out /out || $B poweroff -f
export PATH=/opt/advfs:/usr/sbin:/usr/bin HOME=/root TERM=dumb
export HOST_OPTIONS=/etc/xfstests.config
# Have dmsetup make its device nodes itself, see udevadm above
export DM_DISABLE_UDEV=1
hostname advfs-vm
ip link set lo up
echo 1 > /proc/sys/kernel/panic_on_oops
echo 60 > /proc/sys/kernel/hung_task_timeout_secs
for m in dm-bufio dm-flakey dm-snapshot; do
	[ ! -f /opt/$m.ko ] || insmod /opt/$m.ko 2>/dev/null
done
chown -R 2000:2000 /home/fsgqa
chmod 1777 /tmp /var/tmp
insmod /opt/advfs.ko && mkfs.advfs /dev/vda >/tmp/mkfs.log 2>&1 &&
    mount -t advfs /dev/vda /mnt/test && umount /mnt/test ||
    { cat /tmp/mkfs.log; echo "XFSTESTS_SETUP_FAILED"; sync; $B poweroff -f; }
t=$(cat /out/test)
cd /xfstests || $B poweroff -f
echo "XFSTESTS_START $t"
start=$(date +%s)
# Shortly before the time limit, save what there is and what is running
(
	read -r up _ < /proc/uptime
	sleep $(($(cat /out/limit) - ${up%.*} - 60))
	{
		/usr/bin/ps -eo pid,ppid,stat,time,etime,wchan:32,args | grep -v '\]$'
		sleep 10
		echo "== 10 seconds later"
		/usr/bin/ps -eo pid,ppid,stat,time,etime,wchan:32,args | grep -v '\]$'
		dmesg -c >/dev/null
		echo "== blocked tasks, then what the CPUs run"
		echo w > /proc/sysrq-trigger
		for _ in 1 2 3; do echo l > /proc/sysrq-trigger; sleep 2; done
		dmesg
	} > /out/state.txt 2>&1
	cp /tmp/check.log /out/
	cp -r /tmp/results/. /out/
) >/dev/null 2>&1 &
setsid bash ./check "$t" > /tmp/check.log 2>&1 </dev/null
cat /tmp/check.log
cp /tmp/check.log /out/
cp -r /tmp/results/. /out/ 2>/dev/null
echo "$(( $(date +%s) - start ))" > /out/seconds
echo "XFSTESTS_END"
$B sync
$B poweroff -f
INIT
chmod +x "$I/init"
(cd "$I" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1 > "$WORK/initrd.gz")

run_one() {
	local t=$1 d v res secs rc=0
	d="$OUT/${t//\//-}"
	v=$(mktemp -d "$WORK/vm.XXXXXX")
	mkdir -p "$d"
	echo "$t" > "$d/test"
	echo "$LIMIT" > "$d/limit"
	truncate -s "$SIZE" "$v/test.img" "$v/scratch.img"
	timeout -k 5 "$LIMIT" qemu-system-x86_64 \
		-accel tcg,thread=multi -cpu EPYC-v4 -smp 2 -m 3072 \
		-display none -serial "file:$d/console.log" -no-reboot -nic none \
		-kernel "$BZIMAGE" -initrd "$WORK/initrd.gz" \
		-append "console=ttyS0 panic=-1 no5lvl nokaslr loglevel=5 rdinit=/init" \
		-virtfs "local,path=/usr,mount_tag=usr,security_model=none,readonly=on,multidevs=remap" \
		-virtfs "local,path=$XFSTESTS_DIR,mount_tag=xfstests,security_model=none,readonly=on" \
		-virtfs "local,path=$d,mount_tag=out,security_model=none" \
		-drive "file=$v/test.img,format=raw,if=virtio,cache=writeback" \
		-drive "file=$v/scratch.img,format=raw,if=virtio,cache=writeback" \
		>"$d/qemu.log" 2>&1 || rc=$?
	rm -rf "$v"

	secs=$(cat "$d/seconds" 2>/dev/null || echo "$LIMIT")
	if [ -f "$d/seconds" ]; then
		if grep -q '^Failures:' "$d/check.log"; then res=fail
		elif grep -q '^Not run:' "$d/check.log"; then res=notrun
		elif grep -q '^Passed all 1 tests' "$d/check.log"; then res=pass
		else res=error
		fi
	elif [ "$rc" = 124 ] || [ "$rc" = 137 ]; then res=timeout
	elif grep -aq XFSTESTS_START "$d/console.log"; then res=crash; secs=-
	else res=error; secs=-
	fi
	printf '%-8s %5s %s\n' "$res" "$secs" "$t" | tee -a "$OUT/summary.tmp"
}
export -f run_one
export OUT WORK SIZE LIMIT BZIMAGE XFSTESTS_DIR

echo "Running ${#TESTS[@]} tests, $JOBS at a time, results in $OUT"
printf '%s\n' "${TESTS[@]}" | xargs -P "$JOBS" -I{} bash -c 'run_one {}'
sort -k3 "$OUT/summary.tmp" > "$OUT/summary.txt"
rm -f "$OUT/summary.tmp"
echo "== $(basename "$BUILD"), $(basename "$KO")"
awk '{ n[$1]++ } END { for (r in n) print n[r], r }' "$OUT/summary.txt" | sort -rn
