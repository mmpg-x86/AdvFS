#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# leaks.py <folder of the tools> <folder with long.txt and long-N.img.xz>...
# Which file did each lost mcell belong to, and how many did its map need at once?
import json, os, re, shutil, subprocess, sys, tempfile
tools = os.path.abspath(sys.argv[1])
for d in map(os.path.abspath, sys.argv[2:]):
    print('==', d)
    w = tempfile.mkdtemp(prefix='leaks.')
    try:
        why = [l for l in open(d + '/long.txt') if 'fsck_advfs' in l and 'FAIL' in l][-1]
        n = re.findall(r'/dev/dm-(\d+)', why)
        for i in n:
            with open('%s/%s.img' % (w, i), 'wb') as f:
                p = subprocess.Popen(['xz', '-dc', '%s/long-%s.img.xz' % (d, i)], stdout=subprocess.PIPE)
                subprocess.run(['cp', '--sparse=always', '/dev/stdin', f.name], stdin=p.stdout, check=True)
        img = [i + '.img' for i in n]
        def run(tool, *a):
            return subprocess.run([tools + tool, *a], cwd=w, capture_output=True, text=True).stdout
        def db(*a, v=1):
            return run('/advfsdb/advfsdb', '-v', str(v), *[x for i in img[1:] for x in ('-V', i)], img[0], *a)
        out = run('/fsck/fsck_advfs', '-n', '--strict', *img)
        leaks = re.findall(r'\[LEAK\].*', out)
        print('\n'.join(leaks), '\n' + out.strip().splitlines()[-1])
        meta = json.loads(db('export', 'json'))['volumes']
        meta = {v['index']: v['metadata'] for v in meta}
        lost = {}
        for v, p in re.findall(r'volume (\d+): BMT page (\d+) has \d+ mcells without owner', '\n'.join(leaks)):
            v, p = int(v), int(p)
            b = [m['block'] + p - m['page'] for m in meta[v] if m['what'] == 'BMT' and m['page'] <= p < m['page'] + m['count']][0]
            for c in re.split(r'\n  Cell ', db('block', str(b), 'as', 'bmt', v=v))[1:]:
                m = re.search(r'tag (\d+)\.([0-9a-f]+), set', c)
                if not m or m[1] == '0':
                    continue
                k = c.split(':')[0]
                if not re.search(r'Mcell %d\.%s on volume %d\b' % (p, k, v), db('tag', '#' + m[1])):
                    lost.setdefault(m[1] + '.' + m[2], []).append(
                        '%d.%s on volume %d: ' % (p, k, v) + ' '.join(c.split('\n', 1)[1].split())[:260])
        for t, c in lost.items():
            print('tag %s lost %d mcells:' % (t, len(c)), 'more than two' if len(c) > 2 else 'LOOK: two or less')
            print('   ' + '\n   '.join(c))
            print('   now: ' + ' '.join(' '.join(l.split()) for l in db('tag', '#' + t.split('.')[0]).splitlines()[:8])[:300])
    finally:
        shutil.rmtree(w)
