#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Local only. Supply a clean aspann/advfs-fuse checkout and fsck_advfs."""
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile

REV = '328fb34e692a9f6409d127c13e11643137a80d5d'


def fingerprint(path):
    digest = hashlib.sha256()
    with path.open('rb') as src:
        for chunk in iter(lambda: src.read(1024 * 1024), b''):
            digest.update(chunk)
    return digest.digest()


def verify(root, version, domain, out):
    # Read the reference values from the fixture project, never from our output.
    if domain == 'stripe':
        if not (out / 'striped_fs/stripe_test.bin').is_file():
            sys.exit('missing striped file')
        return 0
    name, fileset = ('filedata', 'primary') if domain == 'single' else (
        'clone', 'clone_snap')
    source = (root / 'tests' / ('test_' + name + '.c')).read_text()
    table = source.split('expected_' + version + '[] = {', 1)[1].split('};', 1)[0]
    rows = re.findall(r'\{\s*(NULL|"[^"]+")\s*,\s*"([^"]+)",\s*(\d+)u,\s*(\d+)', table)
    if len(rows) != (4 if domain == 'single' else 2):
        sys.exit('unexpected reference table')
    for directory, filename, crc, size in rows:
        path = out / fileset
        if directory != 'NULL':
            path /= directory.strip('"')
        got = subprocess.check_output(['cksum', path / filename], text=True)
        if got.split()[:2] != [crc, size]:
            sys.exit(f'{version} {domain} checksum or size mismatch for {filename}')
    return len(rows)


def main(root, fsck):
    if subprocess.check_output(['git', '-C', root, 'rev-parse', 'HEAD'],
                               text=True).strip() != REV:
        sys.exit('expected aspann/advfs-fuse at ' + REV)
    subprocess.run(['git', '-C', root, 'diff', '--quiet', 'HEAD', '--',
                    'resources/disks', 'tests'], check=True)
    for version in ('v3', 'v4'):
        for domain in ('single', 'clone', 'stripe'):
            with tempfile.TemporaryDirectory() as tmp:
                out = Path(tmp) / 'saved'
                out.mkdir()
                disks = {}
                for suffix in (('_vol1', '_vol2') if domain == 'stripe' else ('',)):
                    img = Path(tmp) / f'test_{domain}{suffix}.vdisk'
                    src = root / 'resources/disks' / version / (img.name + '.zst')
                    subprocess.run(['zstd', '-qd', src, '-o', img], check=True)
                    img.chmod(0o444)
                    disks[img] = fingerprint(img)
                result = subprocess.run([fsck, '-S', out, *disks], text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                if any(fingerprint(p) != digest for p, digest in disks.items()):
                    sys.exit('source image changed')
                warning = 'This tool cannot replay it.' in result.stdout
                expected = 4 if version == 'v4' else 0
                if (result.returncode != expected or warning != bool(expected)
                        or f'{int(warning)} problems' not in result.stdout.splitlines()[-1].split(', ')):
                    sys.exit(f'{version} {domain}: {result.stdout}')
                n = verify(root, version, domain, out)
                print(version, domain, n, 'checksums, images unchanged, log warning:', warning)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
