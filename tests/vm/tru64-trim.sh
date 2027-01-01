#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# FITRIM on a Tru64 volume: free blocks are discarded and no others, also while
# files are written and deleted, on a volume that is almost full, and before a
# crash. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/tru64-trim.sh
set -u
umount /mnt/test 2>/dev/null
cat > /tmp/trim.py <<'P'
import errno, fcntl, os, random, struct, subprocess, sys, threading, time
DEV, M = '/dev/vda', '/mnt/test'
MB, PG = 1 << 20, 8192
FITRIM = 0xC0185879
ALL = (1 << 64) - 1
bad = 0
rnd = random.Random(11)

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def call(*cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')

def run(*cmd):
    r = call(*cmd)
    if r.returncode:
        sys.exit('FAIL: %s: %s\n%s' % (' '.join(cmd), r.stdout, call('dmesg').stdout[-1500:]))

def mount(how='tru64_write'):
    run('mount', '-t', 'advfs', '-o', how, DEV, M)

def mkfs():
    run('blkdiscard', '-q', '-f', DEV)
    run('sh', '-c', 'mkfs.advfs -F -T $MKFS_OPTIONS ' + DEV)
    mount()

def fsck(what):
    r = call('fsck_advfs', '-n', DEV)
    if r.returncode:
        fail('%s: fsck: %s' % (what, r.stdout[-500:]))

def trim(start=0, length=ALL, least=0):
    """How many bytes were discarded, or the error"""
    fd = os.open(M, os.O_RDONLY)
    arg = bytearray(struct.pack('<QQQ', start, length, least))
    try:
        fcntl.ioctl(fd, FITRIM, arg)
        return struct.unpack('<QQQ', arg)[1]
    except OSError as e:
        return errno.errorcode[e.errno]
    finally:
        os.close(fd)

def put(name, data):
    fd = os.open(M + '/' + name, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
    try:
        at = 0
        while at < len(data):
            at += os.write(fd, data[at:])
        os.fsync(fd)
    finally:
        os.close(fd)

def read(name):
    with open(M + '/' + name, 'rb') as f:
        return f.read()

def drop():
    with open('/proc/sys/vm/drop_caches', 'w') as f:
        f.write('3')

def marked(tag, pages):
    """Each page says whose it is"""
    return b''.join((b'%s %d ' % (tag, i)).ljust(64, b'.') * (PG // 64) for i in range(pages))

def count(tag):
    """In how many pages of the volume is that?"""
    n = 0
    fd = os.open(DEV, os.O_RDONLY)
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    while True:
        buf = os.read(fd, 4 * MB)
        if not buf:
            break
        n += sum(buf.startswith(tag + b' ', i) for i in range(0, len(buf), PG))
    os.close(fd)
    return n

def shut_down(mode):
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587d, struct.pack('I', mode))
    os.close(fd)

def contents():
    mkfs()
    want = {}
    for i in range(60):
        want['keep%d' % i] = marked(b'KEEP', rnd.randrange(1, 40))
        put('keep%d' % i, want['keep%d' % i])
        put('gone%d' % i, marked(b'GONE', rnd.randrange(1, 40)))
    kept = count(b'KEEP')
    for i in range(60):
        os.unlink(M + '/gone%d' % i)
    os.sync()
    if not count(b'GONE'):
        fail('the deleted files are not on the volume, so this test shows nothing')
    st = os.statvfs(M)
    free = st.f_bfree * st.f_frsize
    for args, name in (((0, PG - 1), 'EINVAL'), ((1 << 60, ALL), 'EINVAL')):
        if trim(*args) != name:
            fail('trim%s: %s and not %s' % (args, trim(*args), name))
    if trim(0, ALL, 1 << 50) != 0 or trim(0, ALL, ALL) != 0:
        fail('a run was found that is longer than the volume')
    size = os.stat(DEV).st_size or int(open('/sys/block/vda/size').read()) * 512
    parts = [trim(at, 16 * MB) for at in range(0, size // PG * PG, 16 * MB)]
    if sum(parts) != free:
        fail('%d bytes are free, and %d were discarded in parts' % (free, sum(parts)))
    n = trim()
    if n != free:
        fail('%d bytes are free, and %d were discarded' % (free, n))
    if not 0 < trim(0, ALL, 4 * MB) <= free:
        fail('no long run')
    # Each discard takes up to 128 MB, which splits no run
    runs = [trim(0, ALL, k * 32 * MB) for k in range(1, size // (32 * MB) + 1)]
    longest = max((k for k, n in enumerate(runs, 1) if n), default=0) * 32 * MB
    if size > 400 * MB and longest < 160 * MB or any(n and n < k * 32 * MB for k, n in enumerate(runs, 1)):
        fail('runs of 32 MB and more: %s' % runs)
    if count(b'GONE'):
        fail('%d pages of deleted files are still there' % count(b'GONE'))
    if count(b'KEEP') != kept:
        fail('%d of %d pages with data are left' % (count(b'KEEP'), kept))
    drop()
    for n in want:
        if read(n) != want[n]:
            fail('other contents of ' + n)
    pid = os.fork()
    if not pid:
        os.setuid(1234)
        os._exit(trim() != 'EPERM')
    if os.waitpid(pid, 0)[1]:
        fail('a user can do that')
    run('mount', '-o', 'remount,ro', M)
    if trim() != 'EROFS':
        fail('read-only: %s' % trim())
    run('umount', M)
    fsck('contents')
    mount('ro')
    for n in want:
        if read(n) != want[n]:
            fail('other contents of %s after a new mount' % n)
    run('umount', M)
    print('contents', flush=True)

def busy(crash):
    """Others write, delete and read meanwhile"""
    mkfs()
    stop, safe, trims = threading.Event(), {}, []
    def worker(k):
        r = random.Random(k)
        mine = {}
        try:
            while not stop.is_set():
                n = '%d-%d' % (k, r.randrange(12))
                if n in mine and r.random() < 0.5:
                    drop() if r.random() < 0.1 else None
                    if read(n) != mine[n]:
                        fail('other contents of ' + n)
                    safe.pop(n)
                    os.unlink(M + '/' + n)
                    del mine[n]
                elif n not in mine:
                    data = marked(b'%d %d' % (k, r.randrange(1 << 30)), r.randrange(1, 90))[:-r.randrange(1, 8000)]
                    put(n, data)
                    mine[n] = safe[n] = data
        except OSError as e:
            if not stop.is_set():
                fail('worker: %s' % e)
    def trimmer():
        while not stop.is_set():
            trims.append(trim())
    all = [threading.Thread(target=worker, args=(k,)) for k in range(6)]
    all += [threading.Thread(target=trimmer) for i in range(2)]
    for t in all:
        t.start()
    time.sleep(8 if crash else 30)
    want = None
    if crash:
        stop.set()
        shut_down(2)
        # A file can have been on the way to its end
    stop.set()
    for t in all:
        t.join()
    want = dict(safe)
    wrong = [t for t in trims if isinstance(t, str) and not (crash and t == 'EIO')]
    if wrong or not any(isinstance(t, int) and t for t in trims):
        fail('trim: %s of %d' % (wrong[:3], len(trims)))
    run('umount', M)
    if crash:
        mount()
    else:
        fsck('busy')
        mount('ro')
    for n in want:
        if read(n) != want[n]:
            fail('%s: other contents of %s later' % ('crash' if crash else 'busy', n))
    run('umount', M)
    fsck('busy, later')
    print('busy%s, %d times' % (', crash' if crash else '', len(trims)), flush=True)

def full():
    """Blocks that are just discarded are not missing for others"""
    mkfs()
    i = 0
    try:
        while True:
            put('fill%d' % i, bytes(4 * MB))
            i += 1
    except OSError as e:
        if e.errno != errno.ENOSPC:
            raise
    for k in range(2):
        os.unlink(M + '/fill%d' % k)
    os.sync()
    st = os.statvfs(M)
    size = (st.f_bavail - 8) * st.f_frsize
    stop, low = threading.Event(), []
    def trimmer():
        while not stop.is_set():
            trim()
    def watcher():
        while not stop.is_set():
            low.append(os.statvfs(M).f_bfree)
    all = [threading.Thread(target=f) for f in (trimmer, trimmer, watcher)]
    for t in all:
        t.start()
    time.sleep(1)
    if min(low) < st.f_bfree:
        fail('%d pages are free, and %d during a discard' % (st.f_bfree, min(low)))
    for k in range(60):
        try:
            put('last', bytes(size))
        except OSError as e:
            fail('%d of %d bytes: %s' % (size, st.f_bavail * st.f_frsize, e))
        os.unlink(M + '/last')
        os.sync()
    stop.set()
    for t in all:
        t.join()
    run('umount', M)
    fsck('full')
    print('full', flush=True)

contents()
busy(False)
for i in range(5):
    busy(True)
full()
sys.exit(bad != 0)
P
timeout 1500 python3 /tmp/trim.py
