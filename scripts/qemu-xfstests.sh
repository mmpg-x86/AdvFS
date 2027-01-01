#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# qemu-xfstests.sh -- Run xfstests against advfs.ko in QEMU, one VM per test.
#
# Needs no root. Uses KVM if there is /dev/kvm. The guest runs from an
# initramfs, with the host's /usr and the built xfstests tree in a read-only
# disk image. The test and scratch devices are sparse image files that are
# removed after each test. A crash or a hang only costs the test that caused it.
#
# Usage:
#   scripts/qemu-xfstests.sh [-j VMs] [-t seconds] [-s size] [-o results-dir] \
#       [-d partition]... [-A] [-O] [-T] <bzImage> <advfs.ko> -g <group> | generic/NNN... | tests/vm/NAME.sh...
#
# tests/vm has tests of our own. They run in the same VM in place of xfstests
# and pass if they exit with 0. A line "# kernel parameters: ..." in one of them
# is added to the command line of the kernel, and modprobe finds the modules in a
# line "# kernel modules: ...".
#
# QEMU_CPUS and QEMU_MEM (in MB) change the size of a VM, 2 and 3072.
#
# -d takes a partition for the disks of the guests, ALL OF WHICH IS OVERWRITTEN,
# instead of image files. With more than one -d the VMs are spread over them. The
# label of the partition must start with "advfs-", and the user needs write
# access to it, for example with setfacl. Discards and cache flushes of the
# guest go to the drive.
#
# -A runs xfstests on disks that can do atomic writes: two of 512 MB in the memory
# of the guest, from scsi_debug. QEMU has none that Linux accepts.
#
# -O runs the tests on overlayfs with all its layers on AdvFS, as for containers.
# -g then also takes tests of tests/overlay.
#
# -T makes all volumes in the layout of Tru64 and mounts them with tru64_write. After
# each test tests/tru64-image/check.py looks at them in place of fsck_advfs.
#
# Programs that some tests need and that the host does not have can be in
# $ADVFS_DATA_DIR/guest-tools (or $GUEST_TOOLS_DIR): bin, lib and etc.
#
# With -d, $ADVFS_KEEP_DISKS=1 leaves on the disks what the last run has written. The test
# device is formatted all the same, the scratch device (/dev/vdb) is not.
#
# $ADVFS_MODULE_ARGS are parameters of the module, for example "txn_test=2".
#
# The guest sees the directory $ADVFS_TEST_IMAGES as /images. If that is not set,
# a test in tests/vm gets the one in its line "# test images: ...".
#
# results-dir/summary.txt has one line per test: result, seconds, test.
#   pass, fail, notrun   as reported by ./check
#   known                fail, and tests/xfstests-known-tru64.txt says why (-T only)
#   crash                the guest died before the test ended
#   timeout              no result after -t seconds: a hang or only a slow test,
#                        above all without KVM. state.txt in the
#                        test's directory shows what it was doing.
#   error                the guest could not start the test
# A "!" behind the test means that the kernel reported a bug, whatever the
# result was; kernel-bugs.txt in the test's directory has the lines, and
# console.log.decoded the stack traces with source lines. That includes leaks
# that kmemleak found, and a lockdep that switched itself off.
#
# The exit status is 0 only if every test passed, was not run or is known to
# fail, and no kernel reported a bug.
set -euo pipefail

ROOT=$(git rev-parse --show-toplevel)
# shellcheck source=scripts/qemu-lib.sh
. "$ROOT/scripts/qemu-lib.sh"
qemu_kvm_group "$0" "$@"

JOBS=16
LIMIT=300
SIZE=1G
OUT=
DISKS=()
ATOMIC=
OVERLAY=
TRU64=
die() { echo "qemu-xfstests: $*" >&2; exit 2; }

while getopts j:t:s:o:d:AOT opt; do
	case $opt in
	j) JOBS=$OPTARG ;;
	t) LIMIT=$OPTARG ;;
	s) SIZE=$OPTARG ;;
	o) OUT=$OPTARG ;;
	d) DISKS+=("$OPTARG") ;;
	A) ATOMIC=1 ;;
	O) OVERLAY=1 ;;
	T) TRU64=1 ;;
	*) die "bad option" ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 3 ] || die "usage: $0 [-j VMs] [-t sec] [-s size] [-o dir] <bzImage> <advfs.ko> -g <group> | generic/NNN..."

DATA_DIR="${ADVFS_DATA_DIR:-/data-srv/advfs-dev}"
XFSTESTS_DIR="${XFSTESTS_DIR:-$DATA_DIR/xfstests}"
XFSPROGS_DIR="${XFSPROGS_DIR:-$DATA_DIR/xfsprogs}"
GUEST_TOOLS_DIR="${GUEST_TOOLS_DIR:-$DATA_DIR/guest-tools}"
BZIMAGE=$(realpath "$1")
KO=$(realpath "$2")
shift 2
[ -f "$BZIMAGE" ] || die "missing kernel: $BZIMAGE"
[ -f "$KO" ] || die "missing module: $KO"
[ -x "$XFSTESTS_DIR/ltp/fsx" ] || die "xfstests is not built in $XFSTESTS_DIR"
BUILD=${BZIMAGE%/arch/x86/boot/bzImage}
qemu_accel
qemu_check_config "$BUILD"

if [ "$1" = -g ]; then
	[ $# = 2 ] || die "-g takes one group"
	mapfile -t TESTS < <(for d in generic ${OVERLAY:+overlay}; do
		awk -v g="$2" -v d=$d '/^[0-9]/ { for (i = 2; i <= NF; i++) if ($i == g) { print d "/" $1; break } }' \
		    "$XFSTESTS_DIR/tests/$d/group.list"
	done)
else
	TESTS=("$@")
fi
[ ${#TESTS[@]} -gt 0 ] || die "no tests selected"

# Every VM has a slice of a partition: test and scratch device, then the log
# of dm-log-writes
LOG_SIZE=$((16 << 30))
SLICE=$((2 * $(numfmt --from=iec "$SIZE") + LOG_SIZE))
DISK_LIST=
mkdir -p "$DATA_DIR/qemu"
for d in "${DISKS[@]}"; do
	dev=$(realpath "$d")
	[ -b "$dev" ] && [ -w "$dev" ] || die "$d is not a block device that you can write to"
	case $(lsblk -dno PARTLABEL "$dev") in
	advfs-*) ;;
	*) die "$d: the partition label does not start with advfs-" ;;
	esac
	[ -z "$(lsblk -no MOUNTPOINTS "$dev" | tr -d '[:space:]')" ] || die "$d is mounted"
	[ -z "$(ls "/sys/class/block/${dev##*/}/holders")" ] || die "$d is in use"
	n=$(((JOBS + ${#DISKS[@]} - 1) / ${#DISKS[@]}))
	[ "$(lsblk -bdno SIZE "$dev")" -ge $((n * SLICE)) ] || die "$d is too small for $n VMs"
	# Until the last VM has ended: each test begins with a discard
	exec {fd}> "$DATA_DIR/qemu/${dev##*/}.lock"
	flock -n $fd || die "$d is in use by another run of tests"
	DISK_LIST+=" $dev"
done

OUT=${OUT:-$DATA_DIR/results/qemu-xfstests-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$OUT" "$DATA_DIR/qemu"
OUT=$(realpath "$OUT")
[ ! -e "$OUT/summary.txt" ] || die "$OUT already has results"
WORK=$(mktemp -d "$DATA_DIR/qemu/xfstests.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# Tools from another tree, for example a worktree that has a newer fsck
TOOLS=${ADVFS_TOOLS_DIR:-$ROOT/tools}
make -s -C "$TOOLS/mkfs" >/dev/null
make -s -C "$TOOLS/fsck" >/dev/null
make -s -C "$TOOLS/advfs-replay" >/dev/null
make -s -C "$ROOT/tools/defrag" >/dev/null
make -s -C "$ROOT/tools/advfs-migrate" >/dev/null

# The programs of the host and xfstests, in an image that all VMs read. Not over
# 9p: that gets stuck when a thousand processes open files at once, as in
# generic/224. Made again when a package or xfstests has changed.
key=$( (stat -c %Y /var/lib/dpkg/status; realpath "$XFSTESTS_DIR"
	find "$XFSTESTS_DIR" -type f -printf '%p %T@ %s\n' | sort) | sha256sum)
PROGRAMS=$DATA_DIR/qemu/programs-${key:0:16}.img
exec 9> "$DATA_DIR/qemu/programs.lock"
flock 9
if [ ! -f "$PROGRAMS" ]; then
	echo "Making an image of the programs"
	skip=(usr/src 'usr/lib/modules/*' usr/lib/{firefox-esr,libreoffice,llvm-*}
	    usr/share/{backgrounds,doc,fonts,gimp,help,ibus,icons,libreoffice,locale,man,wallpapers})
	tar=$WORK/programs.tar
	# What only root can read is left out. Nobody can write to it.
	tar -cf "$tar" --ignore-failed-read --warning=no-failed-read \
	    --owner=root --group=root --exclude-from=<(printf '%s\n' "${skip[@]}") \
	    --transform="s|^${XFSTESTS_DIR#/}|xfstests|" -C / usr "${XFSTESTS_DIR#/}"
	mb=$(($(stat -c %s "$tar") / 1048576 * 5 / 4 + 300))
	PATH=$PATH:/usr/sbin mke2fs -q -t ext4 -O ^has_journal -m 0 -i 8192 \
	    -d "$tar" "$PROGRAMS.new" "${mb}m" || die "cannot make $PROGRAMS"
	rm "$tar"
	mv "$PROGRAMS.new" "$PROGRAMS"
	# Another run can still need its own one, for the VMs it will start. It
	# has a lock on it then.
	find "$DATA_DIR/qemu" -maxdepth 1 -name 'programs-*.img' -mtime +1 \
	    ! -path "$PROGRAMS" -exec flock -n -x {} rm {} \; || true
fi
# Kept until this script and all its VMs have ended. Older versions of this
# script only look at the time.
exec {programs_fd}<"$PROGRAMS"
flock -s "$programs_fd"
touch "$PROGRAMS"
flock -u 9

I="$WORK/initrd"
mkdir -p "$I"/{dev,proc,sys,run,tmp,usr,etc,root,home/fsgqa,mnt/test,mnt/scratch,mnt/programs,xfstests,out,opt/advfs,var/tmp,var/lib}
for d in bin sbin lib lib64; do ln -s "usr/$d" "$I/$d"; done
cp "$(command -v busybox)" "$I/opt/busybox"
cp "$KO" "$I/opt/advfs.ko"
echo "${ADVFS_MODULE_ARGS:-}" > "$I/opt/advfs/module-args"
cp "$TOOLS/mkfs/mkfs_advfs" "$I/opt/advfs/mkfs_advfs"
cp "$TOOLS/fsck/fsck_advfs" "$I/opt/advfs/fsck_advfs"
cp "$TOOLS/advfs-replay/advfs-replay" "$I/opt/advfs/advfs-replay"
cp "$ROOT/tools/defrag/defrag_advfs" "$ROOT/tools/advfs-migrate/advfs-migrate" "$I/opt/advfs/"
# mkfs_advfs has no default for its options
cat > "$I/opt/advfs/mkfs.advfs" <<'MKFS'
#!/bin/bash
dev=${@: -1}
[ "$1" != -- ] || shift
# Another -s, from _scratch_mkfs_sized, replaces the first one
size=$(blockdev --getsize64 "$dev" 2>/dev/null || stat -c %s "$dev")
# -l comes from _advfs_log_config
[ "$1" != -l ] || set -- -f "${@:2}"
size=$((size / 1048576))
# The journal that the module makes at the first mount, up to 1 GiB. Tests with
# a small snapshot of the volume have no room for it to be written then.
log=
[ "$size" -lt 64 ] || [ "$size" -gt 1024 ] || [[ " $* " == *" -"[ls]" "* ]] || log="-l 4m"
[ ! -f /opt/advfs/check.py ] || log="$log -T"
mkfs() { /opt/advfs/mkfs_advfs "$@" $log -s "${size}m" -d xfstests -f default "${args[@]}" </dev/null; }
args=("$@")
mkfs > /tmp/mkfs.out 2>&1
rc=$?
# Tests make new volumes over old ones and over patterns without asking, but other
# filesystems have to stay
if [ $rc != 0 ] && grep -Eq 'has (an AdvFS volume.*|data) on it' /tmp/mkfs.out; then
	mkfs -F > /tmp/mkfs.out 2>&1
	rc=$?
fi
cat /tmp/mkfs.out
exit $rc
MKFS
# fsck(8) and xfstests pass options that fsck_advfs does not have
cat > "$I/opt/advfs/fsck.advfs" <<'FSCK'
#!/bin/bash
if [ -f /opt/advfs/check.py ]; then
	# The module does not write through the page cache of the device
	blockdev --flushbufs "${@: -1}"
	# Tests reserve space behind the ends of files
	exec python3 /opt/advfs/check.py -c "${@: -1}"
fi
exec /opt/advfs/fsck_advfs "${@: -1}"
FSCK
# The xfs_io of the host can be too old for some tests
if [ -x "$XFSPROGS_DIR/io/xfs_io" ]; then
	cp "$XFSPROGS_DIR/io/xfs_io" "$I/opt/advfs/"
fi
if [ -d "$GUEST_TOOLS_DIR" ]; then
	mkdir -p "$I/opt/advfs/lib"
	for d in bin lib etc; do
		[ -d "$GUEST_TOOLS_DIR/$d" ] || continue
		case $d in
		bin) cp "$GUEST_TOOLS_DIR/bin"/* "$I/opt/advfs/" ;;
		lib) cp "$GUEST_TOOLS_DIR/lib"/* "$I/opt/advfs/lib/" ;;
		etc) cp -r "$GUEST_TOOLS_DIR/etc/." "$I/etc/" ;;
		esac
	done
fi
# What xfstests has to know about AdvFS. The patched files are copied over
# the originals in the guest, which has an overlay there.
while read -r f; do
	install -D "$XFSTESTS_DIR/$f" "$WORK/xfstests/$f"
done < <(sed -n 's|^+++ b/||p' "$ROOT/tests/xfstests-advfs.patch")
patch -s -d "$WORK/xfstests" -p1 < "$ROOT/tests/xfstests-advfs.patch" ||
	die "tests/xfstests-advfs.patch does not apply to $XFSTESTS_DIR"
cp -r "$WORK/xfstests" "$I/opt/"
# There is no udevd in the guest. dmsetup makes the device nodes itself, but
# xfstests would wait for udevd to report them and then fail the test.
printf '#!/bin/sh\nexit 0\n' > "$I/opt/advfs/udevadm"
chmod +x "$I/opt/advfs"/{fsck.advfs,mkfs.advfs,udevadm}
for m in dm-bufio dm-flakey dm-snapshot dm-persistent-data dm-bio-prison \
    dm-thin-pool; do
	f=$(find "$BUILD/drivers/md" -name "$m.ko" -print -quit 2>/dev/null)
	[ -z "$f" ] || cp "$f" "$I/opt/"
done
for m in quota_tree quota_v2; do
	f=$(find "$BUILD/fs/quota" -name "$m.ko" -print -quit 2>/dev/null)
	[ -z "$f" ] || cp "$f" "$I/opt/"
done
# Tests load these with modprobe
V=$(cat "$BUILD/include/config/kernel.release")
mkdir -p "$I/opt/lib/modules/$V"
# xfstests skips tests if it cannot read which options the kernel has. Not each
# kernel has /proc/config.gz.
install -D -m 644 "$BUILD/.config" "$I/boot/config-$V"
for m in scsi/scsi_common scsi/scsi_mod scsi/sd_mod scsi/scsi_debug md/dm-zero block/zloop; do
	[ ! -f "$BUILD/drivers/$m.ko" ] ||
		cp "$BUILD/drivers/$m.ko" "$I/opt/lib/modules/$V/"
done
add_module() {
	local f
	[ ! -f "$I/opt/lib/modules/$V/$1.ko" ] || return 0
	f=$(find "$BUILD" -name "$1.ko" -print -quit)
	# It can be built in
	[ -n "$f" ] || return 0
	cp "$f" "$I/opt/lib/modules/$V/"
	for f in $(/usr/sbin/modinfo -F depends "$f" | tr , ' '); do
		add_module "$f"
	done
}
for t in "${TESTS[@]}"; do
	[ -f "$ROOT/$t" ] || continue
	for m in $(sed -n 's/^# kernel modules: //p' "$ROOT/$t"); do
		add_module "$m"
	done
done
touch "$I/opt/lib/modules/$V"/modules.{order,builtin,builtin.modinfo}
/usr/sbin/depmod -b "$I/opt" "$V"
# Some tests write to their working directory, which is mounted read-only
f=$(find "$BUILD/fs/overlayfs" -name overlay.ko -print -quit 2>/dev/null)
[ -n "$f" ] || die "no overlay.ko in $BUILD"
cp "$f" "$I/opt/"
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
mkdir "$I/images"
awk -F: '{ print $1 ":x:" $3 ":" }' "$I/etc/passwd" > "$I/etc/group"
printf 'sys:x:3:\nbin:x:2:\n' >> "$I/etc/group"
awk -F: '{ print $1 ":*:20000:0:99999:7:::" }' "$I/etc/passwd" > "$I/etc/shadow"
echo advfs-vm > "$I/etc/hostname"
printf '127.0.0.1 localhost advfs-vm\n' > "$I/etc/hosts"
ln -s /proc/mounts "$I/etc/mtab"
# generic/700 wants labels of SELinux. The kernel has a program that writes a policy
# which allows everything, for the filesystems it knows. Volumes of Tru64 have no place
# for labels.
if [[ " ${TESTS[*]} " == *" generic/700 "* ]] && [ -x "$BUILD/scripts/selinux/mdp/mdp" ] &&
    command -v checkpolicy > /dev/null; then
	"$BUILD/scripts/selinux/mdp/mdp" -m "$WORK/policy.conf" "$WORK/file_contexts"
	# checkpolicy can be older than the kernel and not know all of its capabilities
	sed -i '/^policycap/d; 0,/^fs_use_xattr/s//fs_use_xattr advfs user_u:object_r:base_t:s0;\n&/' \
	    "$WORK/policy.conf"
	checkpolicy -U allow -M -o "$I/opt/advfs/selinux-policy" "$WORK/policy.conf" > /dev/null
fi
cat > "$I/etc/xfstests.config" <<'CONFIG'
export FSTYP=advfs
export TEST_DEV=/dev/vda
export TEST_DIR=/mnt/test
export SCRATCH_DEV=/dev/vdb
export LOGWRITES_DEV=/dev/vdc
export SCRATCH_MNT=/mnt/scratch
export RESULT_BASE=/tmp/results
CONFIG
if [ -n "$TRU64" ]; then
	cp "$ROOT/tests/tru64-image/check.py" "$I/opt/advfs/"
	# Some tests mount without the options of xfstests. mount(8) asks this
	# program for all of them.
	mkdir "$I/opt/sbin"
	cat > "$I/opt/sbin/mount.advfs" <<'MOUNT'
#!/bin/bash
exec mount -i -t advfs "$@" -o tru64_write
MOUNT
	chmod +x "$I/opt/sbin/mount.advfs"
fi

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
$B mount -t cgroup2 cgroup2 /sys/fs/cgroup
$B ln -sf /proc/self/fd /dev/fd
$B ln -sf /proc/self/fd/0 /dev/stdin
$B ln -sf /proc/self/fd/1 /dev/stdout
$B ln -sf /proc/self/fd/2 /dev/stderr
P=trans=virtio,version=9p2000.L,msize=262144
for d in /sys/block/vd*; do
	[ "$($B cat $d/serial)" != programs ] || PROGRAMS=/dev/${d##*/}
done
$B mount -t ext4 -o ro,noload $PROGRAMS /mnt/programs || $B poweroff -f
$B mount -o bind /mnt/programs/usr /usr
$B insmod /opt/overlay.ko
$B mkdir -p /tmp/ovl/upper /tmp/ovl/work
$B mount -t overlay -o lowerdir=/mnt/programs/xfstests,upperdir=/tmp/ovl/upper,workdir=/tmp/ovl/work \
    overlay /xfstests || $B poweroff -f
cp -r /opt/xfstests/. /xfstests/ || $B poweroff -f
! $B grep -q advfs_images /proc/cmdline || $B mount -t 9p -o ro,$P images /images ||
    $B poweroff -f
$B mount -t 9p -o $P out /out || $B poweroff -f
[ ! -d /opt/sbin ] ||
    $B mount -t overlay -o lowerdir=/opt/sbin:/usr/sbin overlay /usr/sbin ||
    $B poweroff -f
export PATH=/opt/advfs:/usr/sbin:/usr/bin HOME=/root TERM=dumb
[ ! -d /opt/advfs/lib ] || export LD_LIBRARY_PATH=/opt/advfs/lib
export HOST_OPTIONS=/etc/xfstests.config
# Have dmsetup make its device nodes itself, see udevadm above
export DM_DISABLE_UDEV=1
[ ! -d /usr/lib/modules ] || mount --bind /opt/lib/modules /usr/lib/modules
# There is no udevd to load sd_mod for a new disk
for m in dm-zero sd_mod; do modprobe $m; done
hostname advfs-vm
ip link set lo up
echo 1 > /proc/sys/kernel/panic_on_oops
echo 60 > /proc/sys/kernel/hung_task_timeout_secs
for m in dm-bufio dm-flakey dm-snapshot dm-persistent-data dm-bio-prison \
    dm-thin-pool quota_tree quota_v2; do
	[ ! -f /opt/$m.ko ] || insmod /opt/$m.ko 2>/dev/null
done
chown -R 2000:2000 /home/fsgqa
chmod 1777 /tmp /var/tmp
# Programs cannot use it then, but the device is still there, and generic/570 looks for it
! grep -qs disabled /sys/power/disk || rm -f /dev/snapshot
if grep -q lsm=selinux /proc/cmdline && [ -f /opt/advfs/selinux-policy ]; then
	mount -t selinuxfs selinuxfs /sys/fs/selinux
	dd if=/opt/advfs/selinux-policy of=/sys/fs/selinux/load bs=16M 2>/dev/null &&
		echo 'export SELINUX_MOUNT_OPTIONS="-o context=user_u:object_r:base_t:s0"' \
		    >> /etc/xfstests.config
fi
if grep -q advfs_atomic /proc/cmdline; then
	modprobe scsi_debug add_host=2 per_host_store=1 dev_size_mb=512 atomic_wr=1
	while ! [ -b /dev/sda -a -b /dev/sdb ]; do sleep 0.1; done
	sed -i 's,/dev/vda,/dev/sda,; s,/dev/vdb,/dev/sdb,' /etc/xfstests.config
fi
# This one writes as much as it can for 20 s, and must not fill the file system
[ "$(cat /out/test)" != generic/795 ] ||
	sed -i 's,/dev/vdb,/dev/vdc,; /LOGWRITES/d' /etc/xfstests.config
. /etc/xfstests.config
insmod /opt/advfs.ko $(cat /opt/advfs/module-args) && mkfs.advfs $TEST_DEV >/tmp/mkfs.log 2>&1 &&
    mount -t advfs $TEST_FS_MOUNT_OPTS $TEST_DEV /mnt/test && umount /mnt/test ||
    { cat /tmp/mkfs.log; echo "XFSTESTS_SETUP_FAILED"; sync; $B poweroff -f; }
# For overlayfs, xfstests only empties the file systems
! grep -q advfs_overlay /proc/cmdline || mkfs.advfs $SCRATCH_DEV >/dev/null 2>&1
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
		echo ADVFS_STATE_DUMP > /dev/kmsg
		echo "== blocked tasks, then what the CPUs run"
		echo w > /proc/sysrq-trigger
		for _ in 1 2 3; do echo l > /proc/sysrq-trigger; sleep 2; done
		dmesg
	} > /out/state.txt 2>&1
	cp /tmp/check.log /out/
	cp -r /tmp/results/. /out/
) >/dev/null 2>&1 &
if [ -f /out/script.sh ]; then
	if setsid bash /out/script.sh > /tmp/check.log 2>&1 </dev/null; then
		echo "Passed all 1 tests"
	else
		echo "Failures: $t"
	fi >> /tmp/check.log
	mkdir -p /tmp/results
else
	overlay=
	! grep -q advfs_overlay /proc/cmdline || overlay=-overlay
	setsid bash ./check $overlay "$t" > /tmp/check.log 2>&1 </dev/null
fi
cat /tmp/check.log
cp /tmp/check.log /out/
cp -r /tmp/results/. /out/ 2>/dev/null
echo "$(( $(date +%s) - start ))" > /out/seconds
# The checks report into the console log, where KERNEL_BUG_PAT finds them
grep -q "debug_locks: *0" /proc/lockdep_stats 2>/dev/null &&
    echo "BUG: lockdep switched itself off" > /dev/kmsg
if [ -f /sys/kernel/debug/kmemleak ]; then
	# Without the file the scan did not run
	echo none > /out/leaks
	# Objects are only reported once they are some seconds old
	sleep 6; echo scan > /sys/kernel/debug/kmemleak
	cat /sys/kernel/debug/kmemleak > /out/kmemleak.txt
	if grep -q '\[advfs\]' /out/kmemleak.txt; then
		cat /out/kmemleak.txt
		echo found > /out/leaks
	else
		rm -f /out/kmemleak.txt
	fi
fi
echo "XFSTESTS_END"
$B sync
$B poweroff -f
INIT
chmod +x "$I/init"
(cd "$I" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1 > "$WORK/initrd.gz")

run_one() {
	local t=$1 d v res secs bug="" rc=0 extra="" images=${ADVFS_TEST_IMAGES:-}
	d="$OUT/${t//\//-}"
	v=$(mktemp -d "$WORK/vm.XXXXXX")
	mkdir -p "$d"
	echo "$t" > "$d/test"
	if [ -f "$ROOT/$t" ]; then
		cp "$ROOT/$t" "$d/script.sh"
		extra=$(sed -n 's/^# kernel parameters: //p' "$d/script.sh")
		[ -n "$images" ] || images=$(sed -n "s|^# test images: |$ROOT/|p" "$d/script.sh")
	fi
	[ -z "$ATOMIC" ] || extra+=" advfs_atomic"
	[ -z "$OVERLAY" ] || extra+=" advfs_overlay"
	[ "$t" != generic/700 ] || [ -n "$TRU64" ] || extra+=" lsm=selinux"
	echo "$LIMIT" > "$d/limit"
	local disks=() list=() dev start
	read -ra list <<< "$DISK_LIST"
	if [ ${#list[@]} -gt 0 ]; then
		# SLOT comes from xargs, no other VM that runs has the same. QEMU
		# locks the whole partition, so that has to be off
		dev=${list[SLOT % ${#list[@]}]}
		start=$((SLOT / ${#list[@]} * SLICE))
		[ "${ADVFS_KEEP_DISKS:-0}" = 1 ] ||
		    PATH=$PATH:/usr/sbin blkdiscard -f -o "$start" -l "$SLICE" "$dev" ||
			echo "$1: no discard, the disks have old contents" >&2
		local size=$(((SLICE - LOG_SIZE) / 2))
		vm_disk() { # offset in the slice, size
			disks+=(-drive "driver=raw,offset=$((start + $1)),size=$2,file.driver=host_device,file.filename=$dev,file.locking=off,file.aio=io_uring,if=virtio,cache=none,discard=unmap")
		}
		vm_disk 0 $size
		vm_disk $size $size
		vm_disk $((2 * size)) "$LOG_SIZE"
	else
		# cache=unsafe: the images only have to survive the guest
		truncate -s "$SIZE" "$v/test.img" "$v/scratch.img"
		truncate -s "$LOG_SIZE" "$v/writes.img"
		for dev in test scratch writes; do
			disks+=(-drive "file=$v/$dev.img,format=raw,if=virtio,cache=unsafe,discard=unmap")
		done
	fi
	if [ -n "$images" ]; then
		extra+=" advfs_images"
		disks+=(-virtfs "local,path=$images,mount_tag=images,security_model=none,readonly=on")
	fi
	# shellcheck disable=SC2086 # ACCEL is several options
	# The slot of the programs is behind the others, so that they stay vda to vdc
	timeout -k 5 "$LIMIT" qemu-system-x86_64 \
		$ACCEL -smp "${QEMU_CPUS:-2}" -m "${QEMU_MEM:-3072}" \
		-display none -serial "file:$d/console.log" -no-reboot -nic none \
		-kernel "$BZIMAGE" -initrd "$WORK/initrd.gz" \
		-append "console=ttyS0 panic=-1 no5lvl nokaslr loglevel=8 printk.time=1 kmemleak=on nohibernate rdinit=/init $extra" \
		-virtfs "local,path=$d,mount_tag=out,security_model=none" \
		"${disks[@]}" \
		-drive "file=$PROGRAMS,format=raw,if=none,id=programs,readonly=on" \
		-device virtio-blk-pci,drive=programs,serial=programs,addr=0x1e \
		>"$d/qemu.log" 2>&1 || rc=$?
	rm -rf "$v"
	# The stack traces of the state dump before a timeout are no reports
	if awk -v pat="$KERNEL_BUG_PAT" '/ADVFS_STATE_DUMP/ { dump = 1 }
	    $0 ~ pat && !(dump && /Call Trace:/) { print; n++ }
	    END { exit !n }' "$d/console.log" > "$d/kernel-bugs.txt"; then
		bug=" !"
		qemu_decode "$d/console.log" "$BUILD" "$KO"
	else
		rm -f "$d/kernel-bugs.txt"
	fi

	secs=$(cat "$d/seconds" 2>/dev/null || echo "$LIMIT")
	if [ -f "$d/seconds" ]; then
		if grep -q '^Failures:' "$d/check.log"; then res=fail
		elif grep -q '^Not run:' "$d/check.log"; then res=notrun
		elif grep -q '^Passed all 1 tests' "$d/check.log"; then res=pass
		else res=error
		fi
		if [ "$res" = fail ] && [ -n "$KNOWN" ] && grep -q "^$t[[:blank:]]" "$KNOWN"; then
			res=known
		fi
	elif [ "$rc" = 124 ] || [ "$rc" = 137 ]; then res=timeout
	elif grep -aq XFSTESTS_START "$d/console.log"; then res=crash; secs=-
	else res=error; secs=-
	fi
	printf '%-8s %5s %s%s\n' "$res" "$secs" "$t" "$bug" | tee -a "$OUT/summary.tmp"
}
export -f run_one
ACCEL="${QEMU_ACCEL[*]}"
export ROOT OUT WORK SIZE LIMIT BZIMAGE PROGRAMS BUILD KO ACCEL
KNOWN=${TRU64:+$ROOT/tests/xfstests-known-tru64.txt}
export KNOWN DISK_LIST SLICE LOG_SIZE ATOMIC OVERLAY TRU64

{
	echo "commit $(git describe --always --dirty --abbrev=12)"
	echo "kernel $BZIMAGE"
	echo "module $KO $(sha256sum < "$KO" | cut -c1-16)"
	echo "tools $TOOLS $(sha256sum < "$TOOLS/fsck/fsck_advfs" | cut -c1-16)"
	echo "accel $QEMU_ACCEL_NAME, $JOBS at a time, limit $LIMIT s"
	echo "disks${DISK_LIST:- image files}"
	echo "xfstests $(git -C "$XFSTESTS_DIR" describe --always 2>/dev/null)"
} > "$OUT/run.txt"

echo "Running ${#TESTS[@]} tests, $JOBS at a time, results in $OUT"
printf '%s\n' "${TESTS[@]}" | xargs -P "$JOBS" --process-slot-var=SLOT -I{} bash -c 'run_one {}'
sort -k3 "$OUT/summary.tmp" > "$OUT/summary.txt"
rm -f "$OUT/summary.tmp"
echo "== $(basename "$BUILD"), $(basename "$KO")"
awk '{ n[$1]++ } END { for (r in n) print n[r], r }' "$OUT/summary.txt" | sort -rn
if [ -n "$KNOWN" ] && awk '$1 == "pass" { print $3 }' "$OUT/summary.txt" |
    grep -wFf - "$KNOWN" > "$OUT/known-pass.txt"; then
	echo "Known to fail, but passed:"
	cat "$OUT/known-pass.txt"
else
	rm -f "$OUT/known-pass.txt"
fi
if grep -q ' !$' "$OUT/summary.txt"; then
	echo "Kernel bug reports in:"
	grep ' !$' "$OUT/summary.txt"
fi
! grep -qE '^(fail|crash|timeout|error)| !$' "$OUT/summary.txt"
