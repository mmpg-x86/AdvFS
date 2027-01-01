#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Changes of a file that wait while swapon turns it into a swap file. The VFS has
# let them pass before that, and now they must not free its blocks: others
# would get them, and swap would write to their files. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/tru64-swap-race.sh
# A name without tru64 is for a volume in the other layout.
# kernel modules: dm-delay
set -u
umount /mnt/test 2>/dev/null
modprobe dm-delay || exit 1
cat > /tmp/swap.py <<'P'
import ctypes, errno, fcntl, mmap, os, struct, subprocess, sys, threading, time
libc = ctypes.CDLL(None, use_errno=True)
TRU64 = len(sys.argv) > 1
VDA, DEV, M = '/dev/vda', '/dev/mapper/slow', '/mnt/test'
KEEP, PUNCH, COLLAPSE, ZERO, INSERT = 1, 2, 8, 16, 32
MB = 1 << 20
SIZE, LEN = 128 * MB, 8 * MB
f = M + '/swap'
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def run(*cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode:
        sys.exit('FAIL: %s: %s' % (' '.join(cmd), r.stdout))
    return r.stdout

def delay(ms, how='reload'):
    """Writes take so long"""
    table = '0 %d delay %s 0 0 %s 0 %d\n' % (SIZE // 512, VDA, VDA, ms)
    if how == 'create':
        return run('dmsetup', 'create', 'slow', input=table)
    run('dmsetup', 'suspend', '--nolockfs', 'slow')
    run('dmsetup', 'load', 'slow', input=table)
    run('dmsetup', 'resume', 'slow')

def under_way():
    """Wait until a write is on its way"""
    for i in range(500):
        if int(run('dmsetup', 'status', 'slow').split()[4]):
            return
        time.sleep(0.01)
    sys.exit('FAIL: no write has begun')

def check(ret):
    if ret < 0:
        raise OSError(ctypes.get_errno(), '')

def fallocate(mode, off, n):
    check(libc.fallocate(fd, mode, ctypes.c_long(off), ctypes.c_long(n)))

def blocks():
    arg = bytearray(struct.pack('<QQIIII', 0, 1 << 60, 0, 0, 100, 0) + bytes(5600))
    fcntl.ioctl(fd, 0xC020660B, arg)
    return [struct.unpack_from('<QQQ', arg, 32 + 56 * i) for i in range(struct.unpack_from('<I', arg, 20)[0])]

def direct():
    page = mmap.mmap(-1, 4096)
    d = os.open(f, os.O_WRONLY | os.O_DIRECT)
    try:
        os.pwritev(d, [page], 2 * MB)
    finally:
        os.close(d)

def again():
    """As mkswap leaves it, with a page that fsync has to write"""
    head = bytearray(4096)
    struct.pack_into('<3I', head, 1024, 1, LEN // 4096 - 1, 0)
    head[4086:] = b'SWAPSPACE2'
    os.ftruncate(fd, 0)
    os.pwrite(fd, b'swap' * (LEN // 4), 0)
    os.fsync(fd)
    os.pwrite(fd, head, 0)

delay(0, 'create')
run('sh', '-c', 'mkfs.advfs %s ${MKFS_OPTIONS:-} %s' % ('-F -T' if TRU64 else '', DEV))
run('mount', '-t', 'advfs', '-o', 'tru64_write' if TRU64 else 'defaults', DEV, M)
fd = os.open(f, os.O_RDWR | os.O_CREAT, 0o600)
with open(M + '/other', 'wb') as x:
    x.write(bytes(65536))
other = os.open(M + '/other', os.O_RDONLY)
calls = {
    'punch': lambda: fallocate(PUNCH | KEEP, MB, MB),
    'zero range': lambda: fallocate(ZERO | KEEP, MB, MB),
    'allocate': lambda: fallocate(0, LEN, MB),
    'truncate': lambda: os.ftruncate(fd, MB),
    'write': lambda: os.pwrite(fd, b'x' * 4096, 2 * MB),
    'direct write': direct,
    'copy': lambda: os.copy_file_range(other, fd, 65536, 0, 2 * MB),
}
if not TRU64:
    calls['collapse'] = lambda: fallocate(COLLAPSE, MB, MB)
    calls['insert'] = lambda: fallocate(INSERT, MB, MB)
for name, call in calls.items():
    again()
    before, size = blocks(), os.fstat(fd).st_size
    delay(1500)
    res = {}
    def swapon():
        res['swapon'] = ctypes.get_errno() if libc.swapon(f.encode(), 0) else 0
        res['end'] = time.monotonic()
    t = threading.Thread(target=swapon)
    t.start()
    under_way()
    active = len(open('/proc/swaps').readlines()) > 1
    start = time.monotonic()
    try:
        call()
        e = 0
    except OSError as x:
        e = x.errno
    took = time.monotonic() - start
    t.join()
    delay(0)
    if active or took < 0.5:
        fail('%s: it did not wait for swapon (%.1f s)' % (name, took))
    if res['swapon']:
        fail('%s: swapon: %s' % (name, os.strerror(res['swapon'])))
        continue
    if e != errno.ETXTBSY:
        fail('%s of a swap file: %s' % (name, os.strerror(e)))
    if blocks() != before or os.fstat(fd).st_size != size:
        fail('%s: the swap file has other blocks or another size' % name)
    if libc.swapoff(f.encode()):
        sys.exit('FAIL: swapoff: %s' % os.strerror(ctypes.get_errno()))
    print('%s: %.1f s, %s' % (name, took, os.strerror(e)), flush=True)

os.close(fd)
os.close(other)
run('umount', M)
run('dmsetup', 'remove', 'slow')
if not TRU64:
    run('fsck_advfs', '-n', VDA)
print('%d failures' % bad)
sys.exit(bad != 0)
P
case $(cat /out/test 2>/dev/null) in *tru64*) set -- tru64;; *) set --;; esac
python3 -u /tmp/swap.py "$@"
