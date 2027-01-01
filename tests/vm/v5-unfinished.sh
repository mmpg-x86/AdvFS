#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Truncates and deletions on version 5 that a power cut has interrupted. A mount goes on
# with them in the background: it must not take long, the files are as after the
# truncate at once, and an unmount, a remount, a freeze or another power cut in the
# middle does no harm, nor does the removal of a volume. For scripts/qemu-xfstests.sh,
# which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-unfinished.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img V=
SLOW=/sys/module/advfs/parameters/finish_test
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=3g none $W || exit 1
cat > /tmp/files.py <<'P'
"""files.py make|cut|check|grow|... <mountpoint>: t0 and t1 are cut to a tenth, gone is
deleted. They have a piece for each block, so that this takes many transactions."""
import ctypes, errno, fcntl, os, sys, time
what, m = sys.argv[1:3]
bs = os.statvfs(m).f_bsize
N = {4096: 30000, 16384: 6000}.get(bs, 2000)
keep = N // 10 * 2 * bs - bs // 3      # in the middle of a block with data
def block(k, i):
    return bytes([1 + (i * 7 + k) % 255]) * bs
def check(fd, k, size):
    if os.fstat(fd).st_size != size:
        sys.exit(f"t{k} has {os.fstat(fd).st_size} bytes and not {size}")
    for i in range(0, keep // bs + 1):
        got = os.pread(fd, bs, i * bs)
        want = (bytes(bs) if i % 2 == 0 else block(k, i))
        if i == keep // bs:
            want = want[:keep % bs].ljust(min(bs, size - i * bs), b"\0")
        if got != want:
            sys.exit(f"t{k}: block {i} is wrong")
libc = ctypes.CDLL(None, use_errno=True)
if what == "handle":        # of gone, for stale
    h, mnt = ctypes.create_string_buffer(b"\x80" + bytes(3), 136), ctypes.c_int()
    if libc.name_to_handle_at(-100, f"{m}/gone".encode(), h, ctypes.byref(mnt), 0):
        sys.exit(f"no handle: {os.strerror(ctypes.get_errno())}")
    open("/tmp/handle", "wb").write(h.raw)
elif what == "stale":       # nobody can open it while it is deleted
    h = ctypes.create_string_buffer(open("/tmp/handle", "rb").read(), 136)
    fd = libc.open_by_handle_at(os.open(m, 0), h, os.O_RDONLY)
    if fd >= 0 or ctypes.get_errno() != errno.ESTALE:
        sys.exit(f"open_by_handle_at: {fd}, {os.strerror(ctypes.get_errno())}")
elif what == "make":
    for k, name in enumerate(("t0", "t1", "gone")):
        fd = os.open(f"{m}/{name}", os.O_CREAT | os.O_WRONLY)
        for i in range(1, 2 * N, 2):
            os.pwrite(fd, block(k, i), i * bs)
        os.close(fd)
elif what == "cut":
    full = [os.stat(f"{m}/t{k}").st_blocks for k in (0, 1)]
    for k in range(3):
        if os.fork() == 0:
            try:
                if k < 2:
                    os.truncate(f"{m}/t{k}", keep)
                else:
                    os.unlink(f"{m}/gone")
            except OSError as e:
                os._exit(e.errno)
            os._exit(0)
    root = os.open(m, 0)
    # Until all three have begun. A truncate shows the new size before the journal has
    # it, but the blocks are only gone with the first transaction.
    while True:
        try:
            if os.path.exists(f"{m}/gone") or any(
                os.stat(f"{m}/t{k}").st_blocks >= full[k] for k in (0, 1)):
                continue
        except OSError:
            pass
        break
    time.sleep(float(sys.argv[3]))
    fcntl.ioctl(root, 0x8004587D, b"\1\0\0\0")
elif what == "short":       # t0 and t1 without a power cut
    for k in (0, 1):
        os.truncate(f"{m}/t{k}", keep)
elif what == "delete":      # gone, and the power goes when it has no name
    root = os.open(m, 0)
    if os.fork() == 0:
        os.unlink(f"{m}/gone")
        os._exit(0)
    while os.path.exists(f"{m}/gone"):
        pass
    fcntl.ioctl(root, 0x8004587D, b"\1\0\0\0")
    os.wait()
elif what == "one":         # only t1
    check(os.open(f"{m}/t1", os.O_RDONLY), 1, keep)
elif what == "check":
    if os.path.exists(f"{m}/gone"):
        sys.exit("gone is there")
    for k in (0, 1):
        check(os.open(f"{m}/t{k}", os.O_RDONLY), k, keep)
elif what == "grow":        # what was behind the end must not come back
    size = 2 * N * bs
    fd = os.open(f"{m}/t0", os.O_RDWR)
    os.pwrite(fd, b"end", size - 3)
    check(fd, 0, size)
    for i in range(keep // bs + 1, 2 * N - 1, 97):
        if os.pread(fd, bs, i * bs).strip(b"\0"):
            sys.exit(f"old data in block {i}")
    if os.pread(fd, bs, size - bs) != b"end".rjust(bs, b"\0"):
        sys.exit("the last block is wrong")
P
cat > /tmp/damage.py <<'P'
"""damage.py <image> <file>...: the blocks of the trees of these files get wrong"""
import struct, sys
files, n = [int(x) for x in sys.argv[2:]], 0
with open(sys.argv[1], "r+b") as f:
    f.seek(131072 + 64)
    size = struct.unpack("<I", f.read(4))[0]
    f.seek(0, 2)
    for at in range(262144, f.tell(), size):
        f.seek(at)
        h = f.read(192)
        if h[:4] == b"AV5T" and struct.unpack_from("<Q", h, 32)[0] in files:
            f.seek(at + 300)
            f.write(b"damage")
            n += 1
print(n)
sys.exit(not n)
P
cat > /tmp/volume.py <<'P'
"""volume.py <mountpoint> add <device> | remove <number>"""
import fcntl, os, struct, sys
m, what, vol = sys.argv[1:]
add = what == "add"
fcntl.ioctl(os.open(m, 0), 1 << 30 | 264 << 16 | ord("A") << 8 | (1 if add else 2),
            struct.pack("256sII", vol.encode() if add else b"", 0 if add else int(vol), 0))
P

bad=0
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
mnt() { mount -t advfs -o "experimental${1:+,$1}" "$V" $M 2>/tmp/err; }
check() {
	command -v v5check >/dev/null || return 0
	v5check $I > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return 0; }
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}
# mkfs <KiB of a block> [MiB]: V is a device with a new filesystem
mkfs() {
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	truncate -s "${2:-600}m" $I
	/opt/advfs/mkfs_advfs -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}
restore() { losetup -d "$V"; cp --sparse=always $W/$1 $I; V=$(losetup -f --show $I); }
slow() { echo "$1" > $SLOW; }
state() { dmesg | grep -c "$1"; }
# Until the kernel has said that it is finished
finished() {
	local i
	for ((i = 0; i < 600; i++)); do
		[ "$(state 'finished deleting')" = 0 ] || return 0
		sleep 0.2
	done
	return 1
}
# quick <seconds> <command>...
quick() {
	local begin=$SECONDS limit=$1; shift
	"$@" || return 1
	[ $((SECONDS - begin)) -le "$limit" ] || { fail "$* took $((SECONDS - begin)) s"; return 0; }
}
cut() { python3 -c "import fcntl, os
fcntl.ioctl(os.open('$M', 0), 0x8004587D, b'\1\0\0\0')"; }

all() {		# block size
	local free now files i
	mkfs "$1" 2000 || { fail "mkfs $1"; return; }
	mnt || { fail "$1: no mount"; return; }
	python3 /tmp/files.py make $M || fail "$1: make"
	python3 /tmp/files.py handle $M || fail "$1: handle"
	files="$(stat -c %i $M/t0) $(stat -c %i $M/gone)"
	umount $M
	cp --sparse=always $I $W/full.img
	for i in 0 0.05 0.3; do
		# Sometimes all of it is done before the cut
		for ((now = 0; now < 5; now++)); do
			restore full.img
			mnt
			# Earlier if that was too late
			python3 /tmp/files.py cut $M "$(python3 -c "print($i / 2 ** $now)")"
			sleep 0.5; umount $M
			cp --sparse=always $I $W/cut.img
			slow 100; dmesg -C
			mnt && umount $M
			[ "$(state 'in the background')" = 0 ] || break
		done
		[ $now -lt 5 ] || fail "$1 $i: nothing is left after the cut"
		restore cut.img

		# All of it in the mount or just after it
		dmesg -C; slow 0
		quick 10 mnt || { fail "$1 $i: no mount"; continue; }
		python3 /tmp/files.py check $M || fail "$1 $i: at once"
		finished || fail "$1 $i: not finished"
		python3 /tmp/files.py check $M || fail "$1 $i: later"
		umount $M
		check "$1 $i: at once"
		mnt; now=$(stat -f -c %f $M); umount $M
		[ $i = 0 ] && free=$now
		[ "$now" = "$free" ] || fail "$1 $i: $now blocks are free and not $free"

		# In the background, and always interrupted
		restore cut.img
		slow 100; dmesg -C
		quick 5 mnt || { fail "$1 $i: no slow mount"; continue; }
		[ "$(state 'in the background')" = 1 ] || fail "$1 $i: not in the background"
		python3 /tmp/files.py check $M || fail "$1 $i: in the background"
		python3 /tmp/files.py stale $M || fail "$1 $i: a handle"
		quick 5 umount $M
		check "$1 $i: unmount"
		quick 5 mnt || fail "$1 $i: no second mount"
		sleep 0.5
		if quick 5 fsfreeze -f $M; then
			quick 5 python3 /tmp/files.py check $M || fail "$1 $i: frozen"
			quick 5 fsfreeze -u $M || fail "$1 $i: thaw"
		else
			fail "$1 $i: freeze"
		fi
		cut; quick 5 umount $M
		quick 5 mnt || fail "$1 $i: no mount after another cut"
		python3 /tmp/files.py check $M || fail "$1 $i: after another cut"
		# Not possible while a file without a name is left
		slow 0; for ((now = 0; now < 100; now++)); do
			mount -o remount,ro $M 2>/dev/null && break
			sleep 0.2
		done
		[ $now -lt 100 ] || fail "$1 $i: no remount,ro"
		python3 /tmp/files.py check $M || fail "$1 $i: read-only"
		slow 20
		mount -o remount,rw $M || fail "$1 $i: no remount,rw"
		python3 /tmp/files.py grow $M || fail "$1 $i: a longer file"
		rm $M/t0 || fail "$1 $i: rm"
		slow 0
		finished || fail "$1 $i: not finished in the background"
		umount $M
		check "$1 $i: in the background"
	done
	damaged "$1" $files
	rm -f $W/full.img $W/cut.img
}
# The truncate of t0 and the deletion of gone cannot work, but that is no reason to refuse
# all the rest
damaged() {	# block size, files
	local ms i
	# A cut that has left something of all three, with small files that is not each one
	for ((i = 0; i < 20; i++)); do
		restore full.img
		slow 0
		mnt && python3 /tmp/files.py cut $M 0
		sleep 0.5; umount $M
		cp --sparse=always $I $W/cut.img
		dmesg -C
		mnt && finished
		umount $M
		[ "$(state 'finished deleting or truncating 3 files')" = 0 ] || break
	done
	[ $i -lt 20 ] || { fail "$1: no cut has left all three files"; return; }
	# With an empty journal, or that would repair what gets wrong
	restore cut.img
	slow 1000
	mnt && umount $M || fail "$1: no mount to empty the journal"
	cp --sparse=always $I $W/cut.img
	for ms in 0 20; do
		losetup -d "$V"; cp --sparse=always $W/cut.img $I
		python3 /tmp/damage.py $I "$2" "$3" > /dev/null || fail "$1: nothing to damage"
		V=$(losetup -f --show $I)
		slow $ms; dmesg -C
		quick 10 mnt || { fail "$1 $ms: no mount of a damaged file"; continue; }
		for ((i = 0; i < 100; i++)); do
			[ "$(state 'cannot be truncated')" = 0 ] ||
			    [ "$(state 'cannot be deleted')" = 0 ] || break
			sleep 0.2
		done
		[ $i -lt 100 ] || fail "$1 $ms: the errors are missing"
		slow 0
		echo new > $M/new || fail "$1 $ms: no new file"
		(echo more >> $M/t0) 2>/dev/null && fail "$1 $ms: t0 can be written"
		for ((i = 0; i < 100; i++)); do
			python3 /tmp/files.py one $M 2>/dev/null && break
			sleep 0.2
		done
		[ $i -lt 100 ] || fail "$1 $ms: t1"
		# A read-only mount must be possible with it, and without its name
		mount -o remount,ro $M || fail "$1 $ms: no remount,ro"
		mount -o remount,rw $M || fail "$1 $ms: no remount,rw"
		rm $M/t0 || fail "$1 $ms: rm"
		for ((i = 0; i < 100; i++)); do
			mount -o remount,ro $M 2>/dev/null && break
			sleep 0.2
		done
		[ $i -lt 100 ] || fail "$1 $ms: no remount,ro after rm"
		[ "$(cat $M/new)" = new ] || fail "$1 $ms: new"
		umount $M || fail "$1 $ms: umount"
		mnt || fail "$1 $ms: no second mount"
		umount $M
	done
}
# Remove a volume that has blocks of a file whose deletion goes on
removed() {	# block size
	local J=$W/two.img U i
	mkfs "$1" 1000 || { fail "$1: mkfs"; return; }
	truncate -s 1000m $J
	U=$(losetup -f --show $J)
	slow 0
	mnt && python3 /tmp/volume.py $M add "$U" || { fail "$1: no second volume"; return; }
	python3 /tmp/files.py make $M && python3 /tmp/files.py short $M || fail "$1: make for two"
	umount $M
	losetup -d "$U"
	cp --sparse=always $I $W/full.img; cp --sparse=always $J $W/full2.img
	for ((i = 0; i < 10; i++)); do
		# Sometimes all of it is deleted before the cut
		restore full.img
		cp --sparse=always $W/full2.img $J; U=$(losetup -f --show $J)
		slow 0
		mnt "volumes=$U" || { fail "$1: no mount with two"; return; }
		python3 /tmp/files.py delete $M
		umount $M
		slow 1000; dmesg -C
		mnt "volumes=$U" || { fail "$1: no mount with two after a cut"; return; }
		[ "$(state 'in the background')" = 0 ] || break
		umount $M; losetup -d "$U"
	done
	[ $i -lt 10 ] || { fail "$1: nothing is left for two volumes"; return; }
	python3 /tmp/volume.py $M remove 2 || fail "$1: a volume cannot be removed"
	[ "$(state 'finished deleting')" = 0 ] || fail "$1: it was too late for the test"
	python3 /tmp/files.py check $M || fail "$1: without the volume"
	losetup -d "$U"; rm -f $J
	slow 0
	finished || fail "$1: not finished without the volume"
	python3 /tmp/files.py check $M || fail "$1: finished without the volume"
	umount $M
	check "$1: without the volume"
	mnt || fail "$1: no mount without the volume"
	umount $M
	rm -f $W/full.img $W/full2.img
}
for b in ${V5_BLOCKS:-4 16 64}; do
	all "$b"
	removed "$b"
	echo "blocks of $b KiB: done"
done
dmesg | grep -E "WARNING|BUG|KASAN" && bad=$((bad + 1))
echo "$bad failures"
[ $bad = 0 ]
