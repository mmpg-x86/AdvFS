#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The data of new blocks at the end of a file cannot be written, or the memory
# that has them fails before. They still have what another file has left there,
# and the file must never show that. What is written to the file later, and is
# good, must stay. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/failed-data.sh
# MKFS_OPTIONS are for mkfs.advfs. tru64-failed-data.sh is this file too, and uses
# volumes in the layout of Tru64.
set -u
umount /mnt/test 2>/dev/null
cat > /tmp/failed.py <<'P'
import ctypes, errno, fcntl, hashlib, mmap, os, signal, struct, subprocess, sys, threading, time
libc = ctypes.CDLL(None, use_errno=True)
TRU64 = len(sys.argv) > 1
MOUNT = ['mount', '-t', 'advfs', '-o', 'tru64_write' if TRU64 else 'defaults']
VDA, DEV, M, PG = '/dev/vda', '/dev/mapper/failed', '/mnt/test', 8192
OTHER, OWN = b'other file data ', b'mine '
USED = 100 << 20           # the file gets its blocks there
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def run(*cmd, **kw):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode:
        sys.exit('FAIL: %s: %s' % (' '.join(cmd), r.stdout))

size = int(subprocess.check_output(['blockdev', '--getsz', VDA]))

def switch(broken):
    """The disk, with sectors that cannot be written"""
    table, at = '', 0
    for a, n in sorted(broken):
        if a > at:
            table += '%d %d linear %s %d\n' % (at, a - at, VDA, at)
        table += '%d %d error\n' % (a, n)          # not flakey, which fails each flush
        at = a + n
    if at < size:
        table += '%d %d linear %s %d\n' % (at, size - at, VDA, at)
    if os.path.exists(DEV):
        run('dmsetup', 'suspend', '--nolockfs', 'failed')
        run('dmsetup', 'load', 'failed', input=table)
        run('dmsetup', 'resume', 'failed')
    else:
        run('dmsetup', 'create', 'failed', input=table)

def others(where):
    """All sectors but these"""
    out, at = [], 0
    for a, n in sorted(where) + [(size, 0)]:
        if a > at:
            out.append((at, a - at))
        at = a + n
    return out

def blocks(fd, start):
    """Where the file has its blocks from there on, without a sync"""
    arg = bytearray(struct.pack('<QQIIII', start, 1 << 60, 0, 0, 100, 0) + bytes(5600))
    fcntl.ioctl(fd, 0xC020660B, arg)
    out = []
    for i in range(struct.unpack_from('<I', arg, 20)[0]):
        logical, physical, length = struct.unpack_from('<QQQ', arg, 32 + 56 * i)
        skip = max(start - logical, 0)
        out.append(((physical + skip) // 512, (length - skip) // 512))
    return out

def try_fsync(fd):
    try:
        os.fsync(fd)
    except OSError as e:
        return e.errno
    return 0

f = M + '/file'
OLD, NEW, MORE = OWN * 5000, OWN * 60000, b'more ' * 7000

def remount():
    run('umount', M)
    run(*MOUNT, DEV, M)

class Want:
    """What the file must have. Where the data could not be written that is zeros, or the data after all: with a part
    of a page the rest of it can get to the disk later."""
    def __init__(self, data, gone):
        self.zeros, self.data = bytearray(data), bytearray(data)
        self.zeros[gone:] = bytes(len(data) - gone)

    def __len__(self):
        return len(self.zeros)

    def each(self, change):
        change(self.zeros)
        change(self.data)

    def cut(self, size):
        self.each(lambda x: x.__delitem__(slice(size, None)))

    def put(self, data, at, sure=True):
        def change(x):
            x.extend(bytes(max(at - len(x), 0)))
            x[at:at + len(data)] = data if sure or x is self.data else bytes(len(data))
        self.each(change)

def look(what, want, mode):
    with open(f, 'rb') as x:
        have = x.read()
    if OTHER in have:
        fail('%s: %d bytes, with old contents of the disk at %d' % (what, len(have), have.find(OTHER)))
    elif len(have) != len(want) or any(a != b and a != c for a, b, c in zip(have, want.zeros, want.data)):
        at = next((i for i, (a, b, c) in enumerate(zip(have, want.zeros, want.data)) if a != b and a != c),
                  min(len(have), len(want)))
        fail('%s: %d bytes, not %d, different at %d' % (what, len(have), len(want), at))
    if os.stat(f).st_mode & 0o777 != mode:
        fail('%s: mode %o, not %o' % (what, os.stat(f).st_mode & 0o777, mode))

def good(what, fd):
    e = try_fsync(fd)
    if e:
        fail('%s: fsync: %s' % (what, os.strerror(e)))

def put(fd, want, data, at, sure=True):
    os.pwrite(fd, data, at)
    want.put(data, at, sure)

def direct(fd, want, data, at):
    """With O_DIRECT, in whole blocks"""
    n = len(data) // PG * PG
    buf = mmap.mmap(-1, n)
    buf[:] = data[:n]
    fcntl.fcntl(fd, fcntl.F_SETFL, os.O_DIRECT)
    if os.pwritev(fd, [buf], at) != n:
        fail('short direct write')
    fcntl.fcntl(fd, fcntl.F_SETFL, 0)
    want.put(data[:n], at)

def held(fd, want, source, first, well):
    """A write has looked its blocks up, and waits for its data. Then the ones it is about to write get lost: they
    cannot be written, and leave the page cache. Or that has been so before, and now they are written well with mmap."""
    if well:
        try_fsync(fd)
        run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        # Not all is cleared, so that the write finds a block that is not good
        switch([])
    run('dmsetup', 'create', 'slow', input='0 %d linear %s 0\n' % (size, VDA))
    with open('/dev/mapper/slow', 'rb') as d:
        data = mmap.mmap(d.fileno(), PG + 100, mmap.MAP_PRIVATE, mmap.PROT_READ, offset=source * 512)
    run('dmsetup', 'suspend', '--nolockfs', 'slow')
    tid = []

    def write():
        tid.append(threading.get_native_id())
        if os.pwrite(fd, data, first + PG) != len(data):
            fail('short write')

    t = threading.Thread(target=write)
    t.start()
    state = ''
    for i in range(600):
        time.sleep(0.05)
        if tid:
            state = open('/proc/self/task/%d/stat' % tid[0]).read().rsplit(')', 1)[1].split()[0]
        if state == 'D':
            break
    else:
        fail('the write does not wait for its data')
    if well:
        with mmap.mmap(fd, PG, offset=first + 2 * PG) as m:
            m[2000:2010] = b'with mmap '
            m.flush()
    elif not libc.sync_file_range(fd, ctypes.c_long(first), ctypes.c_long(4 * PG), 7):
        fail('no error from sync_file_range')
    run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
    switch([])
    run('dmsetup', 'resume', 'slow')
    t.join()
    want.put(OLD[:PG + 100], first + PG)
    if well:
        want.put(b'with mmap ', first + 2 * PG + 2000)
    if OTHER in os.pread(fd, 1 << 20, 0):
        fail('held: a read has old contents of the disk')
    data.close()
    run('dmsetup', 'remove', 'slow')

def crash(fd, want):
    """The data get to the disk after all, but not the size. A direct write that syncs has to see to that."""
    # The first one stops at the data. The second one stores the inode, which is clean then.
    try_fsync(fd)
    try_fsync(fd)
    switch([])
    put(fd, want, NEW, len(OLD))
    libc.sync_file_range(fd, ctypes.c_long(0), ctypes.c_long(0), 7)
    synced(fd, want)

def synced(fd, want):
    """A direct write that syncs, to blocks that the file has had before. Then the disk is gone."""
    # So that the write needs no flush, and iomap can do without fsync
    dev = os.stat(DEV).st_rdev
    with open('/sys/dev/block/%d:%d/queue/write_cache' % (os.major(dev), os.minor(dev)), 'w') as x:
        x.write('write through')
    d = os.open(f, os.O_RDWR | os.O_DIRECT | os.O_DSYNC)
    buf = mmap.mmap(-1, PG)
    buf[:] = MORE[:PG]
    os.pwritev(d, [buf], PG)
    want.put(MORE[:PG], PG)
    switch([(0, size)])
    os.close(d)
    os.close(fd)
    run('umount', M)
    switch([])
    run(*MOUNT, DEV, M)

def disk():
    """What the device has, not what is in its page cache"""
    h, at = hashlib.md5(), 0
    d = os.open(VDA, os.O_RDONLY | os.O_DIRECT)
    buf = mmap.mmap(-1, 1 << 20)
    while n := os.preadv(d, [buf], at):
        h.update(buf[:n])
        at += n
    os.close(d)
    return h.hexdigest()

def frozen(name, fd):
    """fsync has something to store, and must wait until that is allowed"""
    run('fsfreeze', '-f', M)
    before, result = disk(), []
    t = threading.Thread(target=lambda: result.append(try_fsync(fd)))
    t.start()
    t.join(2)
    if result:
        fail('%s: fsync has returned %d on a frozen file system' % (name, result[0]))
    if disk() != before:
        fail(name + ': fsync has written to a frozen file system')
    run('fsfreeze', '-u', M)
    t.join()

def emergency():
    """A file that is open for writing gets blocks in a hole after an emergency remount"""
    run('sh', '-c', 'mkfs.advfs $MKFS_OPTIONS %s' % VDA)
    run('mount', '-t', 'advfs', VDA, M)
    fd = os.open(f, os.O_RDWR | os.O_CREAT, 0o644)
    os.ftruncate(fd, 20 * PG)
    os.pwrite(fd, OLD[:PG], 0)
    good('emergency', fd)
    with open('/proc/sysrq-trigger', 'w') as x:
        x.write('u')
    for i in range(100):
        if any(l.split()[1] == M and 'ro' in l.split()[3].split(',') for l in open('/proc/mounts')):
            break
        time.sleep(0.1)
    else:
        fail('emergency: the volume is not read-only')
    try:
        os.pwrite(fd, OLD[:PG], 10 * PG)
    except OSError as e:
        print('emergency: write: %s' % e, flush=True)
    else:
        for i in range(3):
            if try_fsync(fd) != errno.EIO:
                fail('emergency: no error from fsync %d, but the block is lost' % i)
    os.close(fd)
    run('umount', M)
    print('emergency', flush=True)

def bad_memory(name, fd, first):
    """The memory of some pages fails before they are written. Their data are lost, and nothing else."""
    data = OLD + NEW
    run('dmesg', '-C')
    gone = first // 4096 * 4096, first // 4096 * 4096 + 5 * 4096, len(data) // 4096 * 4096
    for at in gone:
        pid = os.fork()                 # the page is dirty and mapped: the kernel kills who has it
        if not pid:
            with mmap.mmap(fd, min(4096, len(data) - at), prot=mmap.PROT_READ, offset=at) as m:
                m.madvise(100)          # MADV_HWPOISON
            os._exit(0)
        status = os.waitpid(pid, 0)[1]
        if status not in (0, signal.SIGBUS):
            fail('%s: madvise: %#x' % (name, status))
    r = subprocess.run(['dmesg'], stdout=subprocess.PIPE, text=True)
    n = r.stdout.count('recovery action for dirty LRU page: Recovered')
    if n != len(gone):
        fail('%s: the kernel has dropped %d of %d dirty pages' % (name, n, len(gone)))
    if OTHER in os.pread(fd, 1 << 20, 0):
        fail(name + ': a read has old contents of the disk')
    if try_fsync(fd) != errno.EIO:
        fail(name + ': no error from fsync')
    good(name, fd)
    os.close(fd)
    remount()
    want = Want(data, len(data))
    for at in gone:
        want.zeros[max(at, len(OLD)):at + 4096] = bytes(min(at + 4096, len(data)) - max(at, len(OLD)))
    look(name, want, 0o644)
    print('%s: %d bytes' % (name, len(want)), flush=True)
    run('umount', M)
    run('dmsetup', 'remove', 'failed')

def read_only(name, fd):
    """There are blocks that could not be cleared either. Nobody writes to the volume after a remount."""
    if try_fsync(fd) != errno.EIO:
        fail(name + ': no error from fsync')
    ro = os.open(f, os.O_RDONLY)
    os.close(fd)
    run('mount', '-o', 'remount,ro', M)
    switch([])
    before = disk()
    os.pread(ro, 1 << 20, 0)
    try_fsync(ro)                       # this one only tells of the old error
    try_fsync(ro)
    run('sync')
    if disk() != before:
        fail(name + ': fsync has written to a read-only volume')
    os.close(ro)
    run('umount', M)
    if TRU64 and disk() != before:      # ours gets an empty log with the unmount
        fail(name + ': the unmount has written to a read-only volume')
    run('dmsetup', 'remove', 'failed')
    print(name, flush=True)

def test(how, tail):
    """@tail: the block that has the old end in it fails too"""
    name = how + (', with the last block' if tail else '')
    # Every block has something of another file in it
    with open(VDA, 'r+b') as d:
        for i in range(0, USED, 1 << 20):
            d.write(OTHER * 65536)
        os.fsync(d.fileno())
    switch([])
    run('sh', '-c', 'mkfs.advfs %s $MKFS_OPTIONS %s' % ('-F -T' if TRU64 else '', DEV))
    run(*MOUNT, DEV, M)
    fd = os.open(f, os.O_RDWR | os.O_CREAT, 0o644)
    os.pwrite(fd, OLD, 0)
    os.fsync(fd)
    first = len(OLD) // PG * PG if tail else (len(OLD) + PG - 1) // PG * PG
    # The kernel may not split a large folio for one bad page, so that case gets small ones
    ends = [*range(4096 - len(OLD) % 4096, len(NEW), 4096)] if how == 'memory' else []
    for a, b in zip([0] + ends, ends + [len(NEW)]):
        os.pwrite(fd, NEW[a:b], len(OLD) + a)
    where = blocks(fd, first)
    if not where or max(a + n for a, n in where) * 512 > USED:
        sys.exit('FAIL: the new blocks of the file: %s' % where)
    if how == 'memory':
        bad_memory(name, fd, first)
        return
    switch(where)
    if how in ('held', 'held, then good', 'synced direct'):
        gone = Want(OLD + NEW, len(OLD))
        if how == 'synced direct':
            crash(fd, gone)
        else:
            held(fd, gone, blocks(fd, 0)[0][0], (len(OLD) + PG - 1) // PG * PG, how != 'held')
            try_fsync(fd)
            good(name, fd)
            os.close(fd)
            remount()
        look(name, gone, 0o644)
        print('%s: %d bytes' % (name, len(gone)), flush=True)
        run('umount', M)
        run('dmsetup', 'remove', 'failed')
        return
    if how == 'read-only':
        read_only(name, fd)
        return
    if how == 'sync':
        run('sh', '-c', 'sync; true')
    if try_fsync(fd) != errno.EIO:
        fail(name + ': no error from fsync')
    # All that was written together can have failed
    want = Want(OLD + NEW, len(OLD))
    mode = 0o600
    if how in ('metadata', 'metadata, synced direct'):
        # The disk is well again, but the inode cannot be read to store the size. The next fsync has to do that.
        run('fsfreeze', '-f', M)            # so that nothing is left for the log, and the inode can leave the memory
        run('fsfreeze', '-u', M)
        for i in range(4):
            run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        switch(others(where))
        for i in range(3):                  # the first one can stop at the old error of the data
            if try_fsync(fd) != errno.EIO:
                fail('%s: no error from fsync %d without the inode' % (name, i))
        switch([])
        if how == 'metadata':
            if not TRU64:
                frozen(name, fd)
            good(name, fd)
            os.close(fd)
            remount()
        else:
            synced(fd, want)
        look(name, want, 0o644)
        print('%s: %d bytes' % (name, len(want)), flush=True)
        run('umount', M)
        run('dmsetup', 'remove', 'failed')
        return
    if how == 'still broken':
        # All that can be stored is, and nobody is told that it is all
        os.fchmod(fd, mode)
        put(fd, want, MORE, len(want))
        put(fd, want, b'good', 100)
        for i in range(3):
            if try_fsync(fd) != errno.EIO:
                fail('%s: no error from fsync %d' % (name, i))
        os.close(fd)
        run('umount', M)
        switch([])
        run(*MOUNT, DEV, M)
        # It can have cleared some blocks in front of the first bad one
        size = os.stat(f).st_size
        if not len(OLD) <= size <= max(first, len(OLD)):
            fail('%s: %d bytes' % (name, size))
        want.cut(size)
        look(name, want, mode)
        fd = os.open(f, os.O_RDWR)
    elif how == 'late':
        # It gets well after another try has failed. That has a part in a bad block.
        put(fd, want, MORE, len(want), sure=False)
        if try_fsync(fd) != errno.EIO:
            fail(name + ': no error from the second fsync')
        os.fchmod(fd, mode)
        switch([])
        good(name, fd)
    else:
        switch([])
        if how in ('evicted', 'evicted append', 'evicted inside'):
            run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
            if OTHER in os.pread(fd, 1 << 20, 0):
                fail(name + ': a read has old contents of the disk')
        if how == 'closed':
            os.close(fd)
            run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
            fd = os.open(f, os.O_RDWR)
            # The inode can have been dropped, as it was stored last
            size = os.fstat(fd).st_size
            if len(OLD) <= size <= max(first, len(OLD)):
                want.cut(size)
        if how in ('append', 'evicted append', 'sync'):
            put(fd, want, MORE, len(want))
        elif how == 'gap':
            put(fd, want, MORE, len(want) + 50001)
        elif how == 'direct':
            direct(fd, want, MORE, (len(want) + PG - 1) // PG * PG - PG)
        elif how in ('inside', 'evicted inside'):
            put(fd, want, b'good', 100)
            # A part of a block that failed
            put(fd, want, b'also good', first + 3 * PG + 77)
        elif how == 'again':
            put(fd, want, NEW, len(OLD))
        elif how == 'shorter':
            os.ftruncate(fd, first + 5 * PG + 1000)
            os.ftruncate(fd, first + 9 * PG)
            want.cut(first + 5 * PG + 1000)
            want.put(b'', first + 9 * PG)
        elif how == 'old size':
            # A part of the last block is behind the end then, and that must not keep fsync from working
            os.ftruncate(fd, len(OLD))
            want.cut(len(OLD))
            good(name + ', first', fd)
        elif how == 'holes':
            # In the blocks that failed. One of the holes gets new ones.
            for op, at, n in (0x3, first + 2 * PG + 5, 3 * PG), (0x3, first + 7 * PG, PG), (0x10, first + 9 * PG + 7, 2 * PG):
                if libc.fallocate(fd, op, ctypes.c_long(at), ctypes.c_long(n)):
                    fail('%s: %s' % (name, os.strerror(ctypes.get_errno())))
                want.each(lambda x: x.__setitem__(slice(at, at + n), bytes(n)))
            put(fd, want, b'good', first + 7 * PG + 3000)
        elif how == 'moved':
            # The blocks that failed are 10 pages further up then
            fcntl.fcntl(fd, fcntl.F_SETFL, 0)
            r = libc.fallocate(fd, 0x20, ctypes.c_long(PG), ctypes.c_long(10 * PG))
            if r:
                fail(name + ': insert: ' + os.strerror(ctypes.get_errno()))
            want.each(lambda x: x.__setitem__(slice(PG, PG), bytes(10 * PG)))
        os.fchmod(fd, mode)
        good(name, fd)
    if how == 'still broken':
        put(fd, want, MORE, len(want))
        good(name, fd)
    os.close(fd)
    remount()
    look(name, want, mode)
    print('%s: %d bytes' % (name, len(want)), flush=True)
    # And as if nothing had been
    with open(f, 'r+b') as x:
        x.truncate(len(OLD))
        x.seek(len(OLD))
        x.write(OWN * 9000)
        x.flush()
        good(name + ', new data', x.fileno())
    remount()
    want.cut(len(OLD))
    want.put(OWN * 9000, len(OLD))
    look(name + ', new data', want, mode)
    run('umount', M)
    r = subprocess.run(['python3', '/images/check.py', DEV] if TRU64 else ['fsck_advfs', '-n', DEV],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        fail('%s: fsck: %s' % (name, r.stdout[-500:]))
    run('dmsetup', 'remove', 'failed')

for how in ('fsync', 'sync', 'append', 'gap', 'direct', 'inside', 'again', 'evicted', 'evicted append', 'evicted inside',
            'closed', 'shorter', 'old size', 'holes', 'held', 'held, then good',
            'synced direct', 'moved', 'late', 'still broken', 'read-only', 'metadata', 'metadata, synced direct',
            'memory'):
    if TRU64 and how == 'moved':
        continue             # they have no way to do that
    for tail in False, True:
        test(how, tail)
if not TRU64:
    emergency()
print('%d failures' % bad)
sys.exit(bad != 0)
P
case $(cat /out/test) in *tru64*) [ -f /images/check.py ] || exit 77; set -- tru64;; *) set --;; esac
python3 -u /tmp/failed.py "$@"
