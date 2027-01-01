#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A Tru64 volume that is mounted read-only gets writable with a remount, also
# after a crash, with open files, while others read, and if the disk has errors
# meanwhile. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/tru64-remount.sh
# kernel modules: dm-flakey
set -u
umount /mnt/test 2>/dev/null
cat > /tmp/remount.py <<'P'
import errno, fcntl, mmap, os, random, re, struct, subprocess, sys, threading, time
VDA, DEV, M = '/dev/vda', '/dev/mapper/ro', '/mnt/test'
MB = 1 << 20
SIZE = 128 * MB
RW = 'remount,rw,tru64_write'
bad = 0
rnd = random.Random(7)

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def call(*cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', **kw)

def run(*cmd, **kw):
    r = call(*cmd, **kw)
    if r.returncode:
        sys.exit('FAIL: %s: %s\n%s' % (' '.join(cmd), r.stdout, call('dmesg').stdout[-1500:]))
    return r.stdout

def mount(how):
    run('mount', '-t', 'advfs', '-o', how, DEV, M)

def mkfs():
    run('sh', '-c', 'mkfs.advfs -F -T $MKFS_OPTIONS ' + DEV)

def pattern(n):
    return bytes(rnd.randrange(256) for i in range(4096)) * (n // 4096 + 1)

def put(name, data, how=os.O_TRUNC):
    fd = os.open(M + '/' + name, os.O_RDWR | os.O_CREAT | how, 0o644)
    try:
        os.write(fd, data)
        os.fsync(fd)
    finally:
        os.close(fd)

def read(name):
    with open(M + '/' + name, 'rb') as f:
        return f.read()

def shut_down():
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587d, struct.pack('I', 1))
    os.close(fd)

def state():
    return 'rw' if run('findmnt', '-no', 'OPTIONS', M).startswith('rw') else 'ro'

def compare(want, what):
    have = {n for n in os.listdir(M) if os.path.isfile(M + '/' + n) and n not in ('quota.user', 'quota.group')}
    if have != set(want):
        fail('%s: files %s, not %s' % (what, sorted(have), sorted(want)))
    for n in have & set(want):
        if read(n) != want[n]:
            fail('%s: other contents of %s' % (what, n))

def fsck(what):
    r = call('fsck_advfs', '-n', DEV)
    if r.returncode:
        fail('%s: fsck: %s' % (what, r.stdout[-500:]))

def fill():
    """New files: with and without a frag, one with a hole, and one that is deleted while it is open"""
    want = {}
    for i in range(30):
        want['f%d' % i] = pattern(20000)[:rnd.randrange(1, 60000)]
        put('f%d' % i, want['f%d' % i])
    want['large'] = pattern(5 * MB)[:5 * MB]
    put('large', want['large'])
    os.truncate(M + '/large', 6 * MB)
    want['large'] += bytes(MB)
    os.makedirs(M + '/dir/sub', exist_ok=True)
    return want

def refused(opts, what):
    if call('mount', '-o', opts, M).returncode == 0:
        fail(what + ': the remount worked')
    if state() != 'ro':
        fail(what + ': not read-only after a remount that was refused')

def remount(crash, threads):
    """Files are open, and some are read all the time"""
    what = 'after %s, %s' % ('a crash' if crash else 'an unmount', 'with others that read' if threads else 'alone')
    mkfs()
    mount('tru64_write')
    want = fill()
    os.sync()
    free = os.statvfs(M).f_bfree
    if crash:
        fd = os.open(M + '/gone', os.O_RDWR | os.O_CREAT, 0o644)
        os.write(fd, pattern(3 * MB))
        os.fsync(fd)
        os.unlink(M + '/gone')
        os.fsync(fd)
        shut_down()
        os.close(fd)
    run('umount', M)
    mount('ro')
    compare(want, what + ', read-only')
    fds = {n: os.open(M + '/' + n, os.O_RDONLY) for n in want}
    top, old = os.open(M, os.O_RDONLY), os.open(M + '/quota.user', os.O_RDONLY)
    quota = os.pread(old, 1 << 20, 0)
    maps = {n: mmap.mmap(fds[n], len(want[n]), mmap.MAP_SHARED, mmap.PROT_READ) for n in ('f1', 'f2', 'large')}
    for n in maps:
        if maps[n][:] != want[n]:
            fail('%s: mmap of %s' % (what, n))
    os.fsync(top)
    refused('remount,rw', what + ', without the option')
    stop, wrong = threading.Event(), []
    same = [n for n in want if n.startswith('f1')]
    def reader(seed):
        r = random.Random(seed)
        while not stop.is_set():
            n = r.choice(same)
            if seed % 2:
                with open('/proc/sys/vm/drop_caches', 'w') as f:
                    f.write('3')
            fd = os.open(M + '/' + n, os.O_RDONLY | (os.O_DIRECT if r.randrange(3) == 0 else 0))
            buf = mmap.mmap(-1, 65536)
            k = os.preadv(fd, [buf], 0)
            if buf[:k] != want[n]:
                wrong.append(n)
            os.close(fd)
            os.listdir(M)
            os.statvfs(M)
    others = [threading.Thread(target=reader, args=(i,)) for i in range(threads)]
    for t in others:
        t.start()
    time.sleep(0.3 if threads else 0)
    run('mount', '-o', RW, M)
    if state() != 'rw' or 'tru64_write' not in run('findmnt', '-no', 'OPTIONS', M):
        fail(what + ': not writable')
    time.sleep(0.3 if threads else 0)
    # Each way to change a file that was open before
    for i, n in enumerate(sorted(want)):
        if n in same:
            continue
        fd = os.open(M + '/' + n, os.O_RDWR)
        data = pattern(9000)[:9000]
        at = [0, len(want[n]), rnd.randrange(len(want[n]))][i % 3]
        os.pwrite(fd, data, at)
        want[n] = want[n][:at] + data + want[n][at + len(data):]
        os.close(fd)
        if i % 4 == 0:
            os.fsync(fds[n])
        if os.pread(fds[n], len(want[n]) + 1, 0) != want[n]:
            fail('%s: %s has other contents where it was open' % (what, n))
    for n in maps:
        k = len(maps[n])
        if maps[n][:] != want[n][:k]:
            fail('%s: %s has other contents in the old mmap' % (what, n))
    for n in 'f5', 'f6':
        os.unlink(M + '/' + n)
        if os.pread(fds[n], 1 << 20, 0) != want.pop(n):
            fail('%s: %s was deleted and has other contents' % (what, n))
    os.rename(M + '/f7', M + '/dir/sub/f7')
    os.rename(M + '/dir/sub/f7', M + '/new name')
    want['new name'] = want.pop('f7')
    put('another', pattern(50000)[:50000])
    want['another'] = read('another')
    os.mkdir(M + '/dir2')
    os.chown(M + '/f8', 1234, 1234)
    os.sync()
    new = os.open(M + '/quota.user', os.O_RDONLY)
    now = os.pread(old, 1 << 20, 0)
    if now == quota or now != os.pread(new, 1 << 20, 0):
        fail(what + ': the old file descriptor shows an old quota file')
    stop.set()
    for t in others:
        t.join()
    if wrong:
        fail('%s: wrong contents meanwhile: %s' % (what, wrong[:5]))
    compare(want, what + ', writable')
    for m in maps.values():
        m.close()
    for fd in list(fds.values()) + [top, old, new]:
        os.close(fd)
    for i in range(3):
        run('mount', '-o', 'remount,ro', M)
        fsck(what + ', read-only again')
        run('mount', '-o', 'remount,rw', M)
        want['again%d' % i] = b'again' * 3000
        put('again%d' % i, want['again%d' % i])
    run('umount', M)
    fsck(what)
    mount('ro')
    compare(want, what + ', later')
    run('umount', M)
    mount('tru64_write')
    for n in want:
        os.unlink(M + '/' + n)
    os.sync()
    left = os.statvfs(M).f_bfree
    if left < free:
        fail('%s: %d pages were free and %d are without the files' % (what, free, left))
    run('umount', M)
    fsck(what + ', empty')
    print(what, flush=True)

def log_pages():
    """The sectors of the log"""
    with open(DEV, 'rb') as f:
        img = f.read(SIZE)
    pages, run = [], []
    for at in range(0, SIZE, 8192):
        if struct.unpack_from('<I', img, at + 4)[0] == 3:       # the type of the page
            run.append(at // 512)
        else:
            pages, run = max(pages, run, key=len), []
    return pages

def table(first=0, last=0):
    """Writes to these sectors fail"""
    good = lambda a, b: '%d %d linear %s %d\n' % (a, b - a, VDA, a) if b > a else ''
    end = SIZE // 512
    text = good(0, first)
    if last > first:
        text += '%d %d flakey %s %d 0 3600 1 error_writes\n' % (first, last - first, VDA, first)
    return text + good(last, end)

def switch(text):
    run('dmsetup', 'suspend', '--nolockfs', 'ro')
    run('dmsetup', 'load', 'ro', input=text)
    run('dmsetup', 'resume', 'ro')

def errors(where):
    mkfs()
    mount('tru64_write')
    want = fill()
    shut_down()
    run('umount', M)
    log = log_pages()
    if len(log) < 50:
        sys.exit('FAIL: where is the log? %s' % log)
    ranges = {'of all writes': (0, SIZE // 512), 'of the log': (min(log), max(log) + 16),
              'behind the log': (max(log) + 16, SIZE // 512)}
    mount('ro')
    what = 'errors ' + where
    fds = [os.open(M + '/' + n, os.O_RDONLY) for n in want]
    switch(table(*ranges[where]))
    r = call('mount', '-o', RW, M)
    if not r.returncode and where != 'behind the log':
        fail(what + ': the remount worked')
    if r.returncode:
        compare(want, what)
        refused(RW, what + ', again')
        for fd in fds:
            os.pread(fd, 1 << 20, 0)
            try:
                os.fsync(fd)
            except OSError:
                pass
        os.statvfs(M)
        switch(table())
        again = call('mount', '-o', RW, M).returncode == 0
        compare(want, what + ', gone')
        if again:
            put('later', b'later')
            want['later'] = b'later'
        elif where == 'of all writes':
            fail(what + ': no remount when they are gone')
    for fd in fds:
        os.close(fd)
    switch(table())
    call('umount', M)
    mount('tru64_write')
    compare(want, what + ', after a new mount')
    run('umount', M)
    fsck(what)
    print(what, flush=True)

def never_used():
    mkfs()
    mount('ro')
    if call('mount', '-o', RW, M).returncode:
        if state() != 'ro':
            fail('never used: refused, but writable')
        run('umount', M)
        mount('tru64_write')
    put('one', b'one')
    run('umount', M)
    fsck('never used')
    mount('ro,norecovery')
    refused(RW, 'norecovery')
    run('umount', M)

def shut():
    mkfs()
    mount('tru64_write')
    fill()
    run('umount', M)
    mount('ro')
    shut_down()
    refused(RW, 'shut down')
    run('umount', M)

run('dmsetup', 'create', 'ro', input=table())
def first_block(name):
    """The sector where a file begins"""
    fd = os.open(M + '/' + name, os.O_RDONLY)
    arg = bytearray(struct.pack('<QQIIII', 0, 1 << 60, 1, 0, 1, 0) + bytes(56))
    fcntl.ioctl(fd, 0xC020660B, arg)
    os.close(fd)
    return struct.unpack_from('<Q', arg, 40)[0] // 512

def quota_blocks():
    """A file in memory has a block of a quota file. That is known only when the domain gets writable."""
    mkfs()
    mount('tru64_write')
    put('bad', b'x' * 8192)
    put('good', b'y' * 8192)
    os.sync()
    own, other = first_block('bad'), first_block('quota.user')
    run('umount', M)
    with open(DEV, 'r+b') as f:
        img = f.read(SIZE)
        old = struct.pack('<4I', 0, own, 1, 0xffffffff)
        log = log_pages()                       # it has the extent too
        found = [m.start() for m in re.finditer(re.escape(old), img)
                 if not log[0] <= m.start() // 512 < log[-1] + 16]
        if len(found) != 1:
            sys.exit('FAIL: where is the extent of the file? %s' % found)
        f.seek(found[0])
        f.write(struct.pack('<4I', 0, other, 1, 0xffffffff))
        os.fsync(f.fileno())
    mount('ro')
    quota = read('quota.user')
    if read('bad') != quota[:8192]:
        fail('quota blocks: the file does not have them')
    fd = os.open(M + '/bad', os.O_RDONLY)
    run('mount', '-o', RW, M)
    try:
        put('bad', b'z' * 8192, 0)
        fail('quota blocks: a write to the file worked')
    except OSError:
        pass
    try:
        os.truncate(M + '/bad', 0)
        fail('quota blocks: the file got shorter')
    except OSError:
        pass
    put('good', b'z' * 8192, 0)
    os.sync()
    if b'zzzz' in read('quota.user'):
        fail('quota blocks: the file has changed the quota file')
    os.close(fd)
    run('umount', M)
    print('quota blocks', flush=True)

never_used()
shut()
quota_blocks()
for threads in 0, 6:
    for crash in False, True:
        for i in range(3 if threads else 1):
            remount(crash, threads)
for where in 'of all writes', 'of the log', 'behind the log':
    errors(where)
sys.exit(bad != 0)
P
timeout 1500 python3 /tmp/remount.py
