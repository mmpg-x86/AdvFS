#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Write to copies of Tru64 volumes, and compare each byte that has changed with
# what may change. For scripts/qemu-xfstests.sh, with the images of
# tru64-images.sh:
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-write.sh
# If there is a program /images/recover, the recovery of HP's kernel from
# tests/hp-tools, it replays the logs too. fsck_advfs -n looks at each volume.
set -u
ls /images/*v4*.img >/dev/null 2>&1 || exit 77
umount /mnt/test 2>/dev/null
cat > /tmp/write.py <<'P'
import errno, fcntl, glob, hashlib, mmap, os, random, struct, subprocess, sys, time
VDA, VDB, M, PG = '/dev/vda', '/dev/vdb', '/mnt/test', 8192
bad = 0

os.makedirs('/tmp/second', exist_ok=True)

def fail(msg):
    global bad
    bad += 1
    print('FAIL: ' + msg)

def run(*cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')

def put(img, dev=VDA):
    with open(dev, 'r+b') as f:
        f.write(img)
        f.flush()
        os.fsync(f.fileno())

def get(size, dev=VDA):
    """What the device has, not what is in its page cache"""
    buf = mmap.mmap(-1, size)
    fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
    at = 0
    while at < size:
        at += os.preadv(fd, [memoryview(buf)[at:at + (1 << 20)]], at)
    os.close(fd)
    return bytes(buf)

def mount(opts, dev=VDA):
    run('dmesg', '-C')
    r = run('mount', '-w' if 'tru64_write' in opts else '-r', '-t', 'advfs', '-o', opts, dev, M)
    return r.returncode == 0

def umount():
    r = run('umount', M)
    if r.returncode:
        sys.exit('FAIL: umount: ' + r.stdout)
    log = run('dmesg').stdout.replace('files can be damaged or missing', '')
    for word in ('damaged', 'corrupt', 'failed', 'cannot'):
        if word in log:
            fail('messages: ' + log[-500:])
            break

def fsck(img, what):
    """What our checker says about it"""
    with open('/tmp/fsck.img', 'wb') as f:
        f.write(img)
    r = run('/opt/advfs/fsck_advfs', '-n', '/tmp/fsck.img')
    if r.returncode:
        fail('%s: fsck_advfs: %d %s' % (what, r.returncode, r.stdout[-600:]))

def expect(what, err, f, *args, **kw):
    try:
        f(*args, **kw)
    except OSError as e:
        if e.errno not in err:
            fail('%s: %s' % (what, e))
    else:
        fail('%s: no error' % what)

class Volume:
    """Where the metadata of a volume of version 4 are"""
    def __init__(self, img):
        self.img = img
        self.rbmt = self.extents(32, 0)
        self.bmt = self.extents(32, 4)
        self.log = self.extents(32, 3)

    def cell(self, blk, n):
        at = blk * 512 + 16 + 292 * n
        recs = []
        o = 24
        while o + 4 <= 292:
            size, kind, _ = struct.unpack_from('<HBB', self.img, at + o)
            if not kind or size < 4:
                break
            recs.append((kind, at + o + 4, size - 4))
            o += (size + 3) // 4 * 4
        return recs, struct.unpack_from('<IH', self.img, at)

    def extents(self, blk, n):
        """Blocks of the pages of a reserved file"""
        out = []
        while True:
            recs, (mcid, vd) = self.cell(blk, n)
            for kind, at, size in recs:
                if kind == 1:           # the rest is in a chain of its own
                    vd, mcid = struct.unpack_from('<II', self.img, at + 4)
                    count, at = struct.unpack_from('<H', self.img, at + 58)[0], at + 60
                elif kind == 5:
                    count, at = struct.unpack_from('<H', self.img, at + 2)[0], at + 4
                else:
                    continue
                x = [struct.unpack_from('<II', self.img, at + 8 * i) for i in range(count)]
                for (p, b), (q, _) in zip(x, x[1:]):
                    assert p == len(out)
                    out += [b + 16 * i for i in range(q - p)]
            if not vd:
                return out
            blk, n = (self.rbmt if hasattr(self, 'rbmt') else out)[mcid >> 5], mcid & 31

    def may_change(self):
        """Bytes that a mount and changes of times and modes can change"""
        ok = bytearray(len(self.img))
        def allow(at, n):
            ok[at:at + n] = b'\1' * n
        for b in self.log:
            allow(b * 512, PG)
        for n in range(28):
            for kind, at, size in self.cell(32, n)[0]:
                if kind == 3:
                    allow(at, 12)           # number of the mount, state
        self.stats = {}
        for b in self.bmt:
            for n in range(28):
                tag = struct.unpack_from('<I', self.img, b * 512 + 16 + 292 * n + 8)[0]
                fs = struct.unpack_from('<I', self.img, b * 512 + 16 + 292 * n + 16)[0]
                for kind, at, size in self.cell(b, n)[0]:
                    if kind == 255 and tag:
                        self.stats[fs, tag] = at
        self.allow, self.ok = allow, ok
        return ok

    def state(self):
        for n in range(28):
            for kind, at, size in self.cell(32, n)[0]:
                if kind == 3:
                    return struct.unpack_from('<I', self.img, at + 8)[0]

def changes(old, new, ok, what):
    a, b = memoryview(old), memoryview(new)
    wrong = []
    for at in range(0, len(old), 512):
        if a[at:at + 512] != b[at:at + 512]:
            wrong += [i for i in range(at, at + 512) if old[i] != new[i] and not ok[i]]
    if wrong:
        fail('%s: %d bytes changed that may not, at %s' % (what, len(wrong),
             ' '.join('%d+%d' % (i // 512, i % 512) for i in wrong[:8])))

def fiemap(fd):
    arg = bytearray(struct.pack('<QQIIII', 0, 1 << 60, 0, 0, 256, 0) + bytes(56 * 256))
    fcntl.ioctl(fd, 0xC020660B, arg)
    out = []
    for i in range(struct.unpack_from('<I', arg, 20)[0]):
        logical, physical, length = struct.unpack_from('<QQQ', arg, 32 + 56 * i)
        out.append((logical, physical, length))
    return out

def files():
    for d, dirs, names in os.walk(M):
        for n in names:
            p = os.path.join(d, n)
            if os.path.isfile(p) and not os.path.islink(p):
                yield p

def meta(p):
    st = os.lstat(p)
    return (st.st_mode, st.st_uid, st.st_gid, st.st_size, st.st_nlink, st.st_mtime_ns)

def snapshot():
    """All that a program can see, atime left out"""
    out = {}
    for d, dirs, names in os.walk(M):
        for p in [d] + [os.path.join(d, n) for n in names]:
            data = b''
            if os.path.isfile(p) and not os.path.islink(p):
                with open(p, 'rb') as f:
                    if os.fstat(f.fileno()).st_size < 1 << 28:
                        data = f.read()
                    else:               # few blocks, and holes
                        data = b''.join(b'%d ' % x[0] + os.pread(f.fileno(), x[2], x[0]) for x in fiemap(f.fileno()))
            elif os.path.islink(p):
                data = os.readlink(p).encode(errors='surrogateescape')
            out[p] = meta(p), hashlib.md5(data).hexdigest()
    return out

def compare(what, want):
    have = snapshot()
    wrong = [p for p in sorted(set(want) | set(have)) if want.get(p) != have.get(p)]
    if wrong:
        fail('%s: %d files are different: %s: %s, not %s' % (what, len(wrong),
             wrong[0], have.get(wrong[0]), want.get(wrong[0])))

def change(rnd, vol):
    """Some writes, times and modes. The bytes that they may change are allowed."""
    n = 0
    for p in sorted(files()):
        if rnd.random() < 0.4:
            continue
        size = os.path.getsize(p)
        try:
            fd = os.open(p, os.O_RDWR)
        except OSError as e:
            fail('open %s: %s' % (p, e))
            continue
        data = places(fd)
        st = os.fstat(fd)
        try:
            for i in range(rnd.randrange(1, 4) if data else 0):
                logical, physical, length = rnd.choice(data)
                length = min(length, size - logical)
                off = rnd.randrange(length)
                cnt = rnd.randrange(1, min(length - off, 1 << rnd.randrange(1, 18)) + 1)
                new = rnd.randbytes(cnt)
                if rnd.randrange(3):
                    if os.pwrite(fd, new, logical + off) != cnt:
                        fail('%s: short write' % p)
                else:
                    lo = (logical + off) & -PG
                    m = mmap.mmap(fd, min(logical + length - lo, 1 << 20), offset=lo)
                    m[logical + off - lo:logical + off - lo + cnt] = new
                    if rnd.randrange(2):
                        m.flush()
                    m.close()
                vol.allow(physical + off, cnt)
                n += 1
        except OSError as e:
            # The quota files cannot be mapped
            if e.errno != errno.EOPNOTSUPP and not (e.errno == errno.ENODEV and '/quota.' in p):
                raise
        os.close(fd)
        if rnd.randrange(2):
            os.utime(p, ns=(rnd.randrange(1 << 60), rnd.randrange(1 << 60)))
        if rnd.randrange(2):
            try:
                os.chmod(p, rnd.randrange(0o1000) | 0o400)
            except OSError as e:
                if e.errno != errno.EOPNOTSUPP or not os.listxattr(p):
                    fail('chmod %s: %s' % (p, e))
    for at in vol.stats.values():
        vol.allow(at + 8, 4)                # mode
        vol.allow(at + 32, 24)              # times
    return n

def places(fd):
    """The extents of a file up to its end. Not those in the frag file: a write moves
    them to a page of the file, see tru64-frags.sh."""
    st = os.fstat(fd)
    end = st.st_size if not st.st_blocks % 16 else st.st_size // PG * PG
    return [(a, b, min(n, end - a)) for a, b, n in fiemap(fd) if a < end]

def storm(seconds):
    """Several programs at once. They write what the files have already."""
    all_files = sorted(files())
    kids = []
    for k in range(4):
        pid = os.fork()
        if pid:
            kids.append(pid)
            continue
        rnd, end, code = random.Random(k), time.monotonic() + seconds, 1
        try:
            while time.monotonic() < end:
                p = rnd.choice(all_files)
                fd = os.open(p, os.O_RDWR)
                x = places(fd)
                if x and not p.startswith(M + '/quota.'):
                    off, _, length = rnd.choice(x)      # a hole would get blocks
                    data = os.pread(fd, min(length, 1 << rnd.randrange(17)), off)
                    os.pwrite(fd, data, off)
                os.utime(p, ns=(rnd.randrange(1 << 60), rnd.randrange(1 << 60)))
                if not rnd.randrange(4):
                    os.fsync(fd)
                os.close(fd)
            code = 0
        except BaseException as e:
            print('storm: %s: %r' % (p, e), flush=True)
        os._exit(code)
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        run('sync')
        if run('fsfreeze', '-f', M).returncode or run('fsfreeze', '-u', M).returncode:
            fail('freeze')
        with open('/proc/sys/vm/drop_caches', 'w') as f:
            f.write('3')
        time.sleep(0.05)
    for pid in kids:
        if os.waitpid(pid, 0)[1]:
            fail('storm')

def limits(name, img, opts):
    """Nothing looks at limits, so nobody may believe that they work"""
    put(img)
    for kind in 'usrquota', 'grpquota':
        for way in opts, opts.replace('tru64_write,', ''):
            if mount(way + ',' + kind):
                fail('%s: mounted with %s' % (name, kind))
                umount()
            elif 'quota limits are not supported' not in run('dmesg').stdout:
                fail('%s: no reason for the error with %s' % (name, kind))
    if get(len(img)) != img:
        fail(name + ': refused because of quotas, but written to')
    if not mount(opts.replace('tru64_write,', '')):
        return fail(name + ': no mount to look for the quota files')
    at = []
    for f in 'quota.user', 'quota.group':
        with open(M + '/' + f, 'rb') as fd:
            at.append(fiemap(fd)[0][1])
    umount()
    # Of user 0 and of group 170, whose entry goes on in the next page
    for block, off, form in (at[0], 8, '<Q'), (at[1], 170 * 48 + 28, '<I'):
        new = bytearray(img)
        struct.pack_into(form, new, block + off, 1000)
        put(bytes(new))
        if not mount(opts):
            fail(name + ': no mount with a limit')
            continue
        if 'has quota limits. They are NOT enforced' not in run('dmesg').stdout:
            fail('%s: no warning about the limit at %d' % (name, off))
        umount()

rnd = random.Random(int(os.environ.get('SEED', '1')))
hp = '/images/recover' if os.access('/images/recover', os.X_OK) else None
writes = tested = refused = recovered = 0
for path in sorted(glob.glob('/images/*.img')):
    name = os.path.basename(path)[:-4]
    if name.endswith('.2'):
        continue
    old = open(path, 'rb').read()
    sets = sorted(os.path.basename(l)[:-5].split('.')[-1] for l in
                  glob.glob('/images/%s.*.list' % name.removesuffix('.1')) if 'norecovery' not in l)
    opts = 'tru64_write,fileset='
    if name.endswith('.1'):
        opts = 'volumes=/dev/vdb,' + opts
        put(open(path[:-5] + '2.img', 'rb').read(), VDB)
    put(old)
    version = struct.unpack_from('<I', old, 32 * 512 + 12)[0] >> 27
    ok = mount(opts + sets[0])
    if version != 4 or 'clone' in name or 'real' in name or name.endswith('.1'):
        if ok:
            fail(name + ': mounted for writing')
            umount()
        elif 'can only be mounted read-only' not in run('dmesg').stdout:
            fail(name + ': no reason why it cannot be written')
        if get(len(old)) != old:
            fail(name + ': refused, but written to')
        refused += 1
        continue
    if not ok:
        fail('%s: no mount: %s' % (name, run('dmesg').stdout[-300:]))
        continue
    tested += 1
    dirty = Volume(old).state() == 1
    if dirty:
        # The replay changes more. What it leaves is what the others begin with.
        umount()
        old = get(len(old))
        if not mount(opts + sets[0]):
            fail(name + ': no second mount')
            continue
    if 'quota limits' in run('dmesg').stdout:
        fail(name + ': a warning about limits that nobody has')
    for what, opt in ('remount', 'remount,rw,usrquota'), ('second mount', opts + sets[0] + ',grpquota'):
        r = run('mount', '-o', opt, M) if what == 'remount' else run('mount', '-t', 'advfs', '-o', opt, VDA, '/tmp/second')
        if not r.returncode:
            fail('%s: %s with quotas' % (name, what))
    vol = Volume(old)
    vol.may_change()
    if Volume(get(len(old))).state() != 1:
        fail(name + ': not marked as mounted')
    before = snapshot()
    compare(name + ' mounted for writing', before)
    run('sync')
    now = get(len(old))
    for at in vol.stats.values():
        vol.allow(at + 32, 8)               # atime
    changes(old, now, vol.ok, name + ' only mounted')

    writes += change(rnd, vol)
    storm(2)
    want = snapshot()
    if rnd.randrange(2):
        run('sync')
    else:
        # The last fsync takes all metadata along, but no data of other files
        for p in files():
            fd = os.open(p, os.O_RDONLY)
            os.fsync(fd)
            os.close(fd)
        fd = os.open(M, os.O_RDONLY)
        os.fsync(fd)
        os.close(fd)
    crash = get(len(old))
    changes(old, crash, vol.ok, name + ' after a sync')
    compare(name + ' in use', want)
    expect('no second fileset without the option', (32,), lambda: (_ for _ in ()).throw(OSError(32, ''))
           if not mount('fileset=' + sets[0]) else umount())
    # Read-only and back
    if run('mount', '-o', 'remount,ro', M).returncode or Volume(get(len(old))).state() != 2:
        fail(name + ': remount read-only')
    if run('mount', '-o', 'remount,rw', M).returncode or Volume(get(len(old))).state() != 1:
        fail(name + ': remount for writing')
    writes += change(rnd, vol)
    later = snapshot()
    umount()
    clean = get(len(old))
    changes(old, clean, vol.ok, name + ' after the unmount')
    if Volume(clean).state() != 2:
        fail(name + ': not marked as unmounted')
    fsck(clean, name + ' unmounted')

    limits(name, clean, opts + sets[0])
    for what, img, files_are, opt in ((' unmounted', clean, later, ',norecovery'), (' unmounted', clean, later, ''),
                                      (' after a crash', crash, want, ''),
                                      (' after a crash, for writing', crash, want, ',tru64_write')):
        put(img)
        if not mount('fileset=' + sets[0] + opt):
            fail(name + what + ': no mount: ' + run('dmesg').stdout[-300:])
            continue
        if what == ' unmounted' and not opt and 'replayed in memory: 0 pages' not in run('dmesg').stdout:
            fail(name + ': something to replay after an unmount')
        compare(name + what + opt, files_are)
        umount()
        if 'tru64_write' not in opt and get(len(img)) != img:
            fail(name + what + opt + ': written to')
        if 'tru64_write' in opt:
            fsck(get(len(img)), name + what)
    if hp:
        with open('/tmp/hp.img', 'wb') as f:
            f.write(crash)
        r = run(hp, '/tmp/hp.img')
        if r.returncode:
            fail('%s: recovery of HP: %d: %s' % (name, r.returncode, r.stdout[-300:]))
            continue
        # Ours, which wrote all to its place, has to be the same but for the
        # log, the number of the mount and the state
        a, b = open('/tmp/hp.img', 'rb').read(), get(len(old))
        vol = Volume(b)
        ok = vol.may_change()
        for at in vol.stats.values():
            vol.allow(at + 32, 8)
        changes(a, b, ok, name + ': recovery of HP and of Linux')
        put(a)
        if mount('norecovery,fileset=' + sets[0]):
            compare(name + ' after the recovery of HP', want)
            umount()
        else:
            fail(name + ': no mount after the recovery of HP')
        recovered += 1
print('%d volumes written, %d writes, %d refused, %d recovered by HP, %d failures' %
      (tested, writes, refused, recovered, bad))
sys.exit(bad != 0 or not tested)
P
python3 -u /tmp/write.py
