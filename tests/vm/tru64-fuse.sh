#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Read volumes of Tru64 with a driver that shares no code with ours, and compare
# all files with the listings that tru64-images.sh uses. For
# scripts/qemu-xfstests.sh, with the directory of the images:
#   ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
#       tests/vm/tru64-fuse.sh
# The driver is https://github.com/aspann/advfs-fuse at 328fb34 with
# tests/advfs-fuse.patch, which corrects what the driver does wrong. Built as
# "advfs-fuse", it has to be in that directory. It is read-only and does not
# replay the log, so a volume after a crash is compared with
# CASE.SET.norecovery.list, or left out if there is none.
#
# What the driver cannot do is no failure: it knows no volumes of version 2, and
# it needs memory for all of a file, so files over 1 GB are not read.
set -u
[ -x /images/advfs-fuse ] || exit 77
ls /images/*.list > /dev/null || exit 77
umount /mnt/test 2>/dev/null
cat > /tmp/fuse.py <<'P'
import collections, glob, hashlib, multiprocessing, os, re, shutil, stat, subprocess, sys, time
KINDS = {stat.S_IFREG: 'f', stat.S_IFDIR: 'd', stat.S_IFLNK: 'l', stat.S_IFCHR: 'c',
         stat.S_IFBLK: 'b', stat.S_IFIFO: 'p', stat.S_IFSOCK: 's'}
LARGE = 1 << 30
FIELDS = 'type mode uid gid size nlink mtime target md5'.split()

def line(path):
    st = os.lstat(path)
    kind = KINDS[stat.S_IFMT(st.st_mode)]
    extra = md5 = ''
    if kind == 'f':
        h = hashlib.md5()
        if st.st_size > LARGE:
            return [kind] + rest(st, '', '')
        with open(path, 'rb') as f:
            while b := f.read(1 << 17):
                h.update(b)
        md5 = h.hexdigest()
    elif kind == 'l':
        extra = os.fsdecode(os.readlink(os.fsencode(path)))
    elif kind in 'cb':
        extra = '%d:%d' % (os.major(st.st_rdev), os.minor(st.st_rdev))
    return [kind] + rest(st, extra, md5)

def rest(st, extra, md5):
    return ['%04o' % stat.S_IMODE(st.st_mode), str(st.st_uid), str(st.st_gid), str(st.st_size),
            str(st.st_nlink), '%d.%09d' % divmod(st.st_mtime_ns, 10 ** 9), extra, md5]

def tree(M):
    out = {}
    todo = [M]
    while todo:
        p = todo.pop()
        name = p[len(M):] or '/'
        try:
            if name in out:
                out[name] = ['listed twice']
                continue
            out[name] = line(p)
            if out[name][0] == 'd':
                todo += [os.path.join(p, n) for n in os.listdir(p)]
        except OSError as e:
            out[name] = ['error: ' + os.strerror(e.errno)]
    return out

def listing(path):
    out = {}
    with open(path, encoding='utf-8', errors='surrogateescape') as f:
        for l in f.read().split('\n'):
            if l:
                # a name can have "|", the other fields can not, but for the target
                m = re.match(r'(.*?)\|([dflbcps])\|(\d{4})\|(\d+)\|(\d+)\|(\d+)\|(\d+)\|(\d+\.\d{9})\|(.*)\|([0-9a-f]*)$', l)
                out[m[1]] = list(m.groups()[1:])
                if int(m[6]) > LARGE:
                    out[m[1]][-1] = ''
    return out

def check(path):
    """Compare one fileset: what to print, files, if it is wrong"""
    m = re.match(r'(.*?)\.(.*?)(\.norecovery)?\.list$', os.path.basename(path))
    case, fileset, before = m.groups()
    if not before and (os.path.exists('/images/%s.%s.norecovery.list' % (case, fileset)) or case.endswith('-crashed')):
        return [], 0, 0
    t = time.monotonic()
    own = '/tmp/fuse.%s.%s' % (case, fileset)
    M = own + '/mnt'
    os.makedirs(M)
    vols = []
    # Many small reads are slow over 9p
    for v in ['%s.img' % case] + ['%s.%d.img' % (case, i) for i in range(1, 9)]:
        if os.path.exists('/images/' + v):
            subprocess.run(['cp', '--sparse=always', '/images/' + v, own], check=True)
            vols.append(own + '/' + v)
    log = open(own + '/log', 'w+')
    p = subprocess.Popen(['/images/advfs-fuse', '--fileset', fileset, *vols, M, '-f'], stderr=log, stdout=log)
    while p.poll() is None and not os.path.ismount(M):
        time.sleep(0.02)
    what = case + ' ' + fileset
    out = []
    if p.poll() is not None:
        log.seek(0)
        text = log.read()
        shutil.rmtree(own)
        if 'unsupported ODS version 2' in text:
            return [what + ': version 2, not for this driver'], 0, 0
        return ['FAIL: %s: no mount: %s' % (what, text[-300:])], 0, 1
    have, want = tree(M), listing(path)
    gone = p.poll()
    subprocess.run(['umount', M])
    p.wait()
    wrong = collections.defaultdict(list)
    for name in sorted(have.keys() | want.keys()):
        h, w = have.get(name), want.get(name)
        if h is None or w is None:
            wrong['missing' if h is None else 'not in the listing'].append((name, '', ''))
        elif len(h) == 1:
            wrong[h[0]].append((name, '', ''))
        else:
            for field, a, b in zip(FIELDS, h, w):
                if a != b:
                    wrong[field].append((name, a, b))
    for kind, names in wrong.items():
        out.append('FAIL: %s: %s: %d files, as %s' % (what, kind, len(names), ' '.join(
            '%s has %s, not %s;' % (n[-60:], a[:80], b[:80]) if a or b else n[-60:] for n, a, b in names[:3])))
    if gone is not None:
        out.append('FAIL: %s: the driver ended with %d' % (what, gone))
    if out:
        log.seek(0)
        lines = collections.Counter(re.sub(r'\d+', 'N', l) for l in log if 'mounting' not in l)
        out += ['    %d times: %s' % (n, l.strip()[:200]) for l, n in lines.most_common(4)]
    shutil.rmtree(own)
    wrong = bool(out)
    out.append('%s: %d files, %d s' % (what, len(want), time.monotonic() - t))
    return out, len(want), wrong

bad = sets = files = 0
with multiprocessing.Pool(os.cpu_count()) as pool:
    for out, n, wrong in pool.imap_unordered(check, sorted(glob.glob('/images/*.list')), 1):
        if out:
            print('\n'.join(out), flush=True)
            sets += 1
            files += n
            bad += wrong
print('%d filesets, %d files, %d filesets with differences' % (sets, files, bad))
sys.exit(bad != 0)
P
set -o pipefail
python3 -u /tmp/fuse.py | tee /out/progress.txt
