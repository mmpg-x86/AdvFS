#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Files on Tru64 volumes that grow, get shorter, have holes and get other
# owners, also with crashes and on a full volume. For scripts/qemu-xfstests.sh,
# with the images of tru64-images.sh:
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-space.sh
# These programs in the directory say if a volume is right:
#   check.py   from tests/tru64-image, has to be there
#   fixfdmn    HP's checker, from tests/hp-tools
#   recover    the recovery of HP's kernel, from there too
# kernel modules: dm-delay
set -u
[ -f /images/check.py ] || exit 77
umount /mnt/test 2>/dev/null
cat > /tmp/space.py <<'P'
import ctypes, errno, fcntl, glob, hashlib, mmap, os, random, shutil, struct, subprocess, sys, time
VDA, VDB, M, PG = '/dev/vda', '/dev/vdb', '/mnt/test', 8192
LW = '/dev/mapper/lw'
MAX = 3 << 20
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def run(*cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', **kw)

def put(img, have=None):
    """@have: what the device has now"""
    step = 1 << 16
    with open(VDA, 'r+b') as f:
        for at in range(0, len(img), step):
            if not have or img[at:at + step] != have[at:at + step]:
                f.seek(at)
                f.write(img[at:at + step])
        os.fsync(f.fileno())

def get(size, dev=VDA, off=0):
    """What the device has, not what is in its page cache"""
    buf = mmap.mmap(-1, size)
    fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
    at = 0
    while at < size:
        at += os.preadv(fd, [memoryview(buf)[at:at + (1 << 20)]], off + at)
    os.close(fd)
    return bytes(buf)

def mount(opts, dev=VDA):
    run('dmesg', '-C')
    r = run('mount', '-w' if 'tru64_write' in opts else '-r', '-t', 'advfs', '-o', opts, dev, M)
    if r.returncode:
        fail('no mount: ' + r.stdout + run('dmesg').stdout[-400:])
    return not r.returncode

def umount():
    r = run('umount', M)
    if r.returncode:
        sys.exit('FAIL: umount: ' + r.stdout)
    log = run('dmesg').stdout.replace('files can be damaged or missing', '')
    for word in ('damaged', 'corrupt', 'failed', 'cannot', 'wrong'):
        if word in log:
            fail('messages: ' + log[-500:])
            break

def judge(img, what, crashed=False, hp=True):
    """@crashed: a truncate can have been in the middle"""
    path = '/tmp/judge/vol.img'
    shutil.rmtree('/tmp/judge', ignore_errors=True)
    os.makedirs('/tmp/judge/fdmns/domain')
    with open(path, 'wb') as f:
        f.write(img)
    r = run('python3', '/images/check.py', *(['-c'] if crashed else []), path)
    if r.returncode:
        fail('%s: check.py: %s' % (what, r.stdout[-400:]))
        if not os.path.exists('/out/bad.img.gz'):
            run('sh', '-c', 'gzip -1 < %s > /out/bad.img.gz' % path)
    if hp and os.access('/images/fixfdmn', os.X_OK):
        os.symlink(path, '/tmp/judge/fdmns/domain/vol1')
        r = run('/images/fixfdmn', '-n', '-d', '/tmp/judge', 'domain', stdin=subprocess.DEVNULL,
                env=dict(os.environ, ADVFS_FDMNS='/tmp/judge/fdmns'))
        log = open('/tmp/judge/fixfdmn.domain.log', errors='replace').read()
        found = [l for l in log.splitlines() if l.strip() and not any(x in l for x in (
            '| INFO |', '| SUMMARY |', 'the log is marked as empty', 'rootTagVolume via'))]
        if found or r.returncode or '| Completed' not in log:
            fail('%s: fixfdmn: %d %s' % (what, r.returncode, '\n'.join(found)[-600:] or r.stdout[-300:]))

def hp_recovery(img, what):
    with open('/tmp/hp.img', 'wb') as f:
        f.write(img)
    r = run('/images/recover', '/tmp/hp.img')
    if r.returncode:
        fail('%s: recovery of HP: %d: %s' % (what, r.returncode, r.stdout[-300:]))
        return None
    return open('/tmp/hp.img', 'rb').read()

def pattern(rnd, name, off, n):
    """Says which file it is for, in each 16 bytes"""
    cell = hashlib.md5(name.encode()).digest()[:12] + rnd.randbytes(4)
    return (cell * (n // 16 + 2))[off % 16:off % 16 + n]

class File:
    def __init__(self, path):
        self.path = path
        with open(path, 'rb') as f:
            self.data = bytearray(f.read())
        self.old = bytes(self.data)
        st = os.stat(path)
        self.owner = st.st_uid, st.st_gid

    def op(self, rnd, full=False):
        kind = rnd.choice(('write', 'write', 'append', 'behind', 'truncate', 'truncate', 'sparse', 'mmap', 'chown',
                           'fsync', 'check', 'empty'))
        size = len(self.data)
        fd = os.open(self.path, os.O_RDWR)
        try:
            if kind in ('write', 'append', 'behind'):
                n = rnd.randrange(1, 1 << rnd.randrange(1, 19))
                off = size if kind == 'append' else rnd.randrange(size + 1)
                if kind == 'behind':
                    off = size + rnd.randrange(1 << rnd.randrange(1, 20))
                if off + n <= MAX:
                    self.write(fd, rnd, off, n)
            elif kind == 'truncate':
                self.cut(fd, rnd.randrange(min(MAX, size * 5 // 4 + 100)))
            elif kind == 'empty':
                self.cut(fd, 0)
            elif kind == 'sparse':          # many extents
                at = rnd.randrange(100)
                for k in range(rnd.choice((3, 40, 90))):
                    self.write(fd, rnd, (at + 2 * k) * PG + rnd.randrange(PG - 200), 200)
            elif kind == 'mmap' and size and not full:      # a write to a hole would get SIGBUS
                m = mmap.mmap(fd, size)
                for k in range(rnd.randrange(1, 8)):
                    off = rnd.randrange(size)
                    new = pattern(rnd, self.path, off, min(size - off, rnd.randrange(1, 20000)))
                    m[off:off + len(new)] = self.data[off:off + len(new)] = new
                m.close()
            elif kind == 'chown':
                self.owner = rnd.choice((0, 3, 1000, 70000, 5000000)), rnd.choice((0, 15, 1000, 170))
                os.fchown(fd, *self.owner)
            elif kind == 'fsync':
                os.fsync(fd)
            elif kind == 'check':
                self.check('in use')
        finally:
            os.close(fd)
        return kind

    def comb(self, rnd, pages):
        """An extent for each page, which takes many mcells"""
        with open(self.path, 'r+b', buffering=0) as f:
            for k in range(0, 2 * pages, 2):
                self.write(f.fileno(), rnd, k * PG + rnd.randrange(PG - 20), 20)

    def write(self, fd, rnd, off, n):
        new = pattern(rnd, self.path, off, n)
        if off > len(self.data):
            self.data += bytes(off - len(self.data))
        done = 0
        while done < n:                 # a full volume takes a part, and then none
            done += os.pwrite(fd, new[done:], off + done)
        self.data[off:off + n] = new

    def cut(self, fd, size):
        os.ftruncate(fd, size)
        if size < len(self.data):
            del self.data[size:]
        else:
            self.data += bytes(size - len(self.data))

    def check(self, what):
        with open(self.path, 'rb') as f:
            have = f.read()
        st = os.stat(self.path)
        if have != self.data:
            at = next((i for i, (a, b) in enumerate(zip(have, self.data)) if a != b), min(len(have), len(self.data)))
            fail('%s: %s has %d bytes, not %d, different at %d: %s, not %s' % (what, self.path, len(have),
                 len(self.data), at, have[at:at + 16].hex(), self.data[at:at + 16].hex()))
        if (st.st_uid, st.st_gid) != self.owner:
            fail('%s: %s has the owner %d %d' % (what, self.path, st.st_uid, st.st_gid))

    def check_crash(self, what):
        """Only what was written to this file, and zeros"""
        with open(self.path, 'rb') as f:
            have = f.read()
        own = hashlib.md5(self.path.encode()).digest()[:12]
        for i in (i for p in range(0, len(have), 512) if have[p:p + 512] != bytes(512)
                  for i in range(p, min(p + 512, len(have)), 16)):
            c = have[i:i + 16]
            if c != bytes(len(c)) and c[:12] != own[:len(c)] and c != self.old[i:i + 16]:
                # The ends of a write
                if any(x and x != y and x != z for x, y, z in
                       zip(c, own + c[12:], self.old[i:i + 16].ljust(16, b'\0'))):
                    fail('%s: %s has something else at %d: %s' % (what, self.path, i, c.hex()))
                    return

def files():
    out = []
    for d, dirs, names in os.walk(M):
        for n in sorted(names):
            p = os.path.join(d, n)
            if n.startswith('quota.') or os.path.islink(p) or not os.path.isfile(p) or os.path.getsize(p) > MAX:
                continue
            try:
                os.truncate(p, os.path.getsize(p))
                with open(p, 'r+b') as f:       # does its size change?
                    size = os.fstat(f.fileno()).st_size
                    os.ftruncate(f.fileno(), size + 1)
                    os.ftruncate(f.fileno(), size)
            except OSError as e:
                if e.errno != errno.EOPNOTSUPP:
                    raise
                continue
            out.append(File(p))
    return out

def reserved(img, n):
    """The extents of a reserved file, from its first two records"""
    at = 32 * 512 + 16 + n * 292 + 24
    while True:
        size, kind = struct.unpack_from('<HB', img, at)
        if kind == 1:
            break
        at += (size + 3) // 4 * 4
    vd, mcid = struct.unpack_from('<II', img, at + 8)
    out = [struct.unpack_from('<%dI' % (2 * struct.unpack_from('<H', img, at + 62)[0]), img, at + 64)]
    if vd:
        e = 32 * 512 + 16 + (mcid & 31) * 292 + 24
        out.append(struct.unpack_from('<%dI' % (2 * struct.unpack_from('<H', img, e + 6)[0]), img, e + 8))
    return [(x[i + 1] * 512, x[i], x[i + 2]) for x in out for i in range(0, len(x) - 2, 2)]

def free_pages(img):
    bits = b''.join(img[b + 8 + p * PG:b + PG + p * PG] for b, first, end in reserved(img, 1)
                    for p in range(end - first))
    return [i for i in range(len(img) // PG) if not bits[i // 8] >> i % 8 & 1]

OTHER = b'other file data '

def used_up(img):
    """The same volume, but no free block is empty"""
    img = bytearray(img)
    for i in free_pages(img):
        img[i * PG:(i + 1) * PG] = OTHER * (PG // 16)
    return bytes(img)

def bmt_pages(img):
    return reserved(img, 4)[-1][2]

def keep(img, what):
    """For other programs, if the name of the test has "keep" in it"""
    if 'keep' in me:
        with open('/tmp/keep.img', 'wb') as f:
            f.write(img)
        run('sh', '-c', 'gzip -1 < /tmp/keep.img > /out/%s.img.gz' % what)

def histories(rnd, name, old, opts, count):
    """Changes, a crash without a loss, more changes, an unmount"""
    put(old)
    if not mount(opts):
        return
    pool = files()
    if len(pool) < 2:
        fail(name + ': no files to change')
    for half in range(2):
        for i in range(count):
            rnd.choice(pool).op(rnd)
            if rnd.random() < 0.02:
                run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        for f in pool:
            f.check(name)
        if not half:
            run('sync')
            crash = get(len(old))
            want = [(f, bytes(f.data), f.owner) for f in pool]
    run('sync')                             # what is freed counts after that
    st = os.statvfs(M)
    umount()
    clean = get(len(old))
    judge(clean, name + ' unmounted')
    keep(clean, name + '-changed')
    keep(crash, name + '-crashed')
    if mount(opts.replace('tru64_write', 'norecovery')):
        for f in pool:
            f.check(name + ' unmounted')
        if os.statvfs(M).f_bfree != st.f_bfree:
            fail('%s: %d blocks free, not %d' % (name, st.f_bfree, os.statvfs(M).f_bfree))
        umount()
    for f, f.data, f.owner in want:
        pass
    if os.access('/images/recover', os.X_OK):
        img = hp_recovery(crash, name)
        if img:
            judge(img, name + ' after a crash, recovery of HP')
            put(img)
            if mount(opts.replace('tru64_write', 'norecovery')):
                for f in pool:
                    f.check(name + ' after the recovery of HP')
                umount()
    put(crash)
    if mount(opts):
        for f in pool:
            f.check(name + ' after a crash')
        umount()
        judge(get(len(old)), name + ' after a crash')
    print('%s: %d files, BMT of %d pages, before %d' % (name, len(pool), bmt_pages(clean), bmt_pages(old)), flush=True)

def together(rnd, name, old, opts, seconds):
    """Several programs, each with its own files"""
    put(old)
    if not mount(opts):
        return
    pool = files()
    end = time.monotonic() + seconds
    kids = []
    before = bad
    for k in range(4):
        pid = os.fork()
        if pid:
            kids.append(pid)
            continue
        code = 1
        try:
            mine, r = pool[k::4], random.Random(rnd.random() + k)
            while mine and time.monotonic() < end:
                r.choice(mine).op(r)
            run('sync')
            for f in mine:
                f.check(name + ' together')
            code = bad != before
        except BaseException as e:
            print('together: %r' % e, flush=True)
        os._exit(code)
    while time.monotonic() < end:
        run('sync')
        if run('fsfreeze', '-f', M).returncode or run('fsfreeze', '-u', M).returncode:
            fail('freeze')
        run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        os.statvfs(M)
        time.sleep(0.05)
    for pid in kids:
        if os.waitpid(pid, 0)[1]:
            fail(name + ': together')
    umount()
    judge(get(len(old)), name + ' together')

def grow_bmt(rnd, name, old, opts):
    put(old)
    if not mount(opts):
        return
    f, g = files()[:2]
    for x in f, g:
        with open(x.path, 'r+b') as fd:
            x.cut(fd.fileno(), 0)
        x.comb(rnd, 1700)
        run('sync')
    img = get(len(old))
    if bmt_pages(img) <= bmt_pages(old) and bmt_pages(old) < 100:
        fail('%s: the BMT has still %d pages' % (name, bmt_pages(img)))
    print('%s: BMT of %d pages, before %d' % (name, bmt_pages(img), bmt_pages(old)), flush=True)
    with open(f.path, 'r+b') as fd:
        for k in range(2801, 1, -2):        # the holes, from the last one on
            f.write(fd.fileno(), rnd, k * PG, 100)
        f.cut(fd.fileno(), 5000)
    with open(g.path, 'r+b') as fd:
        g.cut(fd.fileno(), 777 * PG + 5)    # takes many transactions
    for again in range(2):
        for x in f, g:
            x.check(name + ' with many extents')
        umount()
        if not again:
            judge(get(len(old)), name + ' with many extents')
            keep(get(len(old)), name + '-many-extents')
            if not mount(opts):
                return

def full(rnd, name, old, opts):
    put(old)
    if not mount(opts):
        return
    f, g = files()[:2]
    f.data, g.data = bytearray(), bytearray()
    for x in f, g:
        os.truncate(x.path, 0)
    run('sync')
    free = os.statvfs(M).f_bfree
    for again in range(3):
        # Without a sync: what was freed is needed at once
        os.truncate(f.path, 0)
        n = 0
        with open(f.path, 'r+b', buffering=0) as fd:
            try:
                while True:
                    n += fd.write(b'%07x\n' % n * 8192)
            except OSError as e:
                if e.errno != errno.ENOSPC:
                    raise
        if n < (free - 200) * PG or os.path.getsize(f.path) != n:
            fail('%s: full with %d of %d bytes, size %d' % (name, n, free * PG, os.path.getsize(f.path)))
        try:
            with open(g.path, 'r+b', buffering=0) as fd:
                fd.write(b'g' * PG * 300)
            os.truncate(g.path, 0)
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
        run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        with open(f.path, 'rb') as fd:
            at = 0
            while data := fd.read(1 << 16):
                if data != (b'%07x\n' % at * 8192)[:len(data)]:
                    fail('%s: wrong data at %d of a full volume' % (name, at))
                    break
                at += len(data)
        os.truncate(g.path, 0)
    umount()
    judge(get(len(old)), name + ' full')
    if mount(opts):
        os.truncate(f.path, 0)
        os.truncate(g.path, 0)
        run('sync')
        if os.statvfs(M).f_bfree != free:
            fail('%s: %d pages free, not %d' % (name, os.statvfs(M).f_bfree, free))
        umount()
        judge(get(len(old)), name + ' empty again')

def clear_bit(img, page):
    img = bytearray(img)
    at = reserved(img, 1)[0][0] + page // 65472 * PG
    bit = page % 65472
    for w in (at + 4, at + 8 + bit // 32 * 4):
        img[w + bit % 32 // 8] ^= 1 << bit % 8
    return bytes(img)

def extents(fd, start=0):
    """The places from there on in bytes, and the lengths. Does not sync."""
    arg = bytearray(struct.pack('<QQIIII', start, 1 << 60, 0, 0, 100, 0) + bytes(5600))
    fcntl.ioctl(fd.fileno(), 0xC020660B, arg)
    out = []
    for i in range(struct.unpack_from('<I', arg, 20)[0]):
        logical, physical, length = struct.unpack_from('<QQQ', arg, 32 + 56 * i)
        skip = max(start - logical, 0)
        out.append((physical + skip, length - skip))
    return out

def tail(name, old, opts):
    """What was behind the new end of a file must not be seen in its last page"""
    put(old)
    if not mount(opts):
        return
    f = files()[0]
    for size in 5000, 3 * PG + 1, 2 * PG + 4095, 6 * PG - 1:
        with open(f.path, 'r+b', buffering=0) as fd:
            os.truncate(f.path, 0)
            fd.write(b'secret! ' * PG)
            os.fsync(fd.fileno())
            run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
            os.truncate(f.path, size)
            for again in 'at once', 'read again':
                # mmap of Python stops at the size, the page does not
                end = (size + 4095) // 4096 * 4096
                libc = ctypes.CDLL(None, use_errno=True)
                libc.mmap.restype = ctypes.c_void_p
                libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t] + [ctypes.c_int] * 3 + [ctypes.c_long]
                at = libc.mmap(None, 4096, mmap.PROT_READ, mmap.MAP_SHARED, fd.fileno(), end - 4096)
                have = ctypes.string_at(at + size % 4096, end - size)
                libc.munmap(ctypes.c_void_p(at), ctypes.c_size_t(4096))
                if have != bytes(len(have)):
                    fail('%s: old data behind the end at %d, %s' % (name, size, again))
                os.fsync(fd.fileno())
                run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
    umount()

def stored_behind(name, old, opts):
    """What mmap stores behind the end must not be seen when the file grows"""
    put(old)
    if not mount(opts):
        return
    f = files()[0]
    libc = ctypes.CDLL(None, use_errno=True)
    libc.mmap.restype = ctypes.c_void_p
    libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t] + [ctypes.c_int] * 3 + [ctypes.c_long]
    for size in 1, 1000, 1024, 3000, 2 * PG + 4095:
        for how in 'truncate', 'write', 'near write':
            with open(f.path, 'r+b', buffering=0) as fd:
                os.truncate(f.path, 0)
                fd.write(b'x' * size)
                off = size // 4096 * 4096
                at = libc.mmap(None, 4096, mmap.PROT_READ | mmap.PROT_WRITE, mmap.MAP_SHARED, fd.fileno(), off)
                ctypes.memset(at + size - off, 0x73, 4096 - (size - off))
                end = {'truncate': 3 * PG, 'write': 3 * PG + 5, 'near write': off + 4090}[how]
                if how == 'truncate':
                    os.truncate(f.path, end)
                else:
                    os.pwrite(fd.fileno(), b'y', end)
                libc.munmap(ctypes.c_void_p(at), ctypes.c_size_t(4096))
                for again in 'at once', 'read again':
                    have = os.pread(fd.fileno(), end, 0)
                    if have[size:] != bytes(max(end - size, 0)):
                        fail('%s: %s, size %d: stored data behind the old end, %s' % (name, how, size, again))
                    os.fsync(fd.fileno())
                    run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
    umount()

def damaged(rnd, name, old, opts):
    """With a wrong bitmap a block could be given to two files"""
    def refused(what, img):
        put(img)
        if not run('mount', '-w', '-t', 'advfs', '-o', opts, VDA, M).returncode:
            fail('%s: mounted for writing with %s' % (name, what))
            run('umount', M)
        if get(len(img)) != img:
            fail('%s: written to in spite of %s' % (name, what))
    bitmap, bmt = reserved(old, 1)[0][0], reserved(old, 4)[-1][0]
    refused('a wrong sum in the bitmap', old[:bitmap + 4] + bytes([old[bitmap + 4] ^ 1]) + old[bitmap + 5:])
    refused('a free page of the BMT', clear_bit(old, bmt // PG))
    put(old)
    if not mount(opts):
        return
    f = files()[0]
    with open(f.path, 'r+b') as fd:
        f.cut(fd.fileno(), 0)
        f.write(fd.fileno(), rnd, 0, 3 * PG)
        os.fsync(fd.fileno())
        block, n = extents(fd)[0]
    with open(M + '/quota.user', 'rb') as fd:
        quota = extents(fd)[0][0]
    umount()
    img = get(len(old))
    refused_change(name, f, clear_bit(img, block // PG), opts, 'a free block')
    # The same file with the block of a quota file. Its extent is in the BMT.
    entry = struct.pack('<III', 0, block // 512, n // PG)
    at = [a + i for a, first, end in reserved(img, 4)
          for i in range(0, (end - first) * PG, 4) if img[a + i:a + i + 12] == entry]
    if len(at) != 1:
        fail('%s: %d extents of %s' % (name, len(at), f.path))
        return
    img = img[:at[0] + 4] + struct.pack('<I', quota // 512) + img[at[0] + 8:]
    f.data = None
    refused_change(name, f, img, opts, 'the block of a quota file')
    if get(PG, off=quota) != img[quota:quota + PG]:
        fail(name + ': a quota file has changed')

def refused_change(name, f, img, opts, what):
    put(img)
    if not mount(opts):
        return
    for call in (lambda: os.truncate(f.path, 0), lambda: open(f.path, 'r+b', buffering=0).write(b'x')):
        try:
            call()
            fail('%s: changed a file with %s' % (name, what))
        except OSError as e:
            # Not even opened if others have its blocks
            if e.errno != (errno.EOPNOTSUPP if f.data is not None else errno.EUCLEAN):
                fail('%s: file with %s: %s' % (name, what, e))
    if f.data is not None:
        f.check('%s with %s' % (name, what))
        g = next(x for x in files() if x.path != f.path)
        with open(g.path, 'r+b') as fd:
            g.cut(fd.fileno(), 0)
            g.write(fd.fileno(), random.Random(1), 0, 100000)
        g.check('%s beside a file with %s' % (name, what))
    if run('umount', M).returncode:
        fail(name + ': umount')

def bad_blocks(size, broken, delay=0):
    """The disk as /dev/mapper/bad. These sectors have errors, or writes to them take
    @delay ms."""
    table, at = '', 0
    for a, n in sorted(broken):
        if a > at:
            table += '%d %d linear %s %d\n' % (at, a - at, VDA, at)
        if delay:
            # A flush does not wait for writes that are on their way
            table += '%d %d delay %s %d 0 %s %d %d %s %d 0\n' % (a, n, VDA, a, VDA, a, delay, VDA, a)
        else:
            table += '%d %d error\n' % (a, n)  # not flakey, which fails each flush
        at = a + n
    table += '%d %d linear %s %d\n' % (at, size // 512 - at, VDA, at)
    if os.path.exists('/dev/mapper/bad'):
        r = run('sh', '-c', 'dmsetup suspend --nolockfs bad && dmsetup load bad && dmsetup resume bad', input=table)
    else:
        r = run('dmsetup', 'create', 'bad', input=table)
    if r.returncode:
        sys.exit('FAIL: no bad disk: ' + r.stdout)

def bad_disk(rnd, name, old, opts):
    """The data of new blocks cannot be written, all else can. The file may not get
    a size with these blocks, as they have what was in them before."""
    for how in 'fsync', 'sync', 'evicted':
        put(old)
        bad_blocks(len(old), [])
        if not mount(opts, '/dev/mapper/bad'):
            return
        f = files()[0]
        with open(f.path, 'r+b') as fd:
            f.cut(fd.fileno(), 0)
            f.write(fd.fileno(), rnd, 0, 3 * PG)
        run('sync')
        with open(f.path, 'r+b', buffering=0) as fd:
            fd.seek(3 * PG)
            fd.write(pattern(rnd, f.path, 3 * PG, 40 * PG))
            broken = [(at // 512, n // 512) for at, n in extents(fd, 3 * PG)]
            if not broken:
                sys.exit('FAIL: no new blocks')
            bad_blocks(len(old), broken)
            if how == 'fsync':
                try:
                    os.fsync(fd.fileno())
                    fail(name + ': no error from fsync')
                except OSError as e:
                    if e.errno != errno.EIO:
                        raise
            else:
                run('sync')
        if how == 'evicted':
            run('sh', '-c', 'echo 1 > /proc/sys/vm/drop_caches')
        # Each of these stores the inode again, and maybe the size with it
        for mode in 0o600, 0o644:
            os.chmod(f.path, mode)
            run('sync')
            fd = os.open(f.path, os.O_RDONLY)
            try:
                os.fsync(fd)
            except OSError:
                pass
            os.close(fd)
        if run('umount', M).returncode:
            sys.exit('FAIL: umount of the bad disk')
        # The disk is good again
        run('dmsetup', 'remove', 'bad')
        now = get(len(old))
        judge(now, '%s, bad disk, %s' % (name, how), True)
        if not mount(opts):
            return
        with open(f.path, 'rb') as fd:
            have = fd.read()
        if OTHER in have or have[:3 * PG] != f.data:
            fail('%s: bad disk, %s: %d bytes, with old contents of the disk at %d' %
                 (name, how, len(have), have.find(OTHER)))
        with open(f.path, 'r+b') as fd:
            f.data = bytearray(have)
            f.write(fd.fileno(), rnd, 3 * PG, 9 * PG)
        f.check(name + ' after the disk was bad')
        umount()

def slow_disk(rnd, name, old, opts):
    """The data of new blocks take long to get to the disk, and the power fails
    meanwhile. The size may not be there before them."""
    put(old)
    bad_blocks(len(old), [])
    if not mount(opts, '/dev/mapper/bad'):
        return
    f, g = files()[:2]
    with open(f.path, 'r+b') as fd:
        f.cut(fd.fileno(), 0)
        f.write(fd.fileno(), rnd, 0, 3 * PG)
    run('sync')
    with open(f.path, 'r+b', buffering=0) as fd:
        fd.seek(3 * PG)
        fd.write(pattern(rnd, f.path, 3 * PG, 40 * PG))
        slow = [(at // 512, n // 512) for at, n in extents(fd, 3 * PG)]
        if not slow:
            sys.exit('FAIL: no new blocks')
        before = [get(k * 512, off=a * 512) for a, k in slow]
        bad_blocks(len(old), slow, 6000)
    # The writeback in the background stores the inode without waiting for the data
    knobs = ['/proc/sys/vm/dirty_%s_centisecs' % x for x in ('expire', 'writeback')]
    was = [open(k).read() for k in knobs]
    for k in knobs:
        open(k, 'w').write('10')
    end, n = time.monotonic() + 3, 0
    while time.monotonic() < end:
        with open(g.path, 'r+b') as fd:         # a record with all that there is
            g.write(fd.fileno(), rnd, 0, 100)
            os.fsync(fd.fileno())
        n += 1
        time.sleep(0.1)
    crash = get(len(old))
    if [crash[a * 512:(a + k) * 512] for a, k in slow] != before:
        fail('%s: the data of the slow disk are there already' % name)
    for k, v in zip(knobs, was):
        open(k, 'w').write(v)
    if run('umount', M).returncode:
        sys.exit('FAIL: umount of the slow disk')
    run('dmsetup', 'remove', 'bad')
    judge(get(len(old)), name + ', slow disk', True)
    if mount(opts):
        size = os.path.getsize(f.path)
        if size != 43 * PG:
            fail('%s: slow disk, unmounted: %d bytes' % (name, size))
        umount()
    put(crash)
    if not mount(opts):
        return
    with open(f.path, 'rb') as fd:
        have = fd.read()
    if have != f.data:
        fail('%s: crash with a slow disk: %d bytes, not %d' % (name, len(have), len(f.data)))
    g.check(name + ' after a crash with a slow disk')
    umount()
    judge(get(len(old)), name + ', crash with a slow disk', True)
    print('%s: %d records before the data' % (name, n), flush=True)

def fsx(rnd, name, old, opts):
    put(old)
    if not mount(opts):
        return
    f = files()[0]
    r = run('/xfstests/ltp/fsx', '-q', '-N', '15000', '-l', '600000', '-S', str(rnd.randrange(1, 1 << 30)),
            '-P', '/tmp', f.path)
    if r.returncode:
        fail('%s: fsx: %s' % (name, r.stdout[-1500:]))
    umount()
    judge(get(len(old)), name + ' after fsx')

FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8

def recorded(dev):
    """What dm-log-writes has seen: flags, offset, data or the name of a mark"""
    out = []
    with open(dev, 'rb') as f:
        magic, version, count, sector = struct.unpack('<QQQI', f.read(28))
        assert magic == 0x6a736677736872
        f.seek(sector)
        for i in range(count):
            at, n, flags, size = struct.unpack('<4Q', f.read(32))
            name = f.read(sector - 32)
            if flags & MARK:
                data = name[:size].decode()
            else:
                data = b'' if flags & DISCARD else f.read(n * sector)
            out.append((flags, at * sector, data))
    return out

def crashes(rnd, name, old, opts, count, seconds, tight):
    """At many of the writes. What had been synced has to be there, no file may
    have something of another one, and no block may be lost."""
    put(old)
    ballast = None
    if tight:
        # Few blocks are free, so they are used again soon
        if not mount(opts):
            return
        f = files()[-1]
        with open(f.path, 'r+b') as fd:
            for off in range(0, (os.statvfs(M).f_bfree - 350) * PG, 1 << 20):
                fd.write(b'\0' * (1 << 20))
        umount()
        ballast, old = f.path, get(len(old))
    size = len(old) // 512
    if run('dmsetup', 'create', 'lw', '--table', '0 %d log-writes %s %s' % (size, VDA, VDB)).returncode:
        sys.exit('FAIL: no dm-log-writes')
    if not mount(opts, LW):
        return
    pool = [f for f in files() if f.path != ballast]
    # The log is also written while the data of the files are on their way
    syncer = os.fork()
    if not syncer:
        fd = os.open(M, os.O_RDONLY)
        while True:
            os.fsync(fd)
            time.sleep(0.002)
    marks = []
    for i in range(count):
        run('sync')
        run('dmsetup', 'message', 'lw', '0', 'mark', 'm%d' % i)
        marks.append([[(bytes(f.data), f.owner) for f in pool], set()])
        if not tight and i in (count // 3, count // 2):
            f = pool[i == count // 2]
            f.comb(rnd, 1200)
            marks[-1][1].add(f)
            continue
        for k in range(rnd.randrange(1, 12)):
            f = rnd.choice(pool)
            marks[-1][1].add(f)
            try:
                f.op(rnd, tight)
            except OSError as e:
                if e.errno != errno.ENOSPC or not tight:
                    raise
                with open(f.path, 'rb') as fd:
                    f.data = bytearray(fd.read())
                    st = os.fstat(fd.fileno())
                    f.owner = st.st_uid, st.st_gid
        if rnd.randrange(2):
            fd = os.open(rnd.choice(pool).path, os.O_RDWR)
            os.fsync(fd)
            os.close(fd)
    os.kill(syncer, 9)
    os.waitpid(syncer, 0)
    umount()
    run('dmsetup', 'remove', 'lw')
    log = recorded(VDB)
    at = [i for i, x in enumerate(log) if x[0] & MARK]
    fua = [i + 1 for i, x in enumerate(log) if x[0] & FUA and i > at[0]]
    # Before the extents of the BMT and others get to their place
    rbmt = [i for i, x in enumerate(log) if 32 * 512 <= x[1] < 32 * 512 + PG and not x[0] & MARK and i > at[0]][:-1]
    points = set(rnd.choice(fua) for i in range(60)) | set(rnd.randrange(at[0] + 1, len(log)) for i in range(20))
    points = rnd.sample(sorted(points), min(len(points), 60))
    points = [sorted(set(max(at[0] + 1, i - k) for i in rbmt[:3] for k in (0, 2)))] + \
        [sorted(points[k::3]) for k in range(3)]
    end = time.monotonic() + seconds
    done, have = 0, None
    for some in points:                     # so that a slow computer looks everywhere too
        disk, n = bytearray(old), 0
        for stop in some:
            if time.monotonic() > end or bad > 5:
                break
            for flags, off, data in log[n:stop]:
                if not flags & MARK:
                    disk[off:off + len(data)] = data
            n = stop
            crash = bytes(disk)
            what = '%s, crash after write %d of %d' % (name, n, len(log))
            if os.access('/images/recover', os.X_OK):
                img = hp_recovery(crash, what)
                if img:
                    judge(img, what + ', recovery of HP', True, not done % 4)
            put(crash, have)
            have = None
            if not mount(opts):
                continue
            k = max(i for i in range(count) if at[i] < n)
            for f, (f.data, f.owner) in zip(pool, marks[k][0]):
                if f in marks[k][1]:
                    f.check_crash(what)
                else:
                    f.check(what)
            umount()
            have = get(len(old))
            judge(have, what, True, False)
            done += 1
    print('%s%s: %d crashes in %d writes, %d records, %d writes to the RBMT' %
          (name, ', nearly full' if tight else '', done, len(log), len(fua), len(rbmt)), flush=True)

seed = int(os.environ.get('SEED') or struct.unpack('<I', os.urandom(4))[0])
print('SEED=%d' % seed, 'judges:', *[x for x in ('check.py', 'fixfdmn', 'recover') if os.path.exists('/images/' + x)],
      flush=True)
rnd = random.Random(seed)
# tru64-crash.sh is this file too. A copy with one of these in its name only takes
# that volume.
me = open('/out/test').read()
crash = 'crash' in me
cases = ['v4-basic', 'v4-extents', 'v4-sparse']
for name in [c for c in cases if c in me] or cases:
    old = used_up(open('/images/%s.img' % name, 'rb').read())
    opts = 'tru64_write,fileset=' + name[3:]
    t = time.monotonic()
    if not crash:
        histories(rnd, name, old, opts, 250)
        grow_bmt(rnd, name, old, opts)
        together(rnd, name, old, opts, 12)
        fsx(rnd, name, old, opts)
        full(rnd, name, old, opts)
        tail(name, old, opts)
        stored_behind(name, old, opts)
        damaged(rnd, name, old, opts)
        bad_disk(rnd, name, old, opts)
        slow_disk(rnd, name, old, opts)
    else:
        for tight in False, True:
            crashes(rnd, name, old, opts, 25, 40, tight)
    print('%s: %d s' % (name, time.monotonic() - t), flush=True)
print('%d failures' % bad)
sys.exit(bad != 0)
P
python3 -u /tmp/space.py
