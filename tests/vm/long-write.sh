#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A long write has got its blocks and waits for its data. Meanwhile a block that
# it only covers a part of gets good data, goes to the disk and leaves the page
# cache. The write must not clear these data. For scripts/qemu-xfstests.sh:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/long-write.sh
# MKFS_OPTIONS are for mkfs.advfs.
set -u
umount /mnt/test 2>/dev/null
cat > /tmp/long.py <<'P'
import ctypes, mmap, os, subprocess, sys, threading, time
libc = ctypes.CDLL(None, use_errno=True)
VDA, VDB, M, PG = '/dev/vda', '/dev/vdb', '/mnt/test', 8192
SRC = b'source data 123 ' * 4096                # 64 KB on the second disk
bad = 0

def run(*cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode:
        sys.exit('FAIL: %s: %s' % (' '.join(cmd), r.stdout))
    return r.stdout

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def drop():
    run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')

def held_write(fd, at, n, meanwhile):
    """Write n bytes from the second disk, which only gives them when meanwhile() is done"""
    with open('/dev/mapper/slow', 'rb') as d:
        src = mmap.mmap(d.fileno(), len(SRC), mmap.MAP_PRIVATE, mmap.PROT_READ)
    drop()
    run('dmsetup', 'suspend', '--nolockfs', 'slow')
    tid, done = [], []

    def write():
        tid.append(threading.get_native_id())
        done.append(os.pwrite(fd, memoryview(src)[:n], at))

    t = threading.Thread(target=write)
    t.start()
    for i in range(600):
        time.sleep(0.05)
        if tid and open('/proc/self/task/%d/stat' % tid[0]).read().rsplit(')', 1)[1].split()[0] == 'D':
            break
    else:
        fail('the write does not wait')
    meanwhile()
    drop()
    run('dmsetup', 'resume', 'slow')
    t.join()
    if done != [n]:
        fail('the write returned %s' % done)

def look(what, f, want):
    for when in 'cached', 'read again':
        with open(f, 'rb') as x:
            have = x.read()
        if have != want:
            at = next((i for i, (a, b) in enumerate(zip(have, want)) if a != b), min(len(have), len(want)))
            fail('%s, %s: %d bytes, not %d, different at %d: %s, not %s' % (what, when, len(have), len(want), at,
                 have[at:at + 16], want[at:at + 16]))
        drop()

def with_mmap(f, hole):
    """The end of the write is in a block that somebody else writes to with mmap, and syncs"""
    fd = os.open(f, os.O_RDWR | os.O_CREAT, 0o644)
    want = bytearray(20 * PG)
    if hole:
        os.ftruncate(fd, len(want))
    else:
        os.pwrite(fd, want, 0)
    os.fsync(fd)

    def store():
        with mmap.mmap(fd, PG, offset=5 * PG) as m:
            m[2000:2010] = b'with mmap '
            m.flush()

    held_write(fd, 4 * PG, PG + 100, store)
    want[4 * PG:5 * PG + 100] = SRC[:PG + 100]
    want[5 * PG + 2000:5 * PG + 2010] = b'with mmap '
    os.fsync(fd)
    os.close(fd)
    look('mmap in %s' % ('a hole' if hole else 'a block'), f, want)

with open(VDB, 'r+b') as d:
    d.write(SRC)
    os.fsync(d.fileno())
run('dmsetup', 'create', 'slow', input='0 %d linear %s 0\n' % (len(SRC) // 512, VDB))
run('sh', '-c', 'mkfs.advfs $MKFS_OPTIONS ' + VDA)
run('mount', '-t', 'advfs', *sys.argv[1:], VDA, M)
with_mmap(M + '/hole', True)
with_mmap(M + '/block', False)
run('umount', M)
print(run('fsck_advfs', '-n', VDA)[-300:])
print('%d failures' % bad)
sys.exit(bad != 0)
P
python3 -u /tmp/long.py
