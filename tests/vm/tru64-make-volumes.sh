#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Make volumes in the layout of Tru64 with mkfs_advfs -T and the kernel module,
# each with a listing, as cases for tru64-images.sh and tru64-fuse.sh. For
# scripts/qemu-xfstests.sh, which needs disks of 16 GB for all cases (-s 16G):
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh -s 16G <bzImage> \
#       <advfs.ko> tests/vm/tru64-make-volumes.sh
# The volumes are in the directory "volumes" of the results of the test. A copy
# of this script with the names of cases in its name only makes these.
#
# The listing says what the program has written, not what the module reads back.
# Only the lines of the quota files are read back, with a new mount.
#
# CASE-crashed.img is the disk after a sync and before the unmount: many changes
# are only in the log, and CASE-crashed.SET.list is right after a recovery.
#
# The directory of the images can have judges, see tru64-space.sh: check.py from
# tests/tru64-image and HP's fixfdmn.
set -u
umount /mnt/test 2>/dev/null
cat > /tmp/make.py <<'P'
import errno, hashlib, os, random, shutil, stat, subprocess, sys, time
DEV, M, PG, OUT = '/dev/vda', '/mnt/test', 8192, '/out/volumes'
SETNAME = 'made'
bad = 0

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg, flush=True)

def run(*cmd, **kw):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', **kw)

def md5(path):
    h = hashlib.md5()
    with open(path, 'rb') as f:
        while b := f.read(1 << 20):
            h.update(b)
    return h.hexdigest()

class Volume:
    """What is written, kept beside the volume"""
    def __init__(self, name, mb, fileset=SETNAME):
        self.name, self.size, self.set = name, mb << 20, fileset
        self.rnd = random.Random('tru64 ' + name)
        self.all = {}
        run('blkdiscard', '-q', '-f', DEV)
        r = run('/opt/advfs/mkfs_advfs', '-F', '-T', '-s', '%dm' % mb, '-f', fileset, DEV)
        if r.returncode:
            sys.exit('FAIL: %s: mkfs: %s' % (name, r.stdout))
        self.mount('tru64_write')
        self.new('/', 'd', 0o755)
        self.all['/']['nlink'] = os.lstat(M).st_nlink
        self.new('/.tags', 'd', 0o700)

    def mount(self, opts):
        run('dmesg', '-C')
        r = run('mount', '-w' if opts == 'tru64_write' else '-r', '-t', 'advfs', '-o',
                opts + ',fileset=' + self.set, DEV, M)
        if r.returncode:
            sys.exit('FAIL: %s: no mount: %s%s' % (self.name, r.stdout, run('dmesg').stdout[-600:]))

    def new(self, path, kind, mode, data=b'', target=''):
        self.all[path] = dict(kind=kind, mode=mode, uid=0, gid=0, data=data, target=target, id=object(), nlink=None)
        return self.all[path]

    def parent(self, path):
        return os.path.dirname(path) or '/'

    def dir(self, path, mode=0o755):
        os.mkdir(M + path)
        os.chmod(M + path, mode)
        self.new(path, 'd', mode)
        return path

    def file(self, path, data=b'', mode=0o644):
        with open(M + path, 'xb', buffering=0) as f:
            os.fchmod(f.fileno(), mode)
            self.new(path, 'f', mode, bytearray())
            self.put(f, path, 0, data)

    def put(self, f, path, off, data):
        """As much as there is space for. False if not all of it."""
        have = self.all[path]['data']
        done = 0
        err = None
        while done < len(data):
            try:
                done += os.pwrite(f.fileno(), memoryview(data)[done:done + (1 << 20)], off + done)
            except OSError as e:
                if e.errno != errno.ENOSPC:
                    raise
                err = e
                break
        if done:
            if len(have) < off:
                have.extend(bytes(off - len(have)))
            have[off:off + done] = data[:done]
        return not err

    def write(self, path, off, data):
        with open(M + path, 'r+b', buffering=0) as f:
            return self.put(f, path, off, data)

    def truncate(self, path, size):
        os.truncate(M + path, size)
        have = self.all[path]['data']
        del have[size:]
        have.extend(bytes(size - len(have)))

    def link(self, old, new):
        os.link(M + old, M + new, follow_symlinks=False)
        self.all[new] = self.all[old]

    def symlink(self, target, path):
        os.symlink(target, os.fsencode(M + path))
        self.new(path, 'l', 0o777, target.encode(), target)

    def node(self, path, kind, major=0, minor=0):
        fmt = {'c': stat.S_IFCHR, 'b': stat.S_IFBLK, 'p': stat.S_IFIFO, 's': stat.S_IFSOCK}[kind]
        os.mknod(M + path, fmt | 0o640, os.makedev(major, minor))
        os.chmod(M + path, 0o640)
        self.new(path, kind, 0o640, target='%d:%d' % (major, minor) if kind in 'bc' else '')

    def own(self, path, uid, gid):
        os.chown(M + path, uid, gid, follow_symlinks=False)
        e = self.all[path]
        e['uid'], e['gid'] = uid, gid
        if e['kind'] == 'f':
            e['mode'] = stat.S_IMODE(os.lstat(M + path).st_mode)

    def bytes(self, n):
        return self.rnd.randbytes(n)

    def times(self):
        """All of them, directories last, as they are written before"""
        for path in sorted(self.all, reverse=True):
            e = self.all[path]
            if 'mtime' not in e:
                e['mtime'] = self.rnd.randrange(1, 2 ** 31 - 1) * 10 ** 9 + self.rnd.randrange(10 ** 6) * 1000
            os.utime(M + path, ns=(e['mtime'], e['mtime']), follow_symlinks=False)

    def list(self, sizes):
        links = {}
        for path, e in self.all.items():
            links[e['id']] = links.get(e['id'], 0) + 1
        kids = {}
        for path, e in self.all.items():
            if e['kind'] == 'd' and path != '/':
                kids[self.parent(path)] = kids.get(self.parent(path), 0) + 1
        out = {}
        for path, e in self.all.items():
            k = e['kind']
            nlink = links[e['id']] if k != 'd' else 2 + kids.get(path, 0)
            size = sizes[path] if k == 'd' else len(e['data']) if k in 'fl' else 0
            out[path] = '|'.join((path, k, '%04o' % e['mode'], str(e['uid']), str(e['gid']), str(size), str(nlink),
                                  '%d.%09d' % divmod(e['mtime'], 10 ** 9), e['target'],
                                  hashlib.md5(e['data']).hexdigest() if k == 'f' else ''))
        return out

    def save(self, name):
        os.makedirs(OUT, exist_ok=True)
        blank = bytes(1 << 16)
        with open(DEV, 'rb') as f, open('%s/%s.img' % (OUT, name), 'wb') as g:
            left = self.size
            while left:
                b = f.read(min(left, 1 << 16))
                if b == blank[:len(b)]:
                    g.seek(len(b), 1)
                else:
                    g.write(b)
                left -= len(b)
            g.truncate(self.size)

    def write_list(self, name, lines):
        with open('%s/%s.%s.list' % (OUT, name, self.set), 'wb') as f:
            f.write(''.join(l + '\n' for l in sorted(lines.values())).encode())

    def finish(self):
        self.times()
        run('sync')
        sizes = {p: os.lstat(M + p).st_size for p, e in self.all.items() if e['kind'] == 'd'}
        for p, n in sizes.items():
            if not n or n % PG:
                fail('%s: directory %s has %d bytes' % (self.name, p, n))
        run('sh', '-c', 'echo 3 > /proc/sys/vm/drop_caches')
        self.save(self.name + '-crashed')
        quota = self.quota()
        self.umount()
        self.save(self.name)
        self.mount('norecovery')
        lines = self.list(sizes)
        both = {}
        for what, more in ('', self.quota()), ('-crashed', quota):
            self.write_list(self.name + what, {**lines, **more})
        for path in ['/'] + self.rnd.sample(sorted(self.all), min(20, len(self.all))):
            st = os.lstat(M + path)
            got = lines[path].split('|')
            if [str(st.st_size), str(st.st_nlink)] != got[-5:-3]:
                fail('%s: %s has size and links %d %d, not %s' % (self.name, path, st.st_size, st.st_nlink, got[-5:-3]))
        self.umount()
        self.judge()
        used = os.stat('%s/%s.img' % (OUT, self.name)).st_blocks >> 11
        print('%s: %d names, %d MB, of which %d are used' % (self.name, len(self.all), self.size >> 20, used), flush=True)

    def quota(self):
        out = {}
        for n in 'quota.user', 'quota.group':
            st = os.lstat(M + '/' + n)
            out['/' + n] = '/%s|f|%04o|%d|%d|%d|%d|%d.%09d||%s' % (
                n, stat.S_IMODE(st.st_mode), st.st_uid, st.st_gid, st.st_size, st.st_nlink,
                *divmod(st.st_mtime_ns, 10 ** 9), md5(M + '/' + n))
        return out

    def umount(self):
        r = run('umount', M)
        if r.returncode:
            sys.exit('FAIL: umount: ' + r.stdout)
        log = run('dmesg').stdout.replace('files can be damaged or missing', '')
        for word in ('damaged', 'corrupt', 'failed', 'cannot', 'wrong'):
            if word in log:
                fail('%s: messages: %s' % (self.name, log[-500:]))
                break

    def judge(self):
        img = '%s/%s.img' % (OUT, self.name)
        if os.path.exists('/images/check.py') and self.size <= 2 << 30:
            r = run('python3', '/images/check.py', img)
            if r.returncode:
                fail('%s: check.py: %s' % (self.name, r.stdout[-400:]))
        if os.access('/images/fixfdmn', os.X_OK):
            top = '/tmp/judge'
            shutil.rmtree(top, ignore_errors=True)
            os.makedirs(top + '/fdmns/domain')
            os.symlink(img, top + '/fdmns/domain/vol1')
            r = run('/images/fixfdmn', '-n', '-d', top, 'domain', stdin=subprocess.DEVNULL,
                    env=dict(os.environ, ADVFS_FDMNS=top + '/fdmns'))
            log = open(top + '/fixfdmn.domain.log', errors='replace').read()
            found = [l for l in log.splitlines() if l.strip() and not any(x in l for x in (
                '| INFO |', '| SUMMARY |', 'the log is marked as empty', 'rootTagVolume via'))]
            if found or r.returncode or '| Completed' not in log:
                fail('%s: fixfdmn: %d %s' % (self.name, r.returncode, '\n'.join(found)[-600:] or r.stdout[-300:]))

def tree(name):
    """Files of many sizes in many directories, with different owners"""
    v = Volume(name, 512)
    dirs = ['']
    for i in range(150):
        p = v.rnd.choice(dirs[-40:])
        if p.count('/') < 12:
            dirs.append(v.dir('%s/d%d' % (p, i), v.rnd.choice((0o755, 0o700, 0o1777, 0o2775))))
    for i in range(2500):
        p = '%s/f%d' % (v.rnd.choice(dirs), i)
        size = v.rnd.choice((0, 1, 511, 1024, 7168, 7169, PG - 1, PG, PG + 1, 3 * PG, v.rnd.randrange(300000)))
        v.file(p, v.bytes(size), v.rnd.choice((0o644, 0o600, 0o755, 0o444, 0)))
        if i % 5 == 0:
            v.own(p, v.rnd.randrange(300), v.rnd.randrange(60))
    v.finish()

def large_dir(name):
    """One directory of more than a hundred pages without an index"""
    v = Volume(name, 512)
    v.dir('/large')
    for i in range(20000):
        p = '/large/%d-%s' % (i, 'x' * (i * 7 % 60))
        if i % 10:
            v.link('/large/%d-%s' % (i // 10 * 10, 'x' * (i // 10 * 70 % 60)), p)
        else:
            v.file(p, b'%d' % i if i % 100 == 0 else b'')
    v.finish()

def many_files(name):
    """More files than a few pages of tags and of the BMT have"""
    v = Volume(name, 512)
    for d in range(60):
        v.dir('/%d' % d)
        for i in range(500):
            v.file('/%d/%d' % (d, i))
    v.finish()

def names(name):
    """All lengths of a name, and all bytes that a name can have"""
    v = Volume(name, 128)
    v.dir('/lengths')
    for n in range(1, 256):
        v.file('/lengths/' + 'n' * n, b'x' * n)
    v.dir('/utf-8')
    for i in range(400):
        v.file('/utf-8/%s' % ''.join(chr(v.rnd.choice((0xe4, 0x142, 0x3b1, 0x20ac, 0x1f600))) for k in range(1 + i % 60)) + str(i))
    v.dir('/signs')
    for c in range(32, 127):
        if chr(c) not in '/|':
            v.file('/signs/a%cb' % c)
    p = ''
    for i in range(300):
        p += '/deep'
        v.dir(p)
    v.file(p + '/end', b'end')
    v.finish()

def extents(name):
    """Thousands of extents in one file"""
    v = Volume(name, 512)
    for n in '/a', '/b':
        v.file(n)
    with open(M + '/a', 'r+b', buffering=0) as a, open(M + '/b', 'r+b', buffering=0) as b:
        for i in range(1500):
            for f, p in (a, '/a'), (b, '/b'):
                v.put(f, p, i * PG, b'%s %d ' % (p.encode(), i) * 100)
                os.fdatasync(f.fileno())
    for pages in 1, 2, 3, 5, 33, 34, 700, 9000:
        p = '/comb-%d' % pages
        v.file(p)
        with open(M + p, 'r+b', buffering=0) as f:
            for i in range(pages):
                v.put(f, p, (2 * i + 1) * PG, b'page %d ' % i)
    v.finish()

def sparse(name):
    v = Volume(name, 256)
    for i in range(80):
        p = '/s%d' % i
        v.file(p)
        for k in range(v.rnd.randrange(1, 12)):
            v.write(p, v.rnd.randrange(1 << v.rnd.randrange(10, 23)), v.bytes(v.rnd.randrange(1, 40000)))
        if i % 3 == 0:
            v.truncate(p, v.rnd.randrange(1 << 23))
    v.file('/only-hole')
    v.truncate('/only-hole', 300 << 20)
    v.finish()

def special(name):
    v = Volume(name, 128)
    for n in list(range(1, 270)) + [511, 512, 1000, 1022, 1023]:
        v.symlink(('/target' * 200)[:n], '/link-%d' % n)
    v.dir('/dev')
    for i in range(200):
        v.node('/dev/%d' % i, 'bc'[i % 2], v.rnd.randrange(1 << 12), v.rnd.randrange(1 << 20))
    for i in range(20):
        v.node('/dev/p%d' % i, 'p')
        v.node('/dev/s%d' % i, 's')
    v.file('/linked', v.bytes(50000))
    for i in range(3000):
        v.link('/linked', '/hard-%d' % i)
    v.link('/link-7', '/link-to-a-link')
    v.finish()

def owners(name):
    """Quota files with many entries, some of them far behind the others"""
    v = Volume(name, 128)
    for i in range(1500):
        p = '/%d' % i
        v.file(p, b'x' * (i % 9000))
        v.own(p, v.rnd.choice((i, i * 40, 65534)), v.rnd.choice((i % 7, i * 3, 60000)))
    v.finish()

def aged(name):
    """Files that grow, are cut and are written again for a long time"""
    v = Volume(name, 256)
    paths = []
    for i in range(12000):
        kind = v.rnd.random()
        if len(paths) < 40 or kind < 0.04 and len(paths) < 400:
            paths.append('/f%d' % len(paths))
            v.file(paths[-1], v.bytes(v.rnd.randrange(60000)))
            continue
        p = v.rnd.choice(paths)
        size = len(v.all[p]['data'])
        if kind < 0.5:
            v.write(p, size, v.bytes(v.rnd.randrange(1, 40000)))
        elif kind < 0.75:
            v.write(p, v.rnd.randrange(size + 1), v.bytes(v.rnd.randrange(1, 20000)))
        elif kind < 0.97:
            v.truncate(p, v.rnd.randrange(size + 1))
        else:
            os.sync()
    v.finish()

def full(name):
    """New data gets no space"""
    v = Volume(name, 128)
    v.dir('/small')
    i = 0
    more = True
    while more:
        p = '/big%d' % i
        try:
            v.file(p, v.bytes(v.rnd.randrange(1, 4 << 20)))
            more = os.statvfs(M).f_bfree > 0
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            more = False
        i += 1
    # New files need no page as long as there are mcells and tags
    for i in range(3000):
        p = '/small/%d' % i
        try:
            os.close(os.open(M + p, os.O_CREAT | os.O_EXCL, 0o600))
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            break
        v.new(p, 'f', stat.S_IMODE(os.lstat(M + p).st_mode))
    free = os.statvfs(M).f_bfree
    print('%s: %d small files, %d blocks free' % (name, i, free), flush=True)
    if free > 64:
        fail(name + ': not full')
    v.finish()

def big(name):
    """A volume of 15 GB: bitmap and storage behind the first gigabytes"""
    v = Volume(name, 15 << 10)
    v.dir('/data')
    part = v.bytes(1 << 20)
    for i in range(12):
        p = '/data/%d' % i
        v.file(p)
        with open(M + p, 'r+b', buffering=0) as f:
            # The holes keep the image small, but not the size
            for k in range(20):
                v.put(f, p, k * (4 << 20) + i * PG, part[k * 1000:k * 1000 + 300000])
    v.finish()

cases = [tree, large_dir, many_files, names, extents, sparse, special, owners, aged, full, big]
me = open('/out/test').read()
label = lambda f: f.__name__.replace('_', '-')
for f in [c for c in cases if '-' + label(c) in me.replace('make-volumes', '')] or cases:
    t = time.monotonic()
    f('made-' + label(f))
    print('%s: %d s' % (label(f), time.monotonic() - t), flush=True)
print('%d failures' % bad)
sys.exit(bad != 0)
P
set -o pipefail
python3 -u /tmp/make.py 2>&1 | tee /out/progress.txt
