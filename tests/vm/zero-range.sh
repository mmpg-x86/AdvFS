#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Data at the end of a file that are not on the disk yet are replaced with zeros or
# a hole. If that does not work, or the power fails meanwhile, the file must
# not show what another file has left in these blocks. For
# scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/zero-range.sh
# tru64-zero-range.sh is this file too, and uses volumes in the layout of Tru64.
# kernel modules: dm-log-writes dm-delay
set -u
umount /mnt/test 2>/dev/null
modprobe dm-delay || exit 1
cat > /tmp/zero.py <<'P'
import ctypes, fcntl, os, random, struct, subprocess, sys, threading, time
libc = ctypes.CDLL(None, use_errno=True)
TRU64 = len(sys.argv) > 1
OPTS = 'tru64_write' if TRU64 else 'defaults'
VDA, VDB, M = '/dev/vda', '/dev/vdb', '/mnt/test'
DEV, SLOW = '/dev/mapper/zero', '/dev/mapper/slow'
OTHER, OWN = b'other file data ', b'mine '
KEEP, ZERO, PUNCH = 1, 16, 2
SIZE, MARK, DISCARD = 128 << 20, 8, 4
START, LEN = 3 << 20, 20 << 20  # what is appended, behind some that is stored
f = M + '/file'
bad = 0
rnd = random.Random()

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def run(*cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode:
        sys.exit('FAIL: %s: %s' % (' '.join(cmd), r.stdout))

def fallocate(fd, mode, off, n):
    if libc.fallocate(fd, mode, ctypes.c_long(off), ctypes.c_long(n)):
        return ctypes.get_errno()
    return 0

def begin(table):
    """A new volume, where all free blocks have something of another file"""
    with open(VDA, 'r+b') as d:
        for i in range(SIZE >> 20):
            d.write(OTHER * 65536)
        os.fsync(d.fileno())
    run('dmsetup', 'create', 'slow', input='0 %d linear %s 0\n' % (SIZE // 512, VDA))
    run('dmsetup', 'create', 'zero', input='0 %d linear %s 0\n' % (SIZE // 512, VDA))
    run('sh', '-c', 'mkfs.advfs %s $MKFS_OPTIONS %s' % ('-F -T' if TRU64 else '', DEV))
    run('dmsetup', 'remove', 'zero')
    run('dmsetup', 'create', 'zero', input=table)
    run('mount', '-t', 'advfs', '-o', OPTS, DEV, M)
    fd = os.open(f, os.O_RDWR | os.O_CREAT, 0o644)
    os.pwrite(fd, OWN * (START // 5), 0)
    os.fsync(fd)
    return fd

def append(fd):
    os.pwrite(fd, OWN * ((START + LEN) // 5 - START // 5), START // 5 * 5)

def old(what):
    """Has the file something that was there before it?"""
    with open(f, 'rb') as x:
        have = x.read()
    at = have.find(OTHER)
    if at >= 0:
        fail('%s: %d bytes, with old contents of the disk at %d' % (what, len(have), at))
    return at >= 0

def switch(table, dev='zero'):
    run('dmsetup', 'suspend', '--nolockfs', dev)
    run('dmsetup', 'load', dev, input=table)
    run('dmsetup', 'resume', dev)

def blocks(fd, start, size):
    """Where the file has its blocks in this range, in sectors, without a sync"""
    arg = bytearray(struct.pack('<QQIIII', start, size, 0, 0, 100, 0) + bytes(5600))
    fcntl.ioctl(fd, 0xC020660B, arg)
    out = []
    for i in range(struct.unpack_from('<I', arg, 20)[0]):
        logical, physical, length = struct.unpack_from('<QQQ', arg, 32 + 56 * i)
        skip = max(start - logical, 0)
        out.append(((physical + skip) // 512, min(length - skip, start + size - logical - skip) // 512))
    return sorted(out)

def error(mode, name):
    """Blocks in the middle of the range cannot be written. Its ends are in folios that reach out of it."""
    good = '0 %d linear %s 0\n' % (SIZE // 512, VDA)
    fd = begin(good)
    append(fd)
    table, at = '', 0
    for a, n in blocks(fd, START + (8 << 20), 4 << 20):
        table += '%d %d linear %s %d\n%d %d error\n' % (at, a - at, VDA, at, a, n)
        at = a + n
    switch(table + '%d %d linear %s %d\n' % (at, SIZE // 512 - at, VDA, at))
    e = fallocate(fd, mode, START + 65536, LEN - (1 << 20))
    switch(good)
    old(name + ', with an error')
    try:
        os.fsync(fd)
    except OSError:
        pass
    os.close(fd)
    run('umount', M)
    run('mount', '-t', 'advfs', '-o', OPTS, DEV, M)
    old(name + ', with an error, after a remount')
    run('umount', M)
    run('dmsetup', 'remove', 'zero')
    run('dmsetup', 'remove', 'slow')
    print('%s, with an error: %s' % (name, os.strerror(e)), flush=True)
    if not e:
        fail(name + ': no error')

def recorded():
    with open(VDB, 'rb') as x:
        magic, version, count, sector = struct.unpack('<QQQI', x.read(28))
        assert magic == 0x6a736677736872
        x.seek(sector)
        for i in range(count):
            at, n, flags, size = struct.unpack('<4Q', x.read(32))
            name = x.read(sector - 32)
            if flags & MARK:
                yield flags, 0, name[:size]
            else:
                yield flags, at * sector, b'' if flags & DISCARD else x.read(n * sector)

def crash(mode, name):
    """
    The power fails while somebody else stores the inode all the time. The disk takes long
    for blocks in the middle of the range, so that it happens while they are cleared. What is
    at the ends is written before that, and must not wait.
    """
    fd = begin('0 %d log-writes %s %s\n' % (SIZE // 512, SLOW, VDB))
    with open(VDA, 'rb') as d:
        img = bytearray(d.read(SIZE))
    # What was written until here is in img already, that does no harm
    run('dmsetup', 'message', 'zero', '0', 'mark', 'begin')
    append(fd)
    table, at = '', 0
    for a, n in blocks(fd, START + (4 << 20), LEN - (8 << 20)):
        if a > at:
            table += '%d %d linear %s %d\n' % (at, a - at, VDA, at)
        table += '%d %d delay %s %d 0 %s %d 200\n' % (a, n, VDA, a, VDA, a)
        at = a + n
    switch(table + '%d %d linear %s %d\n' % (at, SIZE // 512 - at, VDA, at), 'slow')
    over = threading.Event()
    other = os.open(M + '/other', os.O_RDWR | os.O_CREAT)
    def sync():
        time.sleep(0.02)        # or it writes the data before fallocate has begun
        while not over.is_set():
            os.fchmod(other, 0o600 + rnd.randrange(64))
            libc.syncfs(other)
            time.sleep(0.002)
    t = threading.Thread(target=sync)
    t.start()
    e = fallocate(fd, mode, START + 65536, LEN - (1 << 20))
    over.set()
    t.join()
    run('dmsetup', 'message', 'zero', '0', 'mark', 'end')
    os.close(other)
    os.close(fd)
    run('umount', M)
    run('dmsetup', 'remove', 'zero')
    run('dmsetup', 'remove', 'slow')
    if e:
        fail('%s: %s' % (name, os.strerror(e)))
    log = list(recorded())
    first = next(i for i, x in enumerate(log) if x[0] & MARK and x[2] == b'begin')
    last = next(i for i, x in enumerate(log) if x[0] & MARK and x[2] == b'end')
    stops = set(range(first, last + 1))
    if len(stops) > 40:
        stops = set(rnd.sample(sorted(stops), 40))
    n = 0
    for i, (flags, off, data) in enumerate(log[:last + 1]):
        if i in stops:
            with open(VDA, 'r+b') as d:
                d.write(img)
                os.fsync(d.fileno())
            run('mount', '-t', 'advfs', '-o', OPTS, VDA, M)
            n += old('%s, crash after write %d of %d' % (name, i - first, last - first))
            run('umount', M)
            if n > 3:
                break
        if not flags & MARK:
            img[off:off + len(data)] = data
    print('%s: %d writes, %d crashes' % (name, last - first, len(stops)), flush=True)

for mode, name in (ZERO | KEEP, 'zero'), (PUNCH | KEEP, 'punch'):
    error(mode, name)
    crash(mode, name)
print('%d failures' % bad)
sys.exit(bad != 0)
P
case $(cat /out/test 2>/dev/null) in *tru64*) set -- tru64;; *) set --;; esac
python3 -u /tmp/zero.py "$@"
