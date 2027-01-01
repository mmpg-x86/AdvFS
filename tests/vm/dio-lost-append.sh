#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A direct write that ends at the end of the file, in the middle of a block, also
# writes zeros behind it. They take long, and a second write begins at the end
# meanwhile. Its data have to stay. Only the first process has a limit for its
# writes, so the second one would overtake the zeros. See dio-eof.sh, which looks
# at the time that they take.
# For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/dio-lost-append.sh
DEV=/dev/vdb M=/mnt/scratch G=/sys/fs/cgroup
fail() { echo "FAIL: $*"; exit 1; }
mountpoint -q $G || mount -t cgroup2 none $G || fail cgroup2
grep -q cgroup2 /proc/mounts || fail "no cgroup2"
echo +io > $G/cgroup.subtree_control || fail "no io controller"
mkdir -p $G/first
mkfs.advfs $DEV > /dev/null 2>&1 || fail mkfs
mount -t advfs $DEV $M || fail mount
cat > /tmp/w.py <<'P'
import ctypes, mmap, os, struct, sys, time
libc = ctypes.CDLL(None, use_errno=True)
def call(nr, *a):
    r = libc.syscall(ctypes.c_long(nr), *a)
    if r < 0:
        sys.exit('syscall %d: %s' % (nr, os.strerror(ctypes.get_errno())))
    return r
path = '/mnt/scratch/f'
def group(g):
    with open('/sys/fs/cgroup/%scgroup.procs' % g, 'w') as f:
        f.write(str(os.getpid()))
def buf(b):
    m = mmap.mmap(-1, 512)
    m[:] = bytes([b]) * 512
    return m
fd = os.open(path, os.O_RDWR | os.O_DIRECT)
os.pwritev(fd, [buf(1)], 0)
m2, m3 = buf(2), buf(3)
ctx = ctypes.c_ulong()
# io_setup, and io_submit and io_getevents below
call(206, 4, ctypes.byref(ctx))
addr = ctypes.addressof(ctypes.c_char.from_buffer(m2))
cb = ctypes.create_string_buffer(struct.pack('<QIIHhIQQqQII', 0, 0, 0, 1, 0, fd, addr, 512, 4096, 0, 0, 0))
lst = ctypes.c_void_p(ctypes.addressof(cb))
group('first/')
t = time.monotonic()
call(209, ctx, 1, ctypes.byref(lst))
t1 = time.monotonic()
group('')
n = os.pwritev(fd, [m3], 4608)
t2 = time.monotonic()
ev = ctypes.create_string_buffer(32)
call(208, ctx, ctypes.c_long(1), ctypes.c_long(1), ev, None)
print('submitted after %.2f s, second write (%d bytes) done after %.2f s, first one after %.2f s: %d' %
      (t1 - t, n, t2 - t, time.monotonic() - t, struct.unpack('<QQqq', ev.raw)[2]))
P
bad=0
for i in 1 2 3; do
	rm -f $M/f; xfs_io -f -c "pwrite -q -S 1 0 4608" -c fsync $M/f; sync
	echo "$(lsblk -no MAJ:MIN $DEV | tr -d ' ') wiops=1" > $G/first/io.max || fail io.max
	python3 /tmp/w.py || fail "the writes"
	sync; echo 3 > /proc/sys/vm/drop_caches
	a=$(od -An -v -tx1 -j4096 -N512 $M/f | tr -d ' \n' | fold -w2 | sort | uniq -c | tr -s ' \n' ' ')
	b=$(od -An -v -tx1 -j4608 -N512 $M/f | tr -d ' \n' | fold -w2 | sort | uniq -c | tr -s ' \n' ' ')
	echo "size $(stat -c %s $M/f), first write:$a, second write:$b"
	[ "$b" = " 512 03 " ] || { echo "FAIL: the data of the second write are lost"; bad=1; }
	sleep 2
done
umount $M
fsck_advfs -n $DEV > /tmp/fsck.log 2>&1 || { cat /tmp/fsck.log; fail fsck; }
exit $bad
