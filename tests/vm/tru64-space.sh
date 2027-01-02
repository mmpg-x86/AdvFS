#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Files on Tru64 volumes that grow, get shorter, have holes and get other
# owners, also with crashes and on a full volume. With "names" in the name of the
# test: new files, directories, links and others. With "frags": files whose end is
# in the frag file. With "attrs": extended attributes. For scripts/qemu-xfstests.sh,
# with the images of tru64-images.sh:
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-space.sh
# These programs in the directory say if a volume is right:
#   check.py   from tests/tru64-image, has to be there
#   fixfdmn    HP's checker, from tests/hp-tools
#   recover    the recovery of HP's kernel, from there too
# fsck_advfs -n looks at each volume as well. After a crash fsck_advfs -y writes
# the log, as the recovery of HP does, and the module mounts some of these volumes.
# kernel modules: dm-delay
set -u
[ -f /images/check.py ] || exit 77
umount /mnt/test 2>/dev/null
cat > /tmp/space.py <<'P'
import copy, ctypes, errno, fcntl, glob, hashlib, mmap, os, random, re, shutil, stat, struct, subprocess, sys, time
VDA, VDB, M, PG = '/dev/vda', '/dev/vdb', '/mnt/test', 8192
LW = '/dev/mapper/lw'
MAX = 3 << 20
KEEP, PUNCH, ZERO = 1, 2, 16               # for fallocate
bad = repaired = 0
kept = False                                # there can be space behind the end of a file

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

def umount(damaged=False):
    """@damaged: the volume is, so the messages have to say so"""
    r = run('umount', M)
    if r.returncode:
        sys.exit('FAIL: umount: ' + r.stdout)
    log = run('dmesg').stdout.replace('files can be damaged or missing', '')
    if damaged:
        if 'damaged' not in log and 'not free yet' not in log:
            fail('no message about the damage: ' + log[-500:])
        return
    for word in ('damaged', 'corrupt', 'failed', 'cannot', 'wrong'):
        if word in log:
            fail('messages: ' + log[-500:])
            break

def judge(img, what, crashed=False, hp=True, deleted=False, torn=False, empty=False):
    """@crashed: a truncate can have been in the middle. @deleted: the end of a file too.
    @empty: there can be a record without extents.
    @torn: a page of the log is damaged, with newer ones behind it"""
    deleted = deleted or crashed and frags
    crashed = crashed or kept
    path = '/tmp/judge/vol.img'
    shutil.rmtree('/tmp/judge', ignore_errors=True)
    os.makedirs('/tmp/judge/fdmns/domain')
    with open(path, 'wb') as f:
        f.write(img)
    r = run('python3', '/images/check.py', *(['-c'] if crashed else []), *(['-d'] if deleted else []),
            *(['-e'] if empty else []), path)
    if r.returncode:
        fail('%s: check.py: %s' % (what, r.stdout[-400:]))
        if not os.path.exists('/out/bad.img.gz'):
            run('sh', '-c', 'gzip -1 < %s > /out/bad.img.gz' % path)
    r = run('/opt/advfs/fsck_advfs', '-n', path)
    wrong = [l for l in r.stdout.splitlines() if l.startswith('[')]
    n = re.search(r'(\d+) deleted files, or ends of files, still have', r.stdout)
    if deleted and n:
        # Their tags are not in use, but the page and the quota still count
        # them, until the next mount has freed them
        def counts(l):
            m = re.search(r'page \d+ has (\d+) tags in use and (\d+) used up, but says (\d+) and (\d+)\.', l)
            return m and m[2] == m[4] and 0 < int(m[3]) - int(m[1]) <= int(n[1])
        wrong = [l for l in wrong if not l.startswith('[LEAK]') and not counts(l)]
    # The recovery of HP leaves such a page as it is, and fsck_advfs calls it an error until now
    end = [l for l in wrong if torn and l.startswith('[ERR]  The end of the log is left out')]
    wrong = [l for l in wrong if l not in end]
    if r.returncode and (wrong or not (end or n and deleted)):
        fail('%s: fsck_advfs: %d %s' % (what, r.returncode, r.stdout[-600:]))
        if not os.path.exists('/out/bad-fsck.img.gz'):
            run('sh', '-c', 'gzip -1 < %s > /out/bad-fsck.img.gz' % path)
    if hp and os.access('/images/fixfdmn', os.X_OK):
        os.symlink(path, '/tmp/judge/fdmns/domain/vol1')
        r = run('/images/fixfdmn', '-n', '-d', '/tmp/judge', 'domain', stdin=subprocess.DEVNULL,
                env=dict(os.environ, ADVFS_FDMNS='/tmp/judge/fdmns'))
        log = open('/tmp/judge/fixfdmn.domain.log', errors='replace').read()
        found = [l for l in log.splitlines() if l.strip() and not any(x in l for x in (
            '| INFO |', '| SUMMARY |', 'the log is marked as empty', 'rootTagVolume via'))]
        if deleted and 'deferred delete list' in log:
            # It frees them too, with their tags, blocks and frags, and that is all it may do
            found = [l for l in found if not re.search(
                "deferred delete list|to the free mcell list|to free list|numAllocTmaps|SBM page \\d+ fixed|"
                "Mismatch in SBM (XOR|data)|Corrected the SBM|incorrectly marked used|Modifying fileset \\S+ tag page \\d+'s (header|records)|"
                "Corrected fileset \\S+ (tag|frag) file|frag group \\d+'s free frag list|Added group \\d+ to \\d+K frag free|"
                "nextFreeGrp from|lastFreeGrp from", l)]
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

def repair(img, what, hp):
    """@hp: the same volume after the recovery of HP. Only the state in the first
    page of the RBMT and one page of the log are not the same. If there was more
    to repair, such as a deletion that was not finished, nothing is left of it."""
    path = '/tmp/repair.img'
    with open(path, 'wb') as f:
        f.write(img)
    r = run('/opt/advfs/fsck_advfs', '-y', path)
    again = run('/opt/advfs/fsck_advfs', '-n', path)
    new = open(path, 'rb').read()
    other = [i for i in range(0, len(new), PG) if new[i:i + PG] != hp[i:i + PG]] if hp else []
    if r.returncode == 1 and not again.returncode:
        global repaired
        repaired += 1
        if 'deleted files' in again.stdout or ' are in use, but no file' in again.stdout:
            fail('%s: left by fsck_advfs -y: %s' % (what, again.stdout[-600:]))
        judge(new, what + ', repaired', True, True)
        return new
    if r.returncode or again.returncode or len(other) > 2 or \
            any(i != 2 * PG and new[i + 4:i + 8] != b'\3\0\0\0' for i in other):
        fail('%s: fsck_advfs -y: %d, then %d, other pages %s: %s' % (
            what, r.returncode, again.returncode, other[:9], r.stdout[-600:]))
        return img
    return new

def fallocate(fd, mode, off, n):
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.fallocate(fd, mode, ctypes.c_long(off), ctypes.c_long(n)):
        raise OSError(ctypes.get_errno(), 'fallocate')

def seek(fd, off, what):
    try:
        return os.lseek(fd, off, what)
    except OSError as e:
        if e.errno != errno.ENXIO:
            raise
        return 1 << 60

def pattern(rnd, name, off, n):
    """Says which file it is for, in each 16 bytes"""
    cell = hashlib.md5(os.fsencode(name)).digest()[:12] + rnd.randbytes(4)
    return (cell * (n // 16 + 2))[off % 16:off % 16 + n]

class File:
    def __init__(self, path):
        self.path = path
        with open(path, 'rb') as f:
            self.data = bytearray(f.read())
        self.old = bytes(self.data)
        st = os.stat(path)
        self.owner = st.st_uid, st.st_gid
        self.replaced = False               # was not there for a moment

    def op(self, rnd, full=False):
        kind = rnd.choice(('write', 'write', 'append', 'behind', 'truncate', 'truncate', 'sparse', 'mmap', 'chown',
                           'fsync', 'check', 'empty', 'reserve', 'keep', 'zero', 'zero', 'punch', 'punch', 'punch', 'direct', 'direct', 'direct read'))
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
            elif kind in ('reserve', 'keep', 'zero', 'punch'):
                n = rnd.randrange(1, 1 << rnd.randrange(1, 20))
                off = rnd.randrange(size + 1 if kind != 'keep' else size + 100000)
                if kind != 'reserve' and rnd.randrange(3) == 0:
                    off = off // PG * PG
                if off + n <= MAX:
                    self.reserve(fd, kind, off, n, rnd.randrange(2))
            elif kind == 'direct':
                n = rnd.randrange(1, 1 << rnd.randrange(1, 10)) * 512
                off = rnd.randrange((size + 100000) // 512 if rnd.randrange(4) == 0 else size // 512 + 1) * 512
                if off + n <= MAX:
                    self.direct(rnd, off, n)
            elif kind == 'direct read':
                self.direct_read(rnd)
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

    def direct(self, rnd, off, n):
        """A write that does not go through the page cache"""
        buf = mmap.mmap(-1, n)
        new = pattern(rnd, self.path, off, n)
        buf[:] = new
        fd = os.open(self.path, os.O_RDWR | os.O_DIRECT | rnd.choice((0, 0, os.O_DSYNC)))
        try:
            done = 0
            while done < n:
                done += os.pwritev(fd, [memoryview(buf)[done:]], off + done)
        finally:
            os.close(fd)
        if off > len(self.data):
            self.data += bytes(off - len(self.data))
        self.data[off:off + n] = new

    def direct_read(self, rnd):
        """Also nothing behind the end may get into the buffer"""
        size = len(self.data)
        off = rnd.randrange(size // 512 + 1) * 512
        n = rnd.randrange(1, 200) * 512
        buf = mmap.mmap(-1, n)
        buf[:] = b'\xaa' * n
        fd = os.open(self.path, os.O_RDONLY | os.O_DIRECT)
        got = os.preadv(fd, [buf], off)
        os.close(fd)
        want = bytes(self.data[off:off + n])
        if got != len(want) or buf[:got] != want:
            fail('%s: direct read of %d at %d: %d bytes, of %d in the file' % (self.path, n, off, got, size))
        elif buf[got:].strip(b'\xaa\0'):
            fail('%s: direct read of %d at %d: something behind the end at %d' % (self.path, n, off, size))

    def reserve(self, fd, kind, off, n, keep=False):
        global kept
        size = len(self.data)
        mode = {'reserve': 0, 'keep': KEEP, 'zero': ZERO | keep, 'punch': PUNCH | KEEP}[kind]
        fallocate(fd, mode, off, n)
        if kind in ('zero', 'punch'):
            m = max(min(off + n, size) - off, 0)
            self.data[off:off + m] = bytes(m)
        if not mode & KEEP and off + n > size:
            self.data += bytes(off + n - size)
        end = min(off + n, len(self.data))
        if kind == 'punch':
            first, last = -(-off // PG) * PG, end if end == size else end // PG * PG
            if first < last and seek(fd, first, os.SEEK_DATA) < last:
                fail('%s: data at %d after a hole of %d at %d' % (self.path, seek(fd, first, os.SEEK_DATA), n, off))
        else:
            kept = kept or off + n > len(self.data)
            if off < end and seek(fd, off, os.SEEK_HOLE) < end:
                fail('%s: a hole at %d, %s of %d at %d' % (self.path, seek(fd, off, os.SEEK_HOLE), kind, n, off))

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
        if self.replaced and not os.path.exists(self.path):
            return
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

class AsyncWrite:
    """A direct write that is on its way when this returns"""
    def __init__(self, path, data, off):
        self.libc = ctypes.CDLL(None, use_errno=True)
        self.buf = mmap.mmap(-1, len(data))
        self.buf[:] = data
        self.fd = os.open(path, os.O_RDWR | os.O_DIRECT)
        self.ctx = ctypes.c_ulong()
        at = ctypes.addressof(ctypes.c_char.from_buffer(self.buf))
        # struct iocb: data, key, flags, op, priority, fd, buf, nbytes, offset, ...
        self.cb = ctypes.create_string_buffer(struct.pack('<QIIHhIQQqQII', 0, 0, 0, 1, 0, self.fd, at, len(data), off, 0, 0, 0))
        self.list = ctypes.c_void_p(ctypes.addressof(self.cb))
        self.size = len(data)
        self.call(206, 1, ctypes.byref(self.ctx))                       # io_setup
        self.call(209, self.ctx, 1, ctypes.byref(self.list))            # io_submit

    def call(self, nr, *args):
        r = self.libc.syscall(ctypes.c_long(nr), *args)
        if r < 0:
            sys.exit('FAIL: asynchronous write: ' + os.strerror(ctypes.get_errno()))
        return r

    def wait(self):
        event = ctypes.create_string_buffer(32)
        self.call(208, self.ctx, ctypes.c_long(1), ctypes.c_long(1), event, None)     # io_getevents
        res = struct.unpack('<QQqq', event.raw)[2]
        if res != self.size:
            fail('asynchronous write: %d' % res)
        self.call(207, self.ctx)                                        # io_destroy
        os.close(self.fd)

class FragFile(File):
    """Its end is in the frag file, until the first change that needs a page"""
    def op(self, rnd, full=False):
        size = len(self.data)
        st = os.stat(self.path)
        if not st.st_blocks % 16:
            return super().op(rnd, full)
        start = size // PG * PG
        kind = rnd.choice(('write', 'write', 'before', 'append', 'append', 'behind', 'grow', 'shrink', 'page', 'less',
                           'empty', 'mmap', 'chown', 'unlink', 'unlink', 'unlink in use', 'same', 'check',
                           'reserve', 'keep', 'zero', 'punch', 'punch', 'punch before'))
        fd = os.open(self.path, os.O_RDWR)
        moved = True
        try:
            if kind == 'write':
                off = rnd.randrange(start, size)
                self.write(fd, rnd, off, rnd.randrange(1, size - off + 1))
            elif kind == 'before' and start:
                off = rnd.randrange(start)
                self.write(fd, rnd, off, rnd.randrange(1, start - off + 1))
                moved = False
            elif kind == 'append':
                self.write(fd, rnd, size, rnd.choice((1, 1024, rnd.randrange(1, 40000))))
            elif kind == 'behind':
                self.write(fd, rnd, size + rnd.randrange(1, 40000), rnd.randrange(1, 9000))
            elif kind == 'grow':
                self.cut(fd, size + rnd.choice((1, 1023, PG, rnd.randrange(1, 40000))))
            elif kind == 'shrink' and size > start + 1:
                self.cut(fd, rnd.randrange(start + 1, size))
            elif kind == 'page':
                self.cut(fd, start)
            elif kind == 'less' and start:
                self.cut(fd, rnd.randrange(start))
            elif kind == 'empty':
                self.cut(fd, 0)
            elif kind in ('reserve', 'keep', 'zero', 'punch'):
                off = rnd.randrange(size)
                self.reserve(fd, kind, off, start - off + rnd.randrange(1, 20000) if off < start else
                             rnd.randrange(1, 20000), rnd.randrange(2))
            elif kind == 'punch before' and start:
                off = rnd.randrange(start)
                self.reserve(fd, 'punch', off, rnd.randrange(1, start - off + 1))
                moved = False
            elif kind == 'mmap':
                m = mmap.mmap(fd, size)
                off = rnd.randrange(start, size)
                new = pattern(rnd, self.path, off, rnd.randrange(1, size - off + 1))
                pid = os.fork() if full else 0      # it needs a page, and gets SIGBUS if there is none
                if not pid:
                    m[off:off + len(new)] = self.data[off:off + len(new)] = new
                    if full:
                        os._exit(0)
                elif os.waitpid(pid, 0)[1]:
                    self.write(fd, rnd, off, len(new))
                    fail('%s: a write works, and mmap does not' % self.path)
                else:
                    self.data[off:off + len(new)] = new
                m.close()
            elif kind.startswith('unlink'):
                try:
                    os.unlink(self.path)
                except OSError as e:
                    if e.errno != errno.EOPNOTSUPP:
                        raise
                    return 'refused'        # the directory has an index
                if kind == 'unlink in use':
                    if rnd.randrange(2):
                        try:
                            self.write(fd, rnd, size, 3000)
                        except OSError as e:
                            if e.errno != errno.ENOSPC or not full:
                                raise
                            self.data = bytearray(os.pread(fd, size + 3000, 0))
                    if rnd.randrange(2):
                        os.fsync(fd)
                    if os.pread(fd, len(self.data) + 1, 0) != self.data:
                        fail('%s: other data after unlink' % self.path)
                self.replaced = True
                os.close(os.open(self.path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644))
                self.data = bytearray()
                st = os.stat(self.path)
                self.owner = st.st_uid, st.st_gid
            else:
                moved = False
                if kind == 'chown':
                    self.owner = rnd.choice((0, 3, 1000, 70000)), rnd.choice((0, 15, 1000, 170))
                    os.fchown(fd, *self.owner)
                elif kind == 'same':
                    self.cut(fd, size)
        finally:
            os.close(fd)
        if rnd.randrange(3) == 0:
            self.check(kind)
        if bool(os.stat(self.path).st_blocks % 16) == moved:
            fail('%s: %s of %d bytes, blocks %d, before %d' % (kind, self.path, size, os.stat(self.path).st_blocks,
                                                               st.st_blocks))
        return kind

def files():
    out = []
    if frags:
        for d, dirs, names in os.walk(M):
            dirs.sort()
            for n in sorted(names):
                p = os.path.join(d, n)
                if n.startswith('quota.') or os.path.islink(p) or not os.path.isfile(p):
                    continue
                st = os.stat(p)             # with one name, as the others would change too
                if st.st_size <= MAX and st.st_blocks % 16 and st.st_nlink == 1:
                    out.append(p)
        n = 40 if crash else 200
        out = [FragFile(p) for p in out[::max(len(out) // n, 1)][:n]]
        if len(out) < 10:
            sys.exit('FAIL: %d files with a frag' % len(out))
        return out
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

def keep_crash(before, crash, stop):
    """The first crash that fails: the volume before the writes and with the
    first @stop of them, and what dm-log-writes has recorded"""
    if os.path.exists('/out/writes.gz'):
        return
    print('kept: before.img.gz, crash.img.gz after write %d, writes.gz' % stop, flush=True)
    for img, what in (before, 'before.img'), (crash, 'crash.img'):
        with open('/tmp/kept', 'wb') as f:
            f.write(img)
        run('sh', '-c', 'gzip -1 < /tmp/kept > /out/%s.gz' % what)
    run('sh', '-c', 'head -c %d %s | gzip -1 > /out/writes.gz' % (recorded_end, VDB))

def histories(rnd, name, old, opts, count):
    """Changes, a crash without a loss, more changes, an unmount"""
    global kept
    kept = False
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
            crash_kept = kept
    if rnd.random() < 0.7:                  # frees what is behind the ends
        for f in pool:
            os.truncate(f.path, len(f.data))
        kept = False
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
    kept = crash_kept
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
    kept = False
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
                os.truncate(f.path, len(f.data))    # no space behind the end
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

def no_frags(rnd, name, old, opts):
    """All of them are given back"""
    put(old)
    if not mount(opts):
        return
    n = refused = 0
    for d, dirs, names in os.walk(M):
        for x in names:
            p = os.path.join(d, x)
            if x.startswith('quota.') or os.path.islink(p) or not os.path.isfile(p) or not os.stat(p).st_blocks % 16:
                continue
            n += 1
            try:
                rnd.choice((os.unlink, lambda p: os.truncate(p, 0), lambda p: os.truncate(p, os.path.getsize(p) + 1)))(p)
            except OSError as e:
                if e.errno != errno.EOPNOTSUPP:
                    raise
                refused += 1
                os.truncate(p, 0)
    umount()
    img = get(len(old))
    judge(img, name + ' without frags')
    keep(img, name + '-no-frags')
    print('%s: %d frags given back, %d files could not be deleted' % (name, n, refused), flush=True)

def damaged_groups(name, old, opts):
    """The free list of each group is longer than its header says. Nothing may be put into it."""
    img, groups = bytearray(old), []
    for at in range(0, len(img), PG):
        page, kb, free = struct.unpack_from('<IIi', img, at + 12)
        version, slot, first = struct.unpack_from('<IIH', img, at + 40)
        if not page % 16 and 1 <= kb <= 7 and 1 <= free <= 127 // kb and version == 1 and slot == page * 8 + 1 and \
                0 < first < 128:
            struct.pack_into('<i', img, at + 20, free - 1)
            groups.append(at)
    if not groups:
        fail(name + ': no groups of frags')
        return
    img = bytes(img)
    put(img)
    if not mount(opts):
        return
    n = 0
    for f in files():
        size = len(f.data)
        if not os.stat(f.path).st_blocks % 16:
            continue
        try:
            os.truncate(f.path, size + 1)
        except OSError as e:
            n += 1
            if e.errno != errno.EUCLEAN:
                fail('%s, damaged groups: %s: %s' % (name, f.path, e))
            f.check(name + ', damaged groups')
            if n % 2:
                os.unlink(f.path)
    umount(True)
    now = get(len(old))
    if not n:
        fail(name + ': no file has a frag in a damaged group')
    # A group that was full comes behind the last one in the list, which then has its page at 8
    if any(now[at:at + 8] + now[at + 12:at + PG] != img[at:at + 8] + img[at + 12:at + PG] for at in groups):
        fail(name + ': a damaged group has changed')
    if mount(opts):
        umount(True)
    print('%s: %d damaged groups, %d files with frags there' % (name, len(groups), n), flush=True)

def deleted_frags(rnd, name, old, opts):
    """Files without a name have theirs until the end, also after a crash"""
    put(old)
    if not mount(opts):
        return
    pool = files()
    rnd.shuffle(pool)
    fds = []
    for f in pool:
        if len(fds) == 5:
            break
        fd = os.open(f.path, os.O_RDONLY)
        try:
            os.unlink(f.path)
            fds.append(fd)
        except OSError as e:
            if e.errno != errno.EOPNOTSUPP:
                raise
            os.close(fd)
    run('sync')
    crash = get(len(old))
    for fd in fds:
        os.close(fd)
    umount()
    judge(get(len(old)), name + ' deleted files with frags')
    img = hp_recovery(crash, name) if os.access('/images/recover', os.X_OK) else None
    if img:
        judge(img, name + ' deleted files with frags, recovery of HP', deleted=True)
    put(crash)
    if mount(opts):
        umount()
        judge(get(len(old)), name + ' deleted files with frags, after a crash')
    print('%s: %d deleted files with frags' % (name, len(fds)), flush=True)

def full_frags(rnd, name, old, opts):
    """There is no page for a frag, so the file stays as it is"""
    put(old)
    if not mount(opts):
        return
    pool = files()
    big = M + '/ballast'
    try:
        with open(big, 'wb', buffering=0) as fd:
            while True:
                fd.write(bytes(PG))
    except OSError as e:
        if e.errno != errno.ENOSPC:
            raise
    for f in pool[2:]:
        size = len(f.data)
        if size < PG:
            with open(f.path, 'r+b', buffering=0) as fd:
                calls = [lambda: fd.write(b'x' * size), lambda: os.pwrite(fd.fileno(), b'x', size),
                         lambda: os.truncate(f.path, size + 1)]
                if size > 1:                # an empty file needs no page
                    calls.append(lambda: os.truncate(f.path, size - 1))
                for call in calls:
                    try:
                        call()
                        fail('%s: %s has a page, but none was free' % (name, f.path))
                    except OSError as e:
                        if e.errno != errno.ENOSPC:
                            raise
        f.check(name + ' full')
        if rnd.randrange(3) == 0:           # needs no page
            os.truncate(f.path, size // PG * PG)
            del f.data[size // PG * PG:]
            f.check(name + ' full and cut')
    os.unlink(big)
    for f in pool:
        f.op(rnd)
        f.check(name + ' not full any more')
    umount()
    judge(get(len(old)), name + ' was full')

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

def frozen(old):
    """The volume with an empty log"""
    if run('fsfreeze', '-f', M).returncode:
        fail('freeze')
    img = get(len(old))
    run('fsfreeze', '-u', M)
    return img

def holes(rnd, name, old, opts):
    """Many holes in one extent, and then larger ones over many extents"""
    global kept
    put(old)
    if not mount(opts):
        return
    f, g = files()[:2]
    for x in f, g:
        with open(x.path, 'r+b') as fd:
            x.cut(fd.fileno(), 0)
            x.reserve(fd.fileno(), 'reserve', 0, 1000 * PG)
            for off in range(0, 1000 * PG, 100 * PG):
                x.write(fd.fileno(), rnd, off, 100 * PG)
            one = list(range(1, 1000, 2))
            if x is g:
                rnd.shuffle(one)
            for k in one:
                x.reserve(fd.fileno(), 'punch', k * PG, PG)
        x.check(name + ' with many holes')
    judge(frozen(old), name + ' with many holes')
    with open(f.path, 'r+b') as fd, open(g.path, 'r+b') as gd:
        for a, b in (100, 131), (3, 5), (250, 700), (0, 40), (998, 1000), (699, 2000):
            f.reserve(fd.fileno(), 'punch', a * PG + 5, (b - a) * PG)
            f.check('%s: a hole from %d to %d' % (name, a, b))
        g.reserve(gd.fileno(), 'reserve', 200 * PG, 500 * PG)
        g.reserve(gd.fileno(), 'zero', 300 * PG + 1, 77 * PG)
        g.check(name + ' with filled holes')
    judge(frozen(old), name + ' with large holes')
    with open(f.path, 'r+b') as fd:
        f.reserve(fd.fileno(), 'punch', 0, 1000 * PG)
        if os.fstat(fd.fileno()).st_blocks:
            fail('%s: %d blocks after a hole over the whole file' % (name, os.fstat(fd.fileno()).st_blocks))
        # Tru64 does not clear what a file has behind its end
        f.cut(fd.fileno(), PG + 100)
        f.reserve(fd.fileno(), 'keep', 0, 30 * PG)
        os.fsync(fd.fileno())
        for at, n in extents(fd):
            if get(n, off=at) != bytes(n):
                fail('%s: reserved space at %d is not empty' % (name, at))
        kept = True
    judge(frozen(old), name + ' with reserved space')
    kept = False
    os.truncate(f.path, len(f.data))
    for x in f, g:
        x.check(name + ' at the end')
    umount()
    judge(get(len(old)), name + ' with holes, unmounted')
    if mount(opts):
        for x in f, g:
            x.check(name + ' mounted again')
        umount()

def reserved_full(rnd, name, old, opts):
    """What is reserved is there when the volume is full"""
    put(old)
    if not mount(opts):
        return
    f, g = files()[:2]
    with open(f.path, 'r+b') as fd, open(g.path, 'r+b', buffering=0) as gd:
        f.cut(fd.fileno(), 0)
        f.reserve(fd.fileno(), 'reserve', 0, 100 * PG)
        fallocate(fd.fileno(), KEEP, 100 * PG, 60 * PG)
        g.cut(gd.fileno(), 0)
        try:
            while True:
                gd.write(bytes(1 << 20))
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
        size = os.path.getsize(g.path)
        os.ftruncate(gd.fileno(), size - 20 * PG)
        size = os.path.getsize(g.path)
        fallocate(gd.fileno(), KEEP, size, 5 * PG)
        run('sync')
        free, blocks = os.statvfs(M).f_bfree, os.fstat(gd.fileno()).st_blocks
        try:
            fallocate(gd.fileno(), 0, size, 1 << 20)
            fail(name + ': reserved space on a full volume')
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
        if os.path.getsize(g.path) != size:
            fail(name + ': another size after a failure')
        run('sync')
        if os.statvfs(M).f_bfree != free:
            fail('%s: %d blocks free after a failure, before %d' % (name, os.statvfs(M).f_bfree, free))
        if os.fstat(gd.fileno()).st_blocks != blocks:
            fail('%s: %d blocks after a failure, before %d' % (name, os.fstat(gd.fileno()).st_blocks, blocks))
        fallocate(gd.fileno(), 0, size, os.statvfs(M).f_bavail * PG)
        for off in range(0, 160 * PG, 10 * PG):
            f.write(fd.fileno(), rnd, off, 10 * PG)
        os.fsync(fd.fileno())
        f.check(name + ' full, reserved')
        f.reserve(fd.fileno(), 'punch', 5 * PG, 8 * PG)
        f.write(fd.fileno(), rnd, 5 * PG, 8 * PG)       # it is free at once
        f.check(name + ' full, a hole')
    os.truncate(g.path, 0)
    umount()
    judge(get(len(old)), name + ' was full, reserved')
    if mount(opts):
        f.check(name + ' was full, reserved')
        umount()

def large():
    """A hole whose blocks take more pages of the bitmap than one transaction can
    change. The disk has nothing where there are zeros."""
    with open('/tmp/large.img', 'wb') as f:
        f.truncate(11 << 30)
    dev = run('losetup', '-f', '--show', '/tmp/large.img').stdout.strip()
    r = run('mkfs.advfs', '-F', '-T', dev)
    if r.returncode:
        sys.exit('FAIL: mkfs: ' + r.stdout)
    if not mount('tru64_write', dev):
        return
    free, n = os.statvfs(M).f_bfree, (10 << 30) // PG
    with open(M + '/large', 'w+b', buffering=0) as f:
        fallocate(f.fileno(), 0, 0, n * PG)
        for k in 0, 7, n // 2, n - 1:
            os.pwrite(f.fileno(), b'%-8d' % k * (PG // 8), k * PG)
        fallocate(f.fileno(), PUNCH | KEEP, 8 * PG, (n // 2 - 8) * PG)
        fallocate(f.fileno(), PUNCH | KEEP, (n // 2 + 1) * PG, (n // 2 - 2) * PG)
        for again in range(2):
            run('sync')
            have = os.fstat(f.fileno()).st_blocks * 512 // PG
            if have != 10:
                fail('large: %d pages have blocks' % have)
            for k in range(0, n, 1):
                if k in (0, 7, n // 2, n - 1) or k % 9973 == 0:
                    want = b'%-8d' % k * (PG // 8) if k in (0, 7, n // 2, n - 1) else bytes(PG)
                    if os.pread(f.fileno(), PG, k * PG) != want:
                        fail('large: wrong data in page %d' % k)
            if not again:
                fallocate(f.fileno(), PUNCH | KEEP, 100 * PG, PG)
                run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        os.unlink(M + '/large')
    umount()
    if mount('tru64_write', dev):
        # The BMT can have got larger
        if not free - 300 < os.statvfs(M).f_bfree <= free:
            fail('large: %d pages free, before %d' % (os.statvfs(M).f_bfree, free))
        umount()
    run('losetup', '-d', dev)
    os.unlink('/tmp/large.img')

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

def hole_cut(name, old, opts):
    """A file gets shorter by a hole, and then new blocks. A crash before its
    size is stored must not show what was in them."""
    for keep, stored in (0, 5 * PG), (0, 77), (PG, 9 * PG), (PG + 100, 40 * PG + 5), (3 * PG, 3 * PG + 1):
        for how in 'write', 'append', 'behind', 'grow':
            put(old)
            if not mount(opts):
                return
            path = files()[0].path
            with open(path, 'r+b', buffering=0) as fd:
                os.truncate(path, 0)
                fd.write(b'k' * keep)
                os.truncate(path, stored)
                run('sync')
                os.truncate(path, keep)
                if how == 'grow':
                    os.truncate(path, stored - 1)
                at = {'write': keep // PG * PG, 'append': keep, 'behind': keep + 2 * PG + 9, 'grow': keep}[how]
                os.pwrite(fd.fileno(), b'n' * (2 * PG + 3), at)
                # The log, but not the file
                top = os.open(M, os.O_RDONLY)
                os.fsync(top)
                os.close(top)
                crash = get(len(old))
            umount()
            put(crash)
            if not mount(opts):
                return
            with open(path, 'rb') as fd:
                have = fd.read()
            if have.strip(b'kn\0'):
                i = next(i for i, c in enumerate(have) if c not in b'kn\0')
                fail('%s: %d bytes and a hole up to %d, %s: %d bytes, old data at %d: %s' %
                     (name, keep, stored, how, len(have), i, have[i:i + 16]))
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

def direct_at_end(rnd, name, old, opts):
    """A direct write up to the end of the file writes zeros up to the end of the
    block as well. Another one from there on may not overtake them, so it has to
    wait for the first one. Both take the time of two writes then."""
    put(old)
    bad_blocks(len(old), [])
    if not mount(opts, '/dev/mapper/bad'):
        return
    f, size, ms = files()[0], 4 * PG + 512, 4000
    with open(f.path, 'r+b') as fd:
        f.cut(fd.fileno(), 0)
        f.write(fd.fileno(), rnd, 0, size)
    run('sync')
    f.direct(rnd, 0, 512)               # the first one looks for a capability to remove
    with open(f.path, 'rb') as fd:
        slow = [(at // 512, n // 512) for at, n in extents(fd, 0)]
    bad_blocks(len(old), slow, ms)
    new = pattern(rnd, f.path, 4 * PG, 512)
    start = time.monotonic()
    # A synchronous write would keep the lock until it is done
    aio = AsyncWrite(f.path, new, 4 * PG)
    f.data[4 * PG:size] = new
    f.direct(rnd, size, 512)
    took = time.monotonic() - start
    aio.wait()
    if took < 2 * ms / 1000 - 0.1:
        fail('%s: a direct write at the end did not wait for the one before: %.1f s' % (name, took))
    bad_blocks(len(old), [])
    open('/proc/sys/vm/drop_caches', 'w').write('3')
    f.check(name + ', two direct writes at the end')
    if run('umount', M).returncode:
        sys.exit('FAIL: umount after two direct writes')
    run('dmsetup', 'remove', 'bad')
    judge(get(len(old)), name + ', two direct writes at the end')
    print('%s: two direct writes at the end in %.1f s' % (name, took), flush=True)

def swap(name, old, opts):
    """A swap file, and FIBMAP"""
    put(old)
    if not mount(opts):
        return
    libc = ctypes.CDLL(None, use_errno=True)

    def call(want, what, *args):
        r = getattr(libc, args[0])(*args[1:])
        got = ctypes.get_errno() if r else 0
        if got != want:
            fail('%s: %s: %s, not %s' % (name, what, os.strerror(got), os.strerror(want)))
        return not r

    path, size = M + '/swap', 4 << 20
    head = bytearray(4096)
    struct.pack_into('<3I', head, 1024, 1, size // 4096 - 1, 0)
    head[4086:] = b'SWAPSPACE2'
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
    os.ftruncate(fd, size)
    os.pwrite(fd, head, 0)
    call(errno.EINVAL, 'swap to a hole', 'swapon', path.encode(), 0)
    fallocate(fd, 0, 0, size)
    run('sync')
    arg = bytearray(struct.pack('<QQIIII', 0, 1 << 60, 0, 0, 200, 0) + bytes(56 * 200))
    fcntl.ioctl(fd, 0xC020660B, arg)
    for i in range(struct.unpack_from('<I', arg, 20)[0]):
        logical, physical, n = struct.unpack_from('<QQQ', arg, 32 + 56 * i)
        for off in 0, n - 1024:
            block, = struct.unpack('<i', fcntl.ioctl(fd, 1, struct.pack('<i', (logical + off) // 1024)))
            if block != (physical + off) // 1024:
                fail('%s: FIBMAP: %d, not %d' % (name, block, (physical + off) // 1024))
    if call(0, 'swapon', 'swapon', path.encode(), 0):
        data = os.urandom(1 << 20) * 3
        m = mmap.mmap(-1, len(data), mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
        m[:] = data
        m.madvise(21)                       # MADV_PAGEOUT
        used = int(open('/proc/swaps').read().split('\n')[1].split()[3])
        if used < 1024:
            fail('%s: only %d KB in the swap file' % (name, used))
        for what, f in (('write', lambda: os.pwrite(fd, b'x', 0)), ('truncate', lambda: os.ftruncate(fd, 0)),
                        ('hole', lambda: fallocate(fd, PUNCH | KEEP, 0, 1 << 20))):
            try:
                f()
                fail('%s: %s of a swap file' % (name, what))
            except OSError as e:
                if e.errno != errno.ETXTBSY:
                    fail('%s: %s of a swap file: %s' % (name, what, e))
        if m[:] != data:
            fail(name + ': something else comes back from the swap file')
        m.madvise(21)
        call(0, 'swapoff', 'swapoff', path.encode())
        if m[:] != data:
            fail(name + ': something else comes back with swapoff')
        m.close()
    os.close(fd)
    os.unlink(path)
    umount()
    judge(get(len(old)), name + ' with a swap file')
    print('%s: swapped %d KB' % (name, used), flush=True)

def swap_frag(name, old, opts):
    """The end of a swap file must not be in a frag, as other files are in that block too"""
    put(old)
    if not mount(opts):
        return
    libc = ctypes.CDLL(None, use_errno=True)
    n = 0
    for f in files():
        size = len(f.data)
        if size < 2 * PG or not os.stat(f.path).st_blocks % 16:
            continue
        head = bytearray(4096)
        struct.pack_into('<3I', head, 1024, 1, size // 4096 - 1, 0)
        head[4086:] = b'SWAPSPACE2'
        with open(f.path, 'r+b', buffering=0) as fd:
            os.pwrite(fd.fileno(), head, 0)
        f.data[:4096] = head
        if not os.stat(f.path).st_blocks % 16:
            fail('%s: %s has no frag any more' % (name, f.path))
        if not libc.swapon(f.path.encode(), 0):
            fail('%s: swapon takes %s, which has a frag' % (name, f.path))
            libc.swapoff(f.path.encode())
        elif ctypes.get_errno() != errno.EINVAL:
            fail('%s: swapon of %s: %s' % (name, f.path, os.strerror(ctypes.get_errno())))
        f.check(name + ', swapon with a frag')
        # With a page in place of the frag it is a good one, if it has no holes
        os.truncate(f.path, size + 1)
        f.data += bytes(1)
        run('sync')
        if not libc.swapon(f.path.encode(), 0):
            n += 1
            if libc.swapoff(f.path.encode()):
                fail('%s: swapoff of %s' % (name, f.path))
        f.check(name + ', swapon without a frag')
    umount()
    judge(get(len(old)), name + ' with frags in swap files')
    if not n:
        fail(name + ': no file was good for swap without its frag')
    print('%s: %d files are good for swap without their frag' % (name, n), flush=True)

def shut_down(rnd, name, old, opts):
    """After a shutdown nothing is possible, and the next mount finds what was synced. The first two ways of it store
    all before. The last one is that the device goes away."""
    virtio = os.path.basename(os.path.realpath('/sys/block/%s/device' % os.path.basename(VDA)))
    def driver(what):
        with open('/sys/bus/virtio/drivers/virtio_blk/' + what, 'w') as f:
            f.write(virtio)
    put(old)
    for mode in 0, 1, 2, 2, 3:
        if not mount(opts):
            return
        pool = files()
        what = '%s, shutdown %d' % (name, mode)
        for i in range(30):
            rnd.choice(pool).op(rnd)
        run('sync')
        then = [(bytes(f.data), f.owner) for f in pool]
        changed = set()
        for i in range(15):
            f = rnd.choice(pool)
            f.op(rnd)
            changed.add(f)
        path = pool[0].path
        fd = os.open(path, os.O_RDWR)
        top = os.open(M, os.O_RDONLY)
        if mode < 3:
            fcntl.ioctl(top, 0x8004587d, struct.pack('<I', mode))
        else:
            driver('unbind')
        for call, text in ((lambda: os.pread(fd, 100, 0), 'read'), (lambda: os.pwrite(fd, b'x', 0), 'write'),
                           (lambda: os.fsync(fd), 'fsync'), (lambda: os.ftruncate(fd, 5), 'truncate'),
                           (lambda: os.fchmod(fd, 0o600), 'chmod'), (lambda: fallocate(fd, 0, 0, 1 << 20), 'fallocate'),
                           (lambda: os.listdir(top), 'list'), (lambda: os.stat(M + '/no such file'), 'lookup')):
            try:
                call()
                fail('%s: %s is possible' % (what, text))
            except OSError as e:
                if e.errno != errno.EIO:
                    fail('%s: %s: %s' % (what, text, e))
        # Once more is no error
        for again in 0, 1, 2:
            fcntl.ioctl(top, 0x8004587d, struct.pack('<I', again))
        if run('mount', '-o', 'remount,ro', M).returncode == 0:
            fail(what + ': a remount says that all is stored')
        os.close(fd)
        os.close(top)
        umount()
        if mode == 3:
            driver('bind')
            while not os.path.exists(VDA):
                time.sleep(0.1)
        img = get(len(old))
        judge(img, what, True, False)
        if not mount(opts):
            return
        for f, (f.data, f.owner) in zip(pool, then if mode >= 2 else [(bytes(f.data), f.owner) for f in pool]):
            if mode >= 2 and f in changed:
                f.check_crash(what)
            else:
                f.check(what)
        umount()
        judge(get(len(old)), what + ', after the next mount', True)
    print(name + ': shut down', flush=True)

def fsx(rnd, name, old, opts, direct=()):
    put(old)
    if not mount(opts):
        return
    f = files()[0]
    r = run('/xfstests/ltp/fsx', '-q', '-N', '15000', '-l', '600000', '-S', str(rnd.randrange(1, 1 << 30)), *direct,
            '-P', '/tmp', f.path)
    if r.returncode:
        fail('%s: fsx: %s' % (name, r.stdout[-1500:]))
    os.truncate(f.path, os.path.getsize(f.path))    # it can reserve space behind the end
    umount()
    judge(get(len(old)), name + ' after fsx')

class Names:
    """New files, directories, links and others, and what they should be"""
    def __init__(self, dirs):
        self.all = {}                       # by path, hard links have the same dict
        self.dirs = dirs                    # that can be changed
        self.count = 0
        self.gone = {}                      # what was removed
        self.open = []                      # and is still open
        self.moved = set()                  # every path that a rename has changed
        os.umask(0)

    def name(self, rnd):
        self.count += 1
        n = rnd.choice((rnd.randrange(1, 12), rnd.randrange(1, 40), rnd.randrange(1, 256)))
        name = ('n%x' % self.count).encode()   # not a name of the image
        fill = bytes(rnd.choice(b'abcXYZ.-_ \xe4\xf6\xff\x01') for i in range(max(n - len(name) - 1, 0)))
        return os.fsdecode(name + b'-' + fill if fill else name)

    def op(self, rnd, kind=None):
        kinds = ['file', 'file', 'file', 'empty', 'dir', 'symlink', 'long symlink', 'link', 'node']
        kind = kind or rnd.choice(kinds + ['rename'] * 4 + ['remove'] * (4 if len(self.all) < self.many else 14))
        if kind == 'remove':
            return self.remove(rnd)
        if kind == 'rename':
            return self.rename(rnd)
        d = rnd.choice(self.dirs)
        path = os.path.join(d, self.name(rnd))
        me = rnd.choice(((0, 0), (0, 0), (1000, 100), (70000, 15), (5000000, 170)))
        want = {'uid': me[0], 'gid': me[1], 'mode': 0, 'links': 1, 'data': None}
        if os.stat(d).st_mode & stat.S_ISGID:
            want['gid'] = os.stat(d).st_gid
        fine = {p for p, w in self.all.items() if stat.S_ISREG(w['mode'])}
        try:
            os.setegid(me[1])
            fsuid(me[0])                    # who has all rights anyway
            if kind == 'link' and fine:
                old = rnd.choice(sorted(fine))
                os.link(old, path)
                want = self.all[old]
                want['links'] += 1
            elif kind == 'dir':
                mode = rnd.choice((0o755, 0o700, 0o2775))
                os.mkdir(path, mode & 0o777)
                want['mode'], want['links'] = stat.S_IFDIR | mode & 0o777, 2
                if os.stat(d).st_mode & stat.S_ISGID:
                    want['mode'] |= stat.S_ISGID
                if mode & stat.S_ISGID:
                    os.chmod(path, mode)
                    want['mode'] |= mode
                self.dirs.append(path)
                if d in self.all:
                    self.all[d]['links'] += 1
            elif 'symlink' in kind:
                n = rnd.choice((1, 259, 260)) if kind == 'symlink' else rnd.choice((261, 1022, 1023))
                want['data'] = '/'.join(['%x' % self.count] * 4096)[:n]
                want['mode'] = stat.S_IFLNK | 0o777
                try:
                    # Tru64 could not follow it
                    os.symlink((want['data'] * 1024)[:1024], path)
                    fail('%s: a symbolic link that is too long' % path)
                    os.unlink(path)
                except OSError as e:
                    if e.errno != errno.ENAMETOOLONG:
                        raise
                os.symlink(want['data'], path)
            elif kind == 'node':
                what = rnd.choice((stat.S_IFCHR, stat.S_IFBLK, stat.S_IFIFO, stat.S_IFSOCK))
                want['mode'] = what | 0o640
                if what in (stat.S_IFCHR, stat.S_IFBLK):
                    want['data'] = os.makedev(rnd.randrange(4096), rnd.randrange(1 << 20))
                    if os.major(want['data']) == 0 or rnd.random() < 0.2:
                        want['data'] = os.makedev(0, rnd.randrange(256))
                        try:
                            # An old number for Tru64, with 8 bits for each half
                            os.mknod(path, want['mode'], os.makedev(0, rnd.randrange(256, 1 << 20)))
                            fail(path + ': a device number that Tru64 reads as another')
                            os.unlink(path)
                        except OSError as e:
                            if e.errno != errno.EINVAL:
                                raise
                os.mknod(path, want['mode'], want['data'] or 0)
            else:
                want['mode'] = stat.S_IFREG | rnd.choice((0o644, 0o600, 0o755))
                want['data'] = b'' if kind == 'empty' else pattern(rnd, path, 0, rnd.randrange(1, 30000))
                fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, want['mode'] & 0o777)
                self.all[path] = want
                if os.write(fd, want['data']) != len(want['data']):
                    fail('%s: short write' % path)
                os.close(fd)
            self.all[path] = want
            want['ino'] = os.lstat(path).st_ino
        finally:
            fsuid(0)
            os.setegid(0)

    many = 150

    def remove(self, rnd, path=None):
        path = path or rnd.choice(sorted(self.all) or [None])
        if not path:
            return
        w = self.all[path]
        if stat.S_ISDIR(w['mode']):
            try:
                os.rmdir(path)
            except OSError as e:
                if e.errno != errno.ENOTEMPTY or not os.listdir(path):
                    raise
                return
            if any(os.path.dirname(p) == path for p in self.all):
                fail('%r was not empty' % path[-80:])
            self.dirs.remove(path)
            d = self.all.get(os.path.dirname(path))
            if d:
                d['links'] -= 1
        else:
            fd = None
            if stat.S_ISREG(w['mode']) and w['links'] == 1 and rnd.random() < 0.2:
                fd = os.open(path, os.O_RDWR)
            os.unlink(path)
            w['links'] -= 1
            if fd is not None:
                self.open.append((fd, path, bytearray(w['data'])))
        self.gone[path] = self.all.pop(path)
        if len(self.open) > 5 or rnd.random() < 0.02:
            self.close(rnd)

    def rename(self, rnd):
        if len(self.all) < 3:
            return
        a, flag = rnd.choice(sorted(self.all)), rnd.choice((0, 0, 0, 0, 1, 2))     # NOREPLACE, EXCHANGE
        b = os.path.join(rnd.choice(self.dirs), self.name(rnd))
        if flag == 2 or rnd.random() < 0.4:
            b = rnd.choice(sorted(self.all))
        if a == b:
            return
        x, y = self.all[a], self.all.get(b)
        is_dir = [w and stat.S_ISDIR(w['mode']) for w in (x, y)]
        want = 0
        if y and flag == 1:
            want = errno.EEXIST
        elif b.startswith(a + '/'):
            want = errno.EINVAL
        elif a.startswith(b + '/'):
            want = errno.EINVAL if flag == 2 else errno.ENOTEMPTY
        elif y and not flag and x is not y:
            if is_dir[1] and not is_dir[0]:
                want = errno.EISDIR
            elif is_dir[0] and not is_dir[1]:
                want = errno.ENOTDIR
            elif is_dir[1] and any(os.path.dirname(p) == b for p in self.all):
                want = errno.ENOTEMPTY
        libc = ctypes.CDLL(None, use_errno=True)
        got = ctypes.get_errno() if libc.renameat2(-100, os.fsencode(a), -100, os.fsencode(b), flag) else 0
        if got != want:
            if got == errno.ENOSPC:
                raise OSError(got, 'rename')
            fail('rename %d of %r to %r: %s, not %s' % (flag, a[-60:], b[-60:], os.strerror(got), os.strerror(want)))
            return
        if want or (x is y and not flag):
            return                          # two names of a file stay as they are
        if y and not flag:
            y['links'] -= 1
            del self.all[b]
            if is_dir[1]:
                self.dirs.remove(b)
        for path, n in (a, is_dir[1] - is_dir[0] if flag == 2 else -bool(is_dir[0])), \
                (b, (is_dir[0] - is_dir[1] if flag == 2 else bool(is_dir[0]) - bool(is_dir[1]))):
            d = self.all.get(os.path.dirname(path))
            if d:
                d['links'] += n
        def new(path):
            for old, to in ((a, b), (b, a)) if flag == 2 else ((a, b),):
                if path == old or path.startswith(old + '/'):
                    self.moved |= {path, to + path[len(old):]}
                    return to + path[len(old):]
            return path
        self.all = {new(p): w for p, w in self.all.items()}
        self.dirs = [new(p) for p in self.dirs]
        if flag != 2:
            self.gone[a] = x

    def close(self, rnd=None):
        """Files without a name are files as before"""
        while self.open:
            fd, path, data = self.open.pop()
            if rnd and rnd.random() < 0.5:
                new = pattern(rnd, path, len(data), rnd.randrange(1, 40000))
                os.pwrite(fd, new, len(data))
                data += new
                os.fsync(fd)
                run('sh', '-c', 'echo 1 > /proc/sys/vm/drop_caches')
            st = os.fstat(fd)
            if os.pread(fd, len(data) + 1, 0) != data or st.st_nlink:
                fail('%r: open without a name, %d links' % (path[-80:], st.st_nlink))
            os.close(fd)

    def check(self, what, some=None):
        """@some: only these have to be right, and others can be there"""
        for path in some if some is not None else self.all:
            w = self.all[path]
            try:
                st = os.lstat(path)
                have = {'uid': st.st_uid, 'gid': st.st_gid, 'mode': st.st_mode, 'links': st.st_nlink,
                        'ino': st.st_ino, 'data': None}
                if stat.S_ISREG(st.st_mode):
                    with open(path, 'rb') as f:
                        have['data'] = f.read()
                elif stat.S_ISLNK(st.st_mode):
                    have['data'] = os.readlink(path)
                elif stat.S_ISCHR(st.st_mode) or stat.S_ISBLK(st.st_mode):
                    have['data'] = st.st_rdev
            except OSError as e:
                have = {'error': str(e)}
            wrong = [k for k in have if have[k] != w.get(k) and not (some is not None and k == 'links')]
            if wrong:
                fail('%s: %r: %s' % (what, path[-80:], ', '.join('%s is %.60r, not %.60r' % (
                     k, have[k], w.get(k)) for k in wrong)))
                return
        if some is None:
            found = {os.path.join(d, n) for d in self.dirs for n in os.listdir(d)}
            for path in found & self.gone.keys() - self.all.keys():
                fail('%s: %r is still there' % (what, path[-80:]))
                return
            for path in found ^ self.all.keys():
                if path in self.all or path not in self.before:
                    fail('%s: %r is %sin its directory' % (what, path[-80:], 'not ' if path in self.all else ''))
                    return

    def start(self):
        self.before = {os.path.join(d, n) for d in self.dirs for n in os.listdir(d)}

def fsuid(uid):
    """The owner of new files. root keeps its rights."""
    ctypes.CDLL(None).setfsuid(ctypes.c_uint(uid))
    if uid:                                 # which took the rights for files away
        capability(True)

def capability(on):
    """CAP_CHOWN to CAP_FSETID, CAP_MKNOD"""
    libc = ctypes.CDLL(None, use_errno=True)
    head = struct.pack('<Ii', 0x20080522, 0)
    have = ctypes.create_string_buffer(24)
    libc.capget(head, have)
    e = list(struct.unpack('<6I', have.raw))
    e[0] |= e[1] & (0x1f | 1 << 27)
    if libc.capset(head, struct.pack('<6I', *e)):
        sys.exit('FAIL: capset')

def dirs_of(name):
    """Some that were there before"""
    out = [M]
    for d, dirs, names in os.walk(M):
        out += [os.path.join(d, n) for n in sorted(dirs) if n != '.tags']
    return out[:5]

def new_names(rnd, name, old, opts, count):
    """As histories(), with new names"""
    put(old)
    if not mount(opts):
        return
    n = Names(dirs_of(name))
    n.start()
    for half in range(2):
        for i in range(count):
            n.op(rnd)
            if rnd.random() < 0.02:
                run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        n.check(name)
        if not half:
            run('sync')
            crash = get(len(old))
            want = copy.deepcopy((n.all, n.dirs, n.gone))
            still = len(n.open)
    n.close()
    umount()
    clean = get(len(old))
    judge(clean, name + ' with new names')
    keep(clean, name + '-names')
    keep(crash, name + '-names-crashed')
    if mount(opts.replace('tru64_write', 'norecovery')):
        n.check(name + ' new names, unmounted')
        umount()
    total = len(n.all)
    n.all, n.dirs, n.gone = want
    if os.access('/images/recover', os.X_OK):
        img = hp_recovery(crash, name)
        if img:
            judge(img, name + ' new names, recovery of HP', deleted=True)
            put(img)
            if mount(opts.replace('tru64_write', 'norecovery')):
                n.check(name + ' new names, after the recovery of HP')
                umount()
    put(crash)
    if mount(opts):
        n.check(name + ' new names, after a crash')
        for i in range(50):                 # goes on as if nothing had been
            n.op(rnd)
        n.check(name + ' more new names after a crash')
        n.close()
        umount()
        judge(get(len(old)), name + ' more new names after a crash')
    print('%s: %d names, %d removed, %d directories, %d deleted files in the crash' % (
          name, total, len(n.gone), len(n.dirs), still), flush=True)

def many_names(rnd, name, old, opts):
    """One large directory, and more tags than the first eight pages have"""
    put(old)
    if not mount(opts):
        return
    top = M + '/many'
    os.mkdir(top)
    kids = []
    for k in range(4):
        pid = os.fork()
        if not pid:
            for i in range(2200):
                fd = os.open('%s/%d-%s' % (top, k * 10000 + i, 'x' * (i % 50)), os.O_CREAT | os.O_EXCL)
                os.close(fd)
            os._exit(0)
        kids.append(pid)
    for pid in kids:
        if os.waitpid(pid, 0)[1]:
            fail(name + ': many names')
    want = sorted('%d-%s' % (k * 10000 + i, 'x' * (i % 50)) for k in range(4) for i in range(2200))
    for again in range(2):
        if sorted(os.listdir(top)) != want:
            fail('%s: not all of the many names, %d' % (name, len(os.listdir(top))))
        inos = {os.stat(top + '/' + x).st_ino for x in want}
        if len(inos) != len(want):
            fail('%s: %d inode numbers for %d files' % (name, len(inos), len(want)))
        try:
            os.mkdir(top + '/' + want[77])
            fail(name + ': the same name twice')
        except FileExistsError:
            pass
        run('sync')
        if not again:
            crash = get(len(old))
        umount()
        if not again:
            judge(get(len(old)), name + ' many names')
            if not mount(opts):
                return
    img = hp_recovery(crash, name) if os.access('/images/recover', os.X_OK) else None
    if img:
        judge(img, name + ' many names, recovery of HP')
    print('%s: %d names in one directory, up to file %d' % (name, len(want), max(inos)), flush=True)

def names_together(rnd, name, old, opts, seconds):
    """Several programs, in the same directories"""
    put(old)
    if not mount(opts):
        return
    end = time.monotonic() + seconds
    kids = []
    dirs = dirs_of(name)            # not those of the other programs
    before = bad
    for k in range(4):
        pid = os.fork()
        if pid:
            kids.append(pid)
            continue
        code = 1
        try:
            r, n = random.Random(rnd.random() + k), Names(list(dirs))
            n.name = lambda r, name=n.name: 'p%d-' % k + name(r)[:200]
            ops = 0
            while time.monotonic() < end and ops < 500:     # the volumes are small
                n.op(r)
                ops += 1
            while True:
                n.check(name + ' names together', list(n.all))
                n.close(r)
                if time.monotonic() >= end:
                    break
            code = bad != before
        except BaseException as e:
            print('names together: %r' % e, flush=True)
        os._exit(code)
    while time.monotonic() < end:
        run('sync')
        if run('fsfreeze', '-f', M).returncode or run('fsfreeze', '-u', M).returncode:
            fail('freeze')
        run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        run('ls', '-lR', M)
        time.sleep(0.05)
    for pid in kids:
        if os.waitpid(pid, 0)[1]:
            fail(name + ': names together')
    umount()
    judge(get(len(old)), name + ' names together')

def names_full(rnd, name, old, opts):
    put(old)
    if not mount(opts):
        return
    f = files()[0].path
    with open(f, 'r+b', buffering=0) as fd:
        try:
            while True:
                fd.write(bytes(1 << 16))
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
    n = Names([M])
    n.start()
    kinds = {}
    for i in range(3000):
        kind = rnd.choice(('empty', 'dir', 'symlink', 'long symlink', 'node'))
        try:
            n.op(rnd, kind)
            kinds.setdefault(kind, [0, 0])[0] += 1
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            kinds.setdefault(kind, [0, 0])[1] += 1
    if not kinds['dir'][1]:
        fail(name + ': always room for directories')
    n.check(name + ' names on a full volume')
    os.truncate(f, 0)
    for i in range(100):
        n.op(rnd)
    n.check(name + ' names, not full any more')
    n.close()
    umount()
    judge(get(len(old)), name + ' names on a full volume')
    print('%s: full, made and failed: %s' % (name, kinds), flush=True)

def remove_all(name, old, opts):
    """What Tru64 has made, as far as that is possible"""
    put(old)
    if not mount(opts):
        return
    free, kinds = os.statvfs(M).f_bfree, {}
    for d, dirs, names in os.walk(M, topdown=False):
        for n in names + dirs:
            path = os.path.join(d, n)
            is_dir = os.path.isdir(path) and not os.path.islink(path)
            try:
                (os.rmdir if is_dir else os.unlink)(path)
                kinds['removed'] = kinds.get('removed', 0) + 1
                if os.path.lexists(path):
                    fail('%s: %s is still there' % (name, path))
            except OSError as e:
                if e.errno not in ((errno.EACCES,) if n == '.tags' else (errno.EOPNOTSUPP, errno.ENOTEMPTY)):
                    fail('%s: %s: %s' % (name, path, e))
                kinds[errno.errorcode[e.errno]] = kinds.get(errno.errorcode[e.errno], 0) + 1
    run('sync')
    crash = get(len(old))
    freed = os.statvfs(M).f_bfree - free
    umount()
    judge(get(len(old)), name + ' all removed')
    img = hp_recovery(crash, name) if os.access('/images/recover', os.X_OK) else None
    if img:
        judge(img, name + ' all removed, recovery of HP')
    print('%s: all removed: %s, %d blocks' % (name, kinds, freed), flush=True)
    if not kinds.get('removed') or freed <= 0:
        fail(name + ': nothing was removed')

def mcell_of(img, tag):
    """The page of the BMT, the first mcell of a file there, and its record of extents"""
    for b, first, end in reserved(img, 4):
        for page in range(first, end):
            at = b + (page - first) * PG
            for c in range(32):
                cell = at + 16 + c * 292
                if struct.unpack_from('<I', img, cell + 8)[0] != tag or struct.unpack_from('<i', img, cell + 16)[0] <= 0:
                    continue
                rec = cell + 24
                while rec < cell + 292:
                    size, kind = struct.unpack_from('<HB', img, rec)
                    if kind == 1:
                        return at, cell, rec + 4
                    if not kind or not size:
                        break
                    rec += (size + 3) // 4 * 4
    raise ValueError('no file %d' % tag)

def few_links(name, old, opts):
    """A directory with a link count that is too small, which is only made up here, does not lose a subdirectory"""
    put(old)
    if not mount(opts):
        return
    libc = ctypes.CDLL(None, use_errno=True)
    few, other = M + '/new-few', M + '/new-other'
    for d in few, few + '/one', few + '/two', other, other + '/three':
        os.mkdir(d)
    open(other + '/file', 'w').close()
    tag = os.stat(few).st_ino
    umount()
    img = bytearray(get(len(old)))
    page, cell, xtnts = mcell_of(img, tag)
    rec = cell + 24
    while struct.unpack_from('<HB', img, rec)[1] != 255:        # the stat data
        rec += (struct.unpack_from('<H', img, rec)[0] + 3) // 4 * 4
    if struct.unpack_from('<I', img, rec + 4 + 76)[0] != 4:
        sys.exit('FAIL: no link count')
    for links in 0, 1, 2:
        struct.pack_into('<I', img, rec + 4 + 76, links)
        put(bytes(img))
        if not mount(opts):
            return
        for what, a, b, flag in (('out of it', few + '/one', other + '/one', 0),
                                 ('inside', few + '/one', few + '/two', 0),
                                 ('over one in it', other + '/three', few + '/two', 0),
                                 ('exchanged', few + '/one', other + '/file', 2),
                                 ('exchanged, other way', other + '/file', few + '/one', 2)):
            got = ctypes.get_errno() if libc.renameat2(-100, os.fsencode(a), -100, os.fsencode(b), flag) else 0
            if got != errno.EUCLEAN:
                fail('%s: rename %s with %d links: %s' % (name, what, links, os.strerror(got)))
        if sorted(os.listdir(few)) != ['one', 'two'] or os.stat(few).st_nlink != links:
            fail('%s: a directory with %d links has changed' % (name, links))
        # It can still get one
        os.rename(other + '/three', few + '/three')
        umount()

def file_flags(name, old, opts):
    """chattr and lsattr: the flags that BSD has too, in the stat data"""
    GET, SET = 0x80086601, 0x40086602
    SYNC, IMMUTABLE, APPEND, NODUMP, NOATIME = 8, 16, 32, 64, 128
    UF_NODUMP, UF_IMMUTABLE, ARCHIVED, SF_IMMUTABLE, SF_APPEND = 1, 2, 0x10000, 0x20000, 0x40000
    def have(path):
        fd = os.open(path, os.O_RDONLY)
        try:
            return struct.unpack('<I', fcntl.ioctl(fd, GET, bytes(8))[:4])[0]
        finally:
            os.close(fd)
    def chattr(path, flags, sync=False):
        fd = os.open(path, os.O_RDONLY)
        try:
            fcntl.ioctl(fd, SET, struct.pack('<Q', flags))
            if sync:
                os.fsync(fd)
        finally:
            os.close(fd)
    def refused(want, what, f, *args):
        try:
            f(*args)
        except OSError as e:
            if e.errno != want:
                fail('%s: %s: %s' % (name, what, e))
        else:
            fail('%s: %s: no error' % (name, what))
    def stored(img, tag):
        rec = mcell_of(img, tag)[1] + 24
        while struct.unpack_from('<HB', img, rec)[1] != 255:
            rec += (struct.unpack_from('<H', img, rec)[0] + 3) // 4 * 4
        return rec + 4 + 56
    put(old)
    if not mount(opts):
        return
    d = M + '/new-flags'
    os.mkdir(d)
    want = {d + '/i': IMMUTABLE, d + '/a': APPEND, d + '/d': NODUMP, d + '/all': IMMUTABLE | APPEND | NODUMP,
            d + '/none': 0, d + '/dir-i': IMMUTABLE, d + '/dir-a': APPEND}
    for p in want:
        if 'dir' in p:
            os.mkdir(p)
            open(p + '/old', 'w').close()
        else:
            with open(p, 'w') as f:
                f.write('old')
        if have(p):
            fail('%s: a new file has flags' % name)
    tags = {p: os.stat(p).st_ino for p in want}
    os.symlink('none', d + '/link')
    link = os.lstat(d + '/link').st_ino
    quota = os.stat(M + '/quota.user').st_ino
    for p in want:
        chattr(p, want[p], True)
    crash = get(len(old))
    def check(what):
        for p in want:
            if have(p) != want[p]:
                fail('%s%s: %s has flags %x' % (name, what, p, have(p)))
        for p in '/i', '/all':
            refused(errno.EPERM, 'write to ' + p + what, open, d + p, 'a')
            refused(errno.EPERM, 'delete ' + p + what, os.unlink, d + p)
            refused(errno.EPERM, 'chmod of ' + p + what, os.chmod, d + p, 0o600)
            refused(errno.EPERM, 'attribute of ' + p + what, os.setxattr, d + p, 'user.x', b'1')
        refused(errno.EPERM, 'truncate of a' + what, os.truncate, d + '/a', 0)
        refused(errno.EPERM, 'no append to a' + what, open, d + '/a', 'r+')
        with open(d + '/a', 'a') as f:
            f.write('+')
        refused(errno.EPERM, 'new file in dir-i' + what, open, d + '/dir-i/new', 'w')
        refused(errno.EPERM, 'delete in dir-a' + what, os.unlink, d + '/dir-a/old')
        open(d + '/dir-a/new', 'w').close()
        refused(errno.EOPNOTSUPP, 'other flags' + what, chattr, d + '/none', NOATIME | SYNC)
        refused(errno.EPERM, 'flags of a quota file' + what, chattr, M + '/quota.user', NODUMP)
    check('')
    umount()
    clean = get(len(old))
    judge(clean, name + ', flags')
    for img, what in (clean, ' after a mount'), (crash, ' after a crash'):
        put(img)
        if not mount(opts):
            continue
        check(what)
        umount()
    img = bytearray(clean)
    for p, x in want.items():
        bits = sum(b for a, b in ((IMMUTABLE, SF_IMMUTABLE), (APPEND, SF_APPEND), (NODUMP, UF_NODUMP)) if x & a)
        if struct.unpack_from('<I', img, stored(img, tags[p]))[0] != bits:
            fail('%s: %s: wrong flags on the volume' % (name, p))
    # A flag of the user from Tru64, and one that Linux does not know, which stays
    at = stored(img, tags[d + '/none'])
    struct.pack_into('<I', img, at, UF_IMMUTABLE | ARCHIVED)
    # Nothing on Linux could take it from a link
    struct.pack_into('<I', img, stored(img, link), SF_IMMUTABLE)
    # Or from a quota file
    struct.pack_into('<I', img, stored(img, quota), SF_IMMUTABLE | SF_APPEND)
    put(bytes(img))
    if not mount(opts):
        return
    if have(d + '/none') != IMMUTABLE:
        fail('%s: flags of Tru64: %x' % (name, have(d + '/none')))
    os.unlink(d + '/link')
    mode = os.stat(M + '/quota.user').st_mode & 0o7777
    for m in mode ^ 0o040, mode:
        os.chmod(M + '/quota.user', m)
    # Another flag does not make it one that only root can take away
    chattr(d + '/none', IMMUTABLE | NODUMP)
    umount()
    img = get(len(old))
    if struct.unpack_from('<I', img, stored(img, tags[d + '/none']))[0] != UF_IMMUTABLE | UF_NODUMP | ARCHIVED:
        fail('%s: the flag of the owner is another one' % name)
    if not mount(opts):
        return
    chattr(d + '/none', 0)
    with open(d + '/none', 'a') as f:
        f.write('+')
    for p in want:
        chattr(p, 0)
    shutil.rmtree(d + '/dir-i')
    umount()
    img = get(len(old))
    if struct.unpack_from('<I', img, stored(img, tags[d + '/none']))[0] != ARCHIVED:
        fail('%s: a flag that Linux does not know is lost' % name)
    judge(img, name + ', flags taken away')
    # On a read-only mount they can be read
    put(clean)
    if mount(opts.replace('tru64_write,', '')):
        if have(d + '/i') != IMMUTABLE or have(d + '/dir-a') != APPEND:
            fail('%s: no flags on a read-only mount' % name)
        refused(errno.EROFS, 'flags on a read-only mount', chattr, d + '/i', 0)
        umount()
    print('%s, flags: %d files' % (name, len(want)), flush=True)

def handle(path):
    """What an NFS server gives to a client: type and bytes"""
    libc = ctypes.CDLL(None, use_errno=True)
    buf = ctypes.create_string_buffer(struct.pack('<Ii', 128, 0) + bytes(128), 136)
    if libc.name_to_handle_at(-100, os.fsencode(path), buf, ctypes.byref(ctypes.c_int()), 0):
        raise OSError(ctypes.get_errno(), 'name_to_handle_at')
    size, kind = struct.unpack_from('<Ii', buf.raw)
    return kind, buf.raw[8:8 + size]

def by_handle(h, flags=os.O_RDONLY):
    libc = ctypes.CDLL(None, use_errno=True)
    root = os.open(M, os.O_RDONLY)
    try:
        fd = libc.open_by_handle_at(root, struct.pack('<Ii', len(h[1]), h[0]) + h[1], flags)
        if fd < 0:
            raise OSError(ctypes.get_errno(), 'open_by_handle_at')
        return fd
    finally:
        os.close(root)

def handles(rnd, name, old, opts):
    """File handles: of files that are there, that are gone, and made up"""
    def stale(h, what):
        try:
            os.close(by_handle(h))
        except OSError as e:
            if e.errno != errno.ESTALE:
                fail('%s, handle of %s: %s' % (name, what, e))
        else:
            fail('%s, handle of %s: no error' % (name, what))
    def same(h, path, what):
        try:
            fd = by_handle(h)
        except OSError as e:
            return fail('%s, handle of %s%s: %s' % (name, path, what, e))
        got = os.fstat(fd)
        os.close(fd)
        if got.st_ino != os.lstat(path).st_ino or got.st_mode != os.lstat(path).st_mode:
            fail('%s, handle of %s%s: another file' % (name, path, what))
    put(old)
    if not mount(opts):
        return
    top = M + '/new-handles'
    os.makedirs(top + '/a/b/c')
    for p in '/f', '/a/f', '/a/b/f', '/a/b/c/f', '/gone', '/open':
        with open(top + p, 'w') as f:
            f.write(p)
    paths = [os.path.join(d, n) for d, dirs, names in os.walk(M) for n in dirs + names]
    all_of = {p: handle(p) for p in [M] + paths if not os.path.islink(p)}
    for p, h in all_of.items():
        same(h, p, '')
    gone, still = all_of.pop(top + '/gone'), all_of.pop(top + '/open')
    os.unlink(top + '/gone')
    stale(gone, 'a deleted file')
    with open(top + '/open', 'r+') as f:
        os.unlink(top + '/open')
        fd = by_handle(still)
        if os.read(fd, 9) != b'/open':
            fail(name + ', handle of an open file without a name: other contents')
        os.close(fd)
    stale(still, 'a file that was open without a name')
    # New files get the tags of the old ones
    for i in range(50):
        open(top + '/again%d' % i, 'w').close()
    stale(gone, 'a tag with a new file')
    os.rename(top + '/a/b', top + '/moved')
    all_of = {p.replace(top + '/a/b', top + '/moved'): h for p, h in all_of.items()}
    for ro in False, True:
        umount()
        if not mount(opts.replace('tru64_write,', '') if ro else opts):
            return
        some = list(all_of.items())
        rnd.shuffle(some)                   # the lowest directories first or last
        for p, h in some:
            same(h, p, ' after a mount')
        stale(gone, 'a deleted file after a mount')
        # Made up: all tags and sequence numbers, other filesets, and none of it is damage
        kind, h = all_of[top]
        fset = h[:8]
        for tag in range(0, 300):
            for seq in 0, 0x8001, 0x8002, 1, 0xffffffff:
                try:
                    os.close(by_handle((kind & 0xff, fset + struct.pack('<II', tag, seq))))
                except OSError as e:
                    if e.errno not in (errno.ESTALE, errno.ENXIO, errno.ELOOP):
                        fail('%s, handle with tag %d, %x: %s' % (name, tag, seq, e))
        for bad_one in (struct.pack('<II', 77, 0x8001) + h[8:], h[:4] + b'\1\0\0\0' + h[8:], h[:12], b''):
            try:
                os.close(by_handle((kind & 0xff, bad_one)))
            except OSError as e:
                if e.errno not in (errno.ESTALE, errno.EINVAL):
                    fail('%s, handle %s: %s' % (name, bad_one.hex(), e))
            else:
                fail('%s, handle %s: no error' % (name, bad_one.hex()))
        if 'corrupt' in run('dmesg').stdout:
            fail('%s, handles: damage: %s' % (name, run('dmesg').stdout[-300:]))
    umount()
    # Handles of files that come and go at the same time
    if not mount(opts):
        return
    for d in 'hand-one', 'hand-two':
        os.mkdir(M + '/' + d)
    kids = []
    for d in 'hand-one', 'hand-two':
        pid = os.fork()
        if not pid:
            end = time.monotonic() + 8
            i = 0
            while time.monotonic() < end:
                p = M + '/%s/%d' % (d, i % 7)
                i += 1
                try:
                    with open(p, 'x') as f:
                        f.write('x')
                except FileExistsError:
                    os.unlink(p)
            os._exit(0)
        kids.append(pid)
    # A directory goes, and then the one that it was in
    pid = os.fork()
    if not pid:
        end = time.monotonic() + 8
        while time.monotonic() < end:
            os.makedirs(M + '/hand-dir/in')
            os.removedirs(M + '/hand-dir/in')
        os._exit(0)
    kids.append(pid)
    kind, h = handle(M + '/hand-one')
    first, seqs = struct.unpack_from('<I', h, 8)[0], set()
    opened, end = 0, time.monotonic() + 8
    while time.monotonic() < end:
        for p in M + '/hand-one/3', M + '/hand-two/3', M + '/hand-dir/in':
            try:
                seqs.add(struct.unpack_from('<I', handle(p)[1], 12)[0])
            except OSError:
                pass
        for tag in range(first, first + 20):
            for seq in list(seqs)[-4:]:
                try:
                    os.close(by_handle((kind & 0xff, h[:8] + struct.pack('<II', tag, seq))))
                    opened += 1
                except OSError as e:
                    # ENOMEM: the file is being made, so nobody has its handle yet
                    if e.errno not in (errno.ESTALE, errno.ENOMEM):
                        fail('%s, handles together: %s' % (name, e))
                        break
    for pid in kids:
        if os.waitpid(pid, 0)[1]:
            fail(name + ', handles together: a program failed')
    if 'corrupt' in run('dmesg').stdout:
        fail('%s, handles together: damage: %s' % (name, run('dmesg').stdout[-300:]))
    umount()
    judge(get(len(old)), name + ', handles')
    print('%s, handles: %d files, %d opened while files come and go' % (name, len(all_of), opened), flush=True)

def tags_stay(name, old, opts):
    """Nothing but a lookup is allowed in .tags, and it cannot be removed"""
    put(old)
    if not mount(opts):
        return
    tags = M + '/.tags'
    before = os.stat(tags)
    os.mkdir(M + '/other')
    for what, call in (('rmdir of it', lambda: os.rmdir(tags)), ('mkdir', lambda: os.mkdir(tags + '/d')),
                       ('rename', lambda: os.rename(tags, M + '/else')),
                       ('rename over it', lambda: os.rename(M + '/other', tags)),
                       ('rename into it', lambda: os.rename(M + '/other', tags + '/other')),
                       ('a file', lambda: os.close(os.open(tags + '/f', os.O_CREAT | os.O_WRONLY)))):
        try:
            call()
            fail('%s: .tags: %s worked' % (name, what))
        except OSError as e:
            if e.errno != errno.EACCES:
                fail('%s: .tags: %s: %s' % (name, what, e))
    os.mkdir(M + '/new-dir')                    # would get its number
    if os.stat(tags).st_ino != before.st_ino or os.stat(M + '/new-dir').st_ino == before.st_ino:
        fail(name + ': .tags has another number')
    umount()
    judge(get(len(old)), name + ' .tags')

def empty_records(name, old, opts):
    """Extent records without blocks, which are only made up here, go with the
    file. HP's checker takes them for an error, so Tru64 does not make them. A
    symbolic link whose block belongs to the BMT is not removed."""
    put(old)
    if not mount(opts):
        return
    for n in 'one', 'two':
        open(M + '/new-' + n, 'w').close()
    os.symlink('x' * 1000, M + '/new-link')
    tag, tag_link = os.stat(M + '/new-one').st_ino, os.lstat(M + '/new-link').st_ino
    umount()
    img = bytearray(get(len(old)))
    page, cell, xtnts = mcell_of(img, tag)
    free, pages, count, number = struct.unpack_from('<4I', img, page)
    if count < 2 or free >> 5 != number & (1 << 27) - 1:
        print(name + ': no free mcell next to the file')
        return
    new = page + 16 + (free & 31) * 292
    struct.pack_into('<I', img, page, struct.unpack_from('<I', img, new)[0])
    struct.pack_into('<I', img, page + 8, count - 1)
    img[new:new + 292] = bytes(292)
    img[new + 8:new + 24] = img[cell + 8:cell + 24]
    struct.pack_into('<HBBHHII', img, new + 24, 4 + 4 + 32 * 8, 5, 0, 16, 1, 0, 0xffffffff)
    struct.pack_into('<II', img, xtnts + 4, 1, free)
    struct.pack_into('<H', img, xtnts + 56, 2)
    put(bytes(img))
    if not mount(opts):
        return
    os.unlink(M + '/new-one')
    run('sync')
    crash = get(len(old))
    umount()
    if 'not free yet' in run('dmesg').stdout:
        fail(name + ': the file with an empty record was not freed')
    judge(get(len(old)), name + ' empty record')
    judge(crash, name + ' empty record, crash', True, False, empty=True)

    # The extent of the link
    bmt = reserved(img, 4)[-1][0] // 512
    img = bytearray(get(len(old)))
    struct.pack_into('<I', img, mcell_of(img, tag_link)[2] + 64, bmt)
    put(bytes(img))
    if run('mount', '-w', '-t', 'advfs', '-o', opts, VDA, M).returncode:
        return
    try:
        os.unlink(M + '/new-link')
        fail(name + ': a link with a block of the BMT was removed')
    except OSError:
        pass
    run('umount', M)
    if get(PG, off=bmt * 512) != bytes(img[bmt * 512:bmt * 512 + PG]) or \
            bmt * 512 // PG in free_pages(get(len(old))):
        fail(name + ': the BMT was changed or freed')

def record_behind(name, old, opts):
    """A file whose record of extents is not in its first mcell, which is only
    made up here, stays, and so do the ones that are deleted after it"""
    put(old)
    if not mount(opts):
        return
    for n in 'one', 'two':
        open(M + '/new-' + n, 'w').close()
    tag = os.stat(M + '/new-one').st_ino
    umount()
    img = bytearray(get(len(old)))
    page, cell, xtnts = mcell_of(img, tag)
    free, pages, count, number = struct.unpack_from('<4I', img, page)
    if count < 2 or free >> 5 != number & (1 << 27) - 1 or struct.unpack_from('<H', img, cell + 4)[0]:
        print(name + ': no free mcell next to the file')
        return
    new = page + 16 + (free & 31) * 292
    struct.pack_into('<I', img, page, struct.unpack_from('<I', img, new)[0])
    struct.pack_into('<I', img, page + 8, count - 1)
    size = struct.unpack_from('<H', img, xtnts - 4)[0]
    img[new:new + 292] = bytes(292)
    img[new + 8:new + 24] = img[cell + 8:cell + 24]
    img[new + 24:new + 24 + size] = img[xtnts - 4:xtnts - 4 + size]
    img[xtnts - 2] = 250
    struct.pack_into('<IH', img, cell, free, 1)
    put(bytes(img))
    if not mount(opts):
        return
    try:
        os.unlink(M + '/new-one')
        fail(name + ': a file with its extents behind the first mcell was removed')
    except OSError as e:
        if e.errno != errno.EOPNOTSUPP:
            fail('%s: extents behind the first mcell: %s' % (name, e))
    os.unlink(M + '/new-two')
    umount()
    if 'not free yet' in run('dmesg').stdout:
        fail(name + ': a file was not freed')

def unlink_mapped(name, old, opts, seconds=20):
    """Writes through a mapping give a file blocks while its name goes"""
    put(old)
    if not mount(opts):
        return
    path, n, end = M + '/new-mapped', 0, time.monotonic() + seconds
    pages = min(300, len(free_pages(old)) // 3)
    while time.monotonic() < end:
        with open(path, 'w+b') as fd:
            os.truncate(path, 2 * pages * PG)
            for k in range(0, pages, 2):
                os.pwrite(fd.fileno(), b'x', 2 * k * PG)
            m = mmap.mmap(fd.fileno(), 2 * pages * PG)
            ready, go = os.pipe()
            pid = os.fork()
            if not pid:
                os.write(go, b'x')
                for k in range(1, pages, 2):
                    m[2 * k * PG] = 1
                os._exit(0)
            os.read(ready, 1)
            time.sleep(n % 7 / 1000)
            os.unlink(path)
            if os.waitpid(pid, 0)[1]:
                fail(name + ': the write through a mapping ended')
            m.close()
            os.close(ready)
            os.close(go)
        n += 1
    umount()
    print('%s: %d mapped files without a name' % (name, n), flush=True)
    judge(get(len(old)), name + ' mapped')

def names_refused(name, img, fileset):
    """What cannot be changed yet stays as it is"""
    put(img)
    if not mount('tru64_write,fileset=' + fileset):
        return
    kinds = {}
    for d in [M] + [os.path.join(d, n) for d, dirs, names in os.walk(M) for n in dirs if n != '.tags']:
        for call in (lambda: os.mkdir(d + '/new'), lambda: os.symlink('x', d + '/link')):
            try:
                call()
                kinds['made'] = kinds.get('made', 0) + 1
            except OSError as e:
                if e.errno != errno.EOPNOTSUPP:
                    fail('%s: %s: %s' % (name, d, e))
                kinds['refused'] = kinds.get('refused', 0) + 1
                if set(os.listdir(d)) & {'new', 'link'}:
                    fail('%s: a new name in %s' % (name, d))
    umount()
    judge(get(len(img)), name + ' names')
    print('%s: %s' % (name, kinds), flush=True)
    if not kinds.get('refused'):
        fail(name + ': nothing was refused')

FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8

def recorded(dev):
    """What dm-log-writes has seen: flags, offset, data or the name of a mark"""
    global recorded_end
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
        recorded_end = f.tell()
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
            was = bad
            for flags, off, data in log[n:stop]:
                if not flags & MARK:
                    disk[off:off + len(data)] = data
            n = stop
            crash = bytes(disk)
            what = '%s, crash after write %d of %d' % (name, n, len(log))
            img = None
            if os.access('/images/recover', os.X_OK):
                img = hp_recovery(crash, what)
                if img:
                    judge(img, what + ', recovery of HP', True, not done % 4)
            new = repair(crash, what, img)
            if done % 2:
                crash, what = new, what + ', after fsck_advfs -y'
            put(crash, have)
            have = None
            if not mount(opts):
                keep_crash(old, crash, stop)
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
            if bad != was:
                keep_crash(old, crash, stop)
            done += 1
    print('%s%s: %d crashes in %d writes, %d records, %d writes to the RBMT' %
          (name, ', nearly full' if tight else '', done, len(log), len(fua), len(rbmt)), flush=True)

def tree():
    """All names with their file and its links"""
    out = {}
    for d, dirs, names in os.walk(M):
        if '.tags' in dirs:
            dirs.remove('.tags')
        for x in dirs + names:
            path = os.path.join(d, x)
            if not path.startswith(M + '/large-'):
                st = os.lstat(path)
                out[path] = st.st_ino, stat.S_IFMT(st.st_mode), st.st_nlink
    return out

def name_crashes(rnd, name, old, opts, count, seconds):
    """As crashes(), with new names. Those that were synced are there, and of the
    others all or nothing: the names are those after one of the changes."""
    put(old)
    size = len(old) // 512
    if run('dmsetup', 'create', 'lw', '--table', '0 %d log-writes %s %s' % (size, VDA, VDB)).returncode:
        sys.exit('FAIL: no dm-log-writes')
    if not mount(opts, LW):
        return
    n = Names(dirs_of(name))
    n.start()
    marks, states = [], [tree()]
    for i in range(count):
        run('sync')
        run('dmsetup', 'message', 'lw', '0', 'mark', 'm%d' % i)
        marks.append((list(n.all), set(n.gone), len(states) - 1))
        for k in range(300 if i == count // 2 else rnd.randrange(1, 40)):
            n.op(rnd)
            states.append(tree())
            if not rnd.randrange(10):
                fd = os.open(rnd.choice(n.dirs), os.O_RDONLY)
                os.fsync(fd)
                os.close(fd)
        if i % 5 == 2:
            # Its end takes many transactions
            path = '%s/large-%d' % (M, i)
            with open(path, 'wb', buffering=0) as f:
                for k in range(0, 600, 2):
                    f.seek(k * PG)
                    f.write(b'large')
            run('sync')
            os.unlink(path)
    n.close()
    umount()
    run('dmsetup', 'remove', 'lw')
    log = recorded(VDB)
    at = [i for i, x in enumerate(log) if x[0] & MARK]
    fua = [i + 1 for i, x in enumerate(log) if x[0] & FUA and i > at[0]]
    points = set(rnd.choice(fua) for i in range(60)) | set(rnd.randrange(at[0] + 1, len(log)) for i in range(60))
    points = rnd.sample(sorted(points), min(len(points), 90))
    end = time.monotonic() + seconds
    done, have = 0, None
    for some in [sorted(points[k::3]) for k in range(3)]:
        disk, pos = bytearray(old), 0
        for stop in some:
            if time.monotonic() > end or bad > 5:
                break
            was = bad
            for flags, off, data in log[pos:stop]:
                if not flags & MARK:
                    disk[off:off + len(data)] = data
            pos = stop
            crash = bytes(disk)
            what = '%s, new names, crash after write %d of %d' % (name, pos, len(log))
            img = None
            if os.access('/images/recover', os.X_OK):
                img = hp_recovery(crash, what)
                if img:
                    judge(img, what + ', recovery of HP', True, not done % 4, True)
            new = repair(crash, what, img)
            if done % 2:
                crash, what = new, what + ', after fsck_advfs -y'
            put(crash, have)
            have = None
            if not mount(opts):
                keep_crash(old, crash, stop)
                continue
            k = max(i for i in range(count) if at[i] < pos)
            ever = {**n.gone, **n.all}
            now = tree()
            some = states[marks[k][2]:marks[k + 1][2] + 1 if k + 1 < count else None]
            if now not in some:
                best = min((set(now.items()) ^ set(x.items()) for x in some), key=len)
                fail('%s: names as after none of the %d changes: %s' % (what, len(some), sorted(best)[:6]))
            n.check(what, [p for p in marks[k][0] if p in n.all and p not in n.moved])
            for path in marks[k][1] - n.moved:
                if os.path.lexists(path):
                    fail('%s: %r is still there' % (what, path[-80:]))
            for d in n.dirs + [p for p, w in n.gone.items() if stat.S_ISDIR(w['mode'])]:
                for x in os.listdir(d) if os.path.isdir(d) else ():
                    path = os.path.join(d, x)
                    if path in n.before or path in n.moved or path.startswith(M + '/large-'):
                        continue
                    st, w = os.lstat(path), ever.get(path)
                    if not w or st.st_ino != w['ino'] or stat.S_IFMT(st.st_mode) != stat.S_IFMT(w['mode']):
                        fail('%s: %r is wrong' % (what, path[-80:]))
                    elif stat.S_ISREG(st.st_mode):
                        with open(path, 'rb') as f:
                            data = f.read()
                        if any(a != b and a for a, b in zip(data, w['data'])) or len(data) > len(w['data']):
                            fail('%s: %r has something else in it' % (what, path[-80:]))
                    elif stat.S_ISLNK(st.st_mode) and os.readlink(path) != w['data']:
                        fail('%s: %r has another target' % (what, path[-80:]))
            for i in range(3):              # with the tags and blocks of those that are gone
                os.mkdir('%s/after-%d' % (M, i))
            umount()
            have = get(len(old))
            judge(have, what, True, False)
            if bad != was:
                keep_crash(old, crash, stop)
            done += 1
    print('%s, new names: %d crashes in %d writes, %d records' % (name, done, len(log), len(fua)), flush=True)

def all_files():
    out = []
    for d, dirs, names in os.walk(M):
        for n in dirs + names:
            st = os.lstat(os.path.join(d, n))
            out.append((os.path.join(d, n), st.st_ino, st.st_mode, st.st_nlink, st.st_size, st.st_mtime_ns))
    return sorted(out)

def log_after_gap(rnd, name, old, opts):
    """A crash has lost a page of the log, and then many changes follow. HP's
    recovery looks for the end of the log with a binary search, in a new log
    at the pages 255, 127, 63 and so on and the ones behind them. So it must
    not find the place of the missing page there."""
    if not os.access('/images/recover', os.X_OK):
        return
    def record():
        if run('dmsetup', 'create', 'lw', '--table', '0 %d log-writes %s %s' % (len(old) // 512, VDA, VDB)).returncode:
            sys.exit('FAIL: no dm-log-writes')
        if mount(opts, LW):
            return True
        run('dmsetup', 'remove', 'lw')
    put(old)
    if not record():
        return
    for i in range(1200):
        os.mkdir('%s/before-%d' % (M, i))
        if i % 200 == 199:
            run('sync')
    umount()
    run('dmsetup', 'remove', 'lw')
    places = [b + k * PG for b, first, end in reserved(old, 3) for k in range(end - first)]
    index = {at: i for i, at in enumerate(places)}
    # The pages of each record: {number of the record: {page: data}}, and its first write
    records, first, log = {}, {}, recorded(VDB)
    for i, (flags, off, data) in enumerate(log):
        if flags & MARK:
            continue
        for at in range(off, off + len(data), PG):
            if at in index:
                page = data[at - off:at - off + PG]
                w = struct.unpack_from('<12I', page, 32)
                number = w[7] if w[11] & 0x7fffffff else w[10]
                first.setdefault(number, i)
                records.setdefault(number, {})[index[at]] = page
    cases = [(n, p) for n, r in records.items() for p in (63, 64, 127, 128, 255, 256)
             if p in r and min(r) < p < max(r) and len(r) == max(r) - min(r) + 1]
    if not cases:
        print('%s: no record is at a page that HP looks at' % name, flush=True)
    for number, lost in cases[:2]:
        r = records[number]
        img = bytearray(old)
        for flags, off, data in log[:first[number]]:
            if not flags & MARK:
                img[off:off + len(data)] = data
        for p, page in r.items():
            if p != lost:
                img[places[p]:places[p] + PG] = page
        what = '%s, page %d of a record in %d to %d is missing' % (name, lost, min(r), max(r))
        put(bytes(img))
        if not record():
            continue
        states = [all_files()]
        for i in range(12):
            for k in range(rnd.randrange(1, 60)):
                os.mkdir('%s/after-%d-%d' % (M, i, k))
            run('sync')
            run('dmsetup', 'message', 'lw', '0', 'mark', 'after-%d' % i)
            states.append(all_files())
        umount()
        run('dmsetup', 'remove', 'lw')
        n, wrong, written = 0, 0, []
        for flags, off, data in recorded(VDB):
            if not flags & MARK:
                img[off:off + len(data)] = data
                written += [index[at] for at in range(off, off + len(data), PG) if at in index]
                continue
            if data.startswith('after-'):
                n += 1
            else:
                data = 'unmounted'
            have = hp_recovery(bytes(img), '%s, %s' % (what, data))
            if not have:
                continue
            put(have)
            if not mount(opts.replace('tru64_write,', '')):
                continue
            now = all_files()
            umount()
            if now != states[n]:
                wrong += 1
                print('%s, %s, log up to page %d: %d files after the recovery of HP, not %d' %
                      (what, data, written[-1], len(now), len(states[n])), flush=True)
        print('%s: the first page written then is %d, the last one %d' % (what, written[0], written[-1]), flush=True)
        if wrong:
            fail('%s: the recovery of HP gives other files in %d cases' % (what, wrong))

def log_gap(rnd, name, old, opts):
    """A crash has lost a page in the middle of the last write to the log. The
    first record of the next mount must not damage that log either, if the
    power fails while it is written."""
    def recorder():
        if run('dmsetup', 'create', 'lw', '--table', '0 %d log-writes %s %s' %
               (len(old) // 512, VDA, VDB)).returncode:
            sys.exit('FAIL: no dm-log-writes')
    put(old)
    recorder()
    if not mount(opts, LW):
        return
    for i in range(500):
        os.mkdir('%s/gap-%d' % (M, i))
    run('sync')
    run('dmsetup', 'message', 'lw', '0', 'mark', 'synced')
    umount()
    run('dmsetup', 'remove', 'lw')
    writes = recorded(VDB)
    writes = writes[:next(i for i, x in enumerate(writes) if x[0] & MARK and x[2] == 'synced')]
    after = bytearray(old)
    for flags, off, data in writes:
        after[off:off + len(data)] = data
    places = [b + k * PG for b, first, end in reserved(old, 3) for k in range(end - first)]
    def number(img, at):
        return struct.unpack_from('<I', img, at)[0]
    # The last pages of the log, the newest one first. Those of one write to it have a segment from the page before.
    new = sorted((at for at in places if old[at:at + PG] != after[at:at + PG]), key=lambda at: -number(after, at))
    many = 1
    while many < len(new) and struct.unpack_from('<I', after, new[many - 1] + 32 + 44)[0] & 0x7fffffff:
        many += 1
    if many < 4:
        fail('%s: the last record is in %d pages of the log only' % (name, many))
        return
    # What was on the disk when it was written
    before = bytearray(old)
    for flags, off, data in writes:
        if any(at < off + len(data) and off < at + PG for at in new[:many]):
            break
        before[off:off + len(data)] = data
    cuts = 0
    for back in sorted({1, 2, many - 2}):
        img = bytearray(before)
        for at in new[:many]:
            if at != new[back]:
                img[at:at + PG] = after[at:at + PG]
        img = bytes(img)
        what = '%s, %d of %d pages of the log behind a missing one' % (name, back, many)
        put(img)
        if not mount(opts.replace('tru64_write,', '')):
            continue
        want = all_files()
        umount()
        recorder()
        if not mount(opts, LW):
            run('dmsetup', 'remove', 'lw')
            continue
        umount()
        run('dmsetup', 'remove', 'lw')
        log = recorded(VDB)
        disk = bytearray(img)
        for flags, off, data in log:
            if flags & MARK:
                continue
            if any(at < off + len(data) and off < at + PG for at in places):
                break
            disk[off:off + len(data)] = data
        else:
            fail(what + ': the mount has written no record')
            continue
        print('%s: the record goes to page %d, the newest one is %d, the missing one %d' %
              (what, places.index(off), places.index(new[0]), places.index(new[back])), flush=True)
        # Some of the blocks have been written
        blocks = range(len(data) // 512)
        some = rnd.sample([set(blocks[:1]), set(blocks[1:]), set(blocks[:8]), set(blocks[8:]), set(blocks[:-1])], 2) + \
            [{b for b in blocks if rnd.randrange(2)}]
        for k, part in enumerate(some):
            if bad > 8:
                return
            torn = bytearray(disk)
            for b in part:
                torn[off + b * 512:off + b * 512 + 512] = data[b * 512:b * 512 + 512]
            torn = bytes(torn)
            each = '%s, then blocks %s of the next record' % (what, ' '.join(map(str, sorted(part))))
            if os.access('/images/recover', os.X_OK):
                have = hp_recovery(torn, each)
                if have:
                    judge(have, each + ', recovery of HP', True, not k, True, True)
            # fsck_advfs refuses such a log until now, so only what is there after a mount has to be right for it
            put(torn)
            for o in opts.replace('tru64_write,', ''), opts:
                if mount(o):
                    if all_files() != want:
                        fail('%s: other files with -o %s' % (each, o))
                    umount()
            judge(get(len(old)), each + ', mounted', True, False)
            cuts += 1
    print('%s: %d cuts in the first record' % (name, cuts), flush=True)

class Attrs:
    """Extended attributes of files and directories: {path: {name: value}}"""
    def __init__(self):
        self.all = {}
        for d, dirs, names in os.walk(M):
            if '.tags' in dirs:
                dirs.remove('.tags')
            for x in ['.'] + names:
                path = os.path.join(d, x)
                if not os.path.islink(path) and (x == '.' or os.path.isfile(path)):
                    self.all[path] = self.read(path)
        some = sorted(self.all, key=lambda p: (not self.all[p], p))[:12]
        self.all = {p: self.all[p] for p in some}

    def read(self, path):
        return {n: os.getxattr(path, n) for n in os.listxattr(path)}

    def tree(self):
        return {p: self.read(p) for p in self.all}

    @staticmethod
    def room(name):
        """Name and value have 1548 bytes, and each is a multiple of 8"""
        return (1548 - (len(name) - len('user.') + 1 + 7) // 8 * 8) // 8 * 8

    @staticmethod
    def judged(name, size):
        """fixfdmn takes the header of a record for data. So it misses an mcell, and removes all attributes of a file, if
        only 4 bytes of one are in its last mcell. Tru64 writes them like that."""
        n = (len(name) - len('user.') + 1 + 7) // 8 * 8 + (size + 7) // 8 * 8
        return n if n not in (240, 744, 1248) else 0

    def op(self, rnd):
        path = rnd.choice(list(self.all))
        have = self.all[path]
        mine = [n for n in have if not n.startswith('user.DEC_')]
        kind = rnd.choice(('new', 'new', 'replace', 'replace', 'same size', 'remove', 'remove', 'data', 'chmod', 'errors'))
        # The name takes 8 to 256 bytes, and with more than 130 it gets mcells for itself
        size = rnd.choice((0, 1, 8, rnd.randrange(130), rnd.randrange(130), rnd.randrange(90, 240), rnd.randrange(1290), 1292))
        if kind == 'new' and len(mine) < 40:
            name = 'user.' + 'n%x' % rnd.randrange(1 << 32) + 'x' * rnd.choice((0, 0, 0, 3, 9, 100, 240))
            size = min(size, self.room(name))
            if not self.judged(name, size):
                size -= 8
            os.setxattr(path, name, value := rnd.randbytes(size), rnd.choice((0, os.XATTR_CREATE)))
            have[name] = value
        elif kind in ('replace', 'same size') and mine:
            name = rnd.choice(mine)
            size = len(have[name]) if kind == 'same size' else min(size, self.room(name))
            if not self.judged(name, size):
                size -= 8
            os.setxattr(path, name, value := rnd.randbytes(size), rnd.choice((0, os.XATTR_REPLACE)))
            have[name] = value
        elif kind == 'remove' and mine:
            name = rnd.choice(mine)
            os.removexattr(path, name)
            del have[name]
        elif kind == 'data' and os.path.isfile(path) and 'quota.' not in path:
            with open(path, 'r+b') as f:
                f.write(b'data')
        elif kind == 'chmod':
            acl = any(n.startswith('user.DEC_') for n in have)
            mode = stat.S_IMODE(os.stat(path).st_mode) ^ 0o020
            self.refused(errno.EOPNOTSUPP if acl else 0, lambda: os.chmod(path, mode), 'chmod of ' + path)
        elif kind == 'errors':
            self.refused(errno.ENOSPC, lambda: os.setxattr(path, 'user.long', bytes(1537)), 'too long')
            self.refused(errno.ENODATA, lambda: os.setxattr(path, 'user.none', b'x', os.XATTR_REPLACE), 'replace')
            self.refused(errno.ENODATA, lambda: os.removexattr(path, 'user.none'), 'remove')
            self.refused(errno.EPERM, lambda: os.setxattr(path, 'user.DEC_ACL_ACC', b'x'), 'an ACL')
            self.refused(errno.EPERM, lambda: os.removexattr(path, 'user.DEC_ACL_ACC'), 'the end of an ACL')
            # rwx for the owner, nothing for others: Tru64 would not enforce it
            acl = struct.pack('<I' + 'HHI' * 3, 2, 1, 7, 0xffffffff, 4, 0, 0xffffffff, 32, 0, 0xffffffff)
            for n in 'trusted.x', 'security.x', 'system.posix_acl_access', 'system.posix_acl_default':
                self.refused(errno.EOPNOTSUPP, lambda: os.setxattr(path, n, acl), n)
            for name in mine[:1]:
                self.refused(errno.EEXIST, lambda: os.setxattr(path, name, b'x', os.XATTR_CREATE), 'create')
        return path

    def refused(self, want, call, what):
        try:
            call()
            got = 0
        except OSError as e:
            got = e.errno
        if got != want:
            fail('%s: error %s, not %s' % (what, errno.errorcode.get(got), errno.errorcode.get(want)))

    def check(self, what):
        for path, want in self.all.items():
            have = self.read(path)
            if have != want:
                diff = [n for n in have.keys() | want.keys() if have.get(n) != want.get(n)]
                fail('%s: %s: %d of %d attributes: %s' % (what, path, len(diff), len(want), sorted(diff)[0][:40]))

def attrs(rnd, name, old, opts, count):
    put(old)
    if not mount(opts):
        return
    a = Attrs()
    # All lengths around the borders between small and large, and between mcells
    path = M + '/lengths'
    open(path, 'w').close()
    a.all[path] = {}
    borders = [-1, 0, 1, 7, 8, 9] + [x + d for x in (122, 228, 236 + 244, 236 + 2 * 252, 236 + 4 * 252, 1536) for d in (-9, -8, -7, -1, 0, 1)]
    for size in borders:
        if 0 <= size <= 1536 and a.judged('user.l%d' % size, size):
            os.setxattr(path, 'user.l%d' % size, value := rnd.randbytes(size))
            a.all[path]['user.l%d' % size] = value
    a.check(name + ' lengths')
    # Somebody reads while they change
    reader = os.fork()
    if not reader:
        while True:
            for p in a.all:
                try:
                    for n in os.listxattr(p):
                        try:
                            os.getxattr(p, n)
                        except OSError as e:
                            if e.errno not in (errno.ENODATA, errno.ERANGE):
                                raise
                except OSError as e:
                    if e.errno != errno.ERANGE:
                        print('FAIL: reader: %s' % e, flush=True)
                        os._exit(1)
    for i in range(count):
        a.op(rnd)
        if rnd.random() < 0.02:
            run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        if rnd.random() < 0.02:
            a.check(name + ' attributes')
        if i == count // 2:
            run('sync')
            crash, want = get(len(old)), copy.deepcopy(a.all)
    if os.waitpid(reader, os.WNOHANG)[0]:
        fail(name + ': the reader has ended')
    else:
        os.kill(reader, 9)
        os.waitpid(reader, 0)
    a.check(name + ' attributes')
    umount()
    clean = get(len(old))
    judge(clean, name + ' attributes')
    keep(clean, name + '-attrs')
    if mount(opts.replace('tru64_write', 'norecovery')):
        a.check(name + ' attributes, unmounted')
        umount()
    a.all = want
    if os.access('/images/recover', os.X_OK):
        img = hp_recovery(crash, name)
        if img:
            judge(img, name + ' attributes, recovery of HP', deleted=True)
            put(img)
            if mount(opts.replace('tru64_write', 'norecovery')):
                a.check(name + ' attributes, after the recovery of HP')
                umount()
    put(crash)
    if mount(opts):
        a.check(name + ' attributes, after a crash')
        # Nothing of them stays after the files
        os.unlink(path)
        del a.all[path]
        for i in range(400):
            a.op(rnd)
        many = M + '/crowd'
        os.mkdir(many)
        a.all[many] = {}
        for i in range(600):
            os.setxattr(many, 'user.many%d' % i, value := b'%d' % i * 40)
            a.all[many]['user.many%d' % i] = value
        a.check(name + ' many attributes')
        a.refused(errno.ENOSPC, lambda: [os.setxattr(many, 'user.more%d' % i, bytes(1400)) for i in range(1000)], 'no end')
        a.all[many] = a.read(many)
        # Without them the mcells are free again
        for n in list(a.all[many]):
            os.removexattr(many, n)
        os.rmdir(many)
        del a.all[many]
        a.check(name + ' more attributes after a crash')
        umount()
        judge(get(len(old)), name + ' more attributes after a crash')
    print('%s: %d attributes of %d files' % (name, sum(len(x) for x in a.all.values()), len(a.all)), flush=True)

def damaged_attrs(name, old, opts):
    """Records of attributes with wrong lengths, and mcells of another file, are errors. Flags of users stay."""
    put(old)
    if not mount(opts):
        return
    path, names, size = M + '/damaged', ['user.dmg%02d' % i for i in range(8)], 72
    open(path, 'w').close()
    for n in names:
        os.setxattr(path, n, n.encode() * 9)        # 100 bytes each
    tag = os.stat(path).st_ino
    umount()
    good = get(len(old))
    places = {}
    for b, first, end in reserved(good, 4):
        for cell in (b + p * PG + 16 + c * 292 for p in range(end - first) for c in range(28)):
            if struct.unpack_from('<I', good, cell + 8)[0] != tag or struct.unpack_from('<i', good, cell + 16)[0] <= 0:
                continue
            off = 0
            while off <= 264:
                n, kind = struct.unpack_from('<HB', good, cell + 24 + off)
                if not kind:
                    break
                if kind == 19:
                    places.setdefault(cell, []).append((off, n, 'user.' + good[cell + 24 + off + 28:].split(b'\0', 1)[0][:20].decode()))
                off += (n + 3) // 4 * 4
    # The mcell that only has attributes, with two of them
    two = [(c, p) for c, p in places.items() if len(p) == 2 and p[0][0] == 0]
    if not two:
        fail('%s: no mcell with two attributes: %s' % (name, places))
        return
    cell, ((_, _, one), (off, _, _)) = two[0]
    rec, deleted = cell + 24, 1 << 57
    head = lambda n: struct.pack('<HBBQ', n, 19, 0, deleted)
    for what, at, data in (('length 0', off, head(0)), ('length 4', off, head(4)), ('length 27', off, head(27)),
                           ('a length behind the mcell', off, head(264 - off + 8)),
                           ('a header at the end', off, head(264 - off)),
                           ('another number', -16 + 4, struct.pack('<I', 0x4321)), ('another fileset', -8, struct.pack('<I', 77))):
        img = bytearray(good)
        img[rec + at:rec + at + len(data)] = data
        if what == 'a header at the end':
            img[rec + 264:rec + 268] = struct.pack('<HBB', 4, 19, 0)
        put(bytes(img))
        if not mount(opts):
            continue
        try:
            os.removexattr(path, one)
            fail('%s: removed an attribute beside one with %s' % (name, what))
        except OSError as e:
            if e.errno != errno.EUCLEAN:
                fail('%s: %s: %s' % (name, what, e))
        if at == off and os.getxattr(path, one) != one.encode() * 9:
            fail('%s: %s: another value' % (name, what))
        # Others can be changed, and nothing waits for ever
        beside = M + '/beside'
        open(beside, 'w').close()
        os.setxattr(beside, 'user.a', b'x')
        os.removexattr(beside, 'user.a')
        os.unlink(beside)
        umount(True)
        now = get(len(old))
        if now[rec:rec + 268] != bytes(img[rec:rec + 268]):
            fail('%s: %s: the mcell has changed' % (name, what))
    # Programs of Tru64 can set flags for themselves
    img = bytearray(good)
    img[rec + 4:rec + 11] = bytes(range(1, 8))
    for value in b'y' * size, b'z' * 20, b'z' * 1000:
        put(bytes(img))
        if not mount(opts):
            return
        os.setxattr(path, one, value)
        if os.getxattr(path, one) != value:
            fail(name + ': an attribute with flags: another value')
        umount()
        now, seen = get(len(old)), []
        key = one[5:].encode() + b'\0'
        for b, first, end in reserved(now, 4):
            area = now[b:b + (end - first) * PG]
            i = area.find(key)
            while i >= 0:
                flags, = struct.unpack_from('<Q', area, i - 24)
                if area[i - 26] == 19 and not flags & deleted:
                    seen.append(flags & (1 << 56) - 1)
                i = area.find(key, i + 1)
        if seen != [int.from_bytes(bytes(range(1, 8)), 'little')]:
            fail('%s: flags of an attribute with %d bytes: %s' % (name, len(value), seen))
        judge(now, name + ' flags of an attribute')
    print('%s: damaged attributes' % name, flush=True)

def attr_crashes(rnd, name, old, opts, count, seconds):
    """What was synced is there, and of each change all or nothing"""
    put(old)
    size = len(old) // 512
    if run('dmsetup', 'create', 'lw', '--table', '0 %d log-writes %s %s' % (size, VDA, VDB)).returncode:
        sys.exit('FAIL: no dm-log-writes')
    if not mount(opts, LW):
        return
    a = Attrs()
    marks, states = [], [copy.deepcopy(a.all)]
    for i in range(count):
        run('sync')
        run('dmsetup', 'message', 'lw', '0', 'mark', 'm%d' % i)
        marks.append(len(states) - 1)
        for k in range(rnd.randrange(1, 60)):
            path = a.op(rnd)
            states.append({**states[-1], path: dict(a.all[path])})
            if not rnd.randrange(10):
                fd = os.open(path, os.O_RDONLY)
                os.fsync(fd)
                os.close(fd)
    umount()
    run('dmsetup', 'remove', 'lw')
    log = recorded(VDB)
    at = [i for i, x in enumerate(log) if x[0] & MARK]
    fua = [i + 1 for i, x in enumerate(log) if x[0] & FUA and i > at[0]]
    points = sorted(set(rnd.choice(fua) for i in range(40)) | set(rnd.randrange(at[0] + 1, len(log)) for i in range(40)))
    end = time.monotonic() + seconds
    done, have = 0, None
    for some in [points[k::3] for k in range(3)]:
        disk, pos = bytearray(old), 0
        for stop in some:
            if time.monotonic() > end or bad > 5:
                break
            for flags, off, data in log[pos:stop]:
                if not flags & MARK:
                    disk[off:off + len(data)] = data
            pos = stop
            crash = bytes(disk)
            what = '%s, attributes, crash after write %d of %d' % (name, pos, len(log))
            if os.access('/images/recover', os.X_OK):
                img = hp_recovery(crash, what)
                if img:
                    judge(img, what + ', recovery of HP', True, not done % 4)
            put(crash, have)
            have = None
            if not mount(opts):
                continue
            k = max(i for i in range(count) if at[i] < pos)
            if a.tree() not in states[marks[k]:marks[k + 1] + 1 if k + 1 < count else None]:
                fail(what + ': attributes as after none of the changes')
            umount()
            have = get(len(old))
            judge(have, what, True, False)
            done += 1
    print('%s, attributes: %d crashes in %d writes, %d records' % (name, done, len(log), len(fua)), flush=True)

seed = int(os.environ.get('SEED') or struct.unpack('<I', os.urandom(4))[0])
print('SEED=%d' % seed, 'judges:', *[x for x in ('check.py', 'fixfdmn', 'recover') if os.path.exists('/images/' + x)],
      flush=True)
rnd = random.Random(seed)
# tru64-crash.sh, tru64-names.sh and tru64-names-crash.sh are this file too. A
# copy with one of these in its name only takes that volume.
me = open('/out/test').read()
crash = 'crash' in me
names = 'names' in me
frags = 'frags' in me
attributes = 'attrs' in me
cases = ['v4-frags', 'v4-dirs', 'v4-tags'] if frags else ['v4-proplists', 'v4-basic'] if attributes else ['v4-basic', 'v4-extents', 'v4-sparse']
for name in [c for c in cases if c in me] or cases:
    old = used_up(open('/images/%s.img' % name, 'rb').read())
    opts = 'tru64_write,fileset=' + name[3:]
    t = time.monotonic()
    if attributes:
        if crash:
            attr_crashes(rnd, name, old, opts, 20, 80)
        else:
            attrs(rnd, name, old, opts, 1500)
            damaged_attrs(name, old, opts)
    elif names:
        if crash:
            name_crashes(rnd, name, old, opts, 20, 80)
            log_gap(rnd, name, old, opts)
            log_after_gap(rnd, name, old, opts)
        else:
            new_names(rnd, name, old, opts, 400)
            many_names(rnd, name, old, opts)
            names_together(rnd, name, old, opts, 12)
            names_full(rnd, name, old, opts)
            remove_all(name, old, opts)
            few_links(name, old, opts)
            file_flags(name, old, opts)
            handles(rnd, name, old, opts)
            tags_stay(name, old, opts)
            empty_records(name, old, opts)
            record_behind(name, old, opts)
            unlink_mapped(name, old, opts)
    elif frags and not crash:
        histories(rnd, name, old, opts, 400)
        together(rnd, name, old, opts, 12)
        no_frags(rnd, name, old, opts)
        damaged_groups(name, old, opts)
        deleted_frags(rnd, name, old, opts)
        full_frags(rnd, name, old, opts)
        if name == 'v4-frags':              # the others have no large files with frags
            swap_frag(name, old, opts)
    elif not crash:
        histories(rnd, name, old, opts, 250)
        grow_bmt(rnd, name, old, opts)
        holes(rnd, name, old, opts)
        reserved_full(rnd, name, old, opts)
        together(rnd, name, old, opts, 12)
        shut_down(rnd, name, old, opts)
        swap(name, old, opts)
        fsx(rnd, name, old, opts)
        fsx(rnd, name, old, opts, ('-Z', '-R', '-W', '-r', '512', '-w', '512'))
        full(rnd, name, old, opts)
        tail(name, old, opts)
        hole_cut(name, old, opts)
        stored_behind(name, old, opts)
        damaged(rnd, name, old, opts)
        bad_disk(rnd, name, old, opts)
        slow_disk(rnd, name, old, opts)
        direct_at_end(rnd, name, old, opts)
    else:
        for tight in False, True:
            crashes(rnd, name, old, opts, 25, 40, tight)
    print('%s: %d s' % (name, time.monotonic() - t), flush=True)
if not names and not frags and not attributes and not crash:
    large()
if names and not crash:
    for name in 'v4-dirs', 'v4-proplists':
        if os.path.exists('/images/%s.img' % name):
            names_refused(name, open('/images/%s.img' % name, 'rb').read(), name[3:])
print('%d volumes repaired, %d failures' % (repaired, bad))
sys.exit(bad != 0)
P
python3 -u /tmp/space.py
