#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Record what the module writes to volumes of version 5 while names change. On
# the host, tests/vm/v5-powercut.py then cuts the power at any of these writes
# and lets fsck_advfs check the volume:
#   scripts/qemu-xfstests.sh -o <dir> <bzImage> <advfs.ko> tests/vm/v5-powercut.sh
#   tests/vm/v5-powercut.py <dir>/tests-vm-v5-powercut.sh/run-*
# The operations and their model are those of v5-write.sh.
# test images: tests/vm
set -u
M=/mnt/test SIZE=300
umount $M 2>/dev/null
mkdir -p $M
cat > /tmp/ops.py <<'P'
import os, pickle, random, stat, subprocess, sys, time
mnt, seed, count, out, src = sys.argv[1:]
text = open(src).read()
exec(text[:text.index('if sys.argv[1] == "check"')])
rnd = random.Random(int(seed))
m = Model(mnt, rnd)
os.umask(0)
os.chmod(mnt, 0o755)
fd = os.open(mnt, os.O_RDONLY)
states, marks = [m.state()], []
def mark():
    # All that was done until now is safe
    marks.append(len(states) - 1)
    subprocess.run(["dmsetup", "message", "w", "0", "mark", f"m{len(marks)}"],
                   check=True)
os.fsync(fd)
mark()
for i in range(int(count)):
    m.step()
    states.append(m.state())
    r = rnd.random()
    if r < 0.01:
        os.fsync(fd)
        mark()
    elif r < 0.012:
        os.sync()
        mark()
    elif r < 0.014:
        time.sleep(1)
err = same(look(mnt), m.state())
pickle.dump((states, marks), open(out, "wb"))
print(f"{len(states)} states, {len(marks)} marks, {len(m.names)} names")
sys.exit(err or 0)
P
cat > /tmp/save.py <<'P'
"""Copy the used part of the device of dm-log-writes"""
import struct, sys
f = open(sys.argv[1], "rb")
magic, ver, n, sec = struct.unpack("<QQQI", f.read(28))
assert magic == 0x6a736677736872
pos = sec
for i in range(n):
    f.seek(pos)
    _, nr, flags, dlen = struct.unpack("<QQQQ", f.read(32))
    pos += sec
    if not flags & 4:
        # nr counts sectors of the device
        pos += nr * sec
f.seek(0)
with open(sys.argv[2], "wb") as g:
    while pos > 0:
        d = f.read(min(pos, 1 << 20))
        g.write(d)
        pos -= len(d)
print(f"{n} writes")
P
sed -n '/^cat > .tmp.v5ops.py/,/^P$/p' /images/v5-write.sh | sed '1d;$d' > /tmp/v5ops.py
[ -s /tmp/v5ops.py ] || { echo "Not run: no operations in v5-write.sh"; exit 0; }
bad=0
run() {	# block size, seed, size of the log, operations
	local d=/out/run-$1-$2 dev=/dev/vda
	mkdir -p "$d"
	rm -f /tmp/vol; truncate -s ${SIZE}m /tmp/vol
	mkfs_advfs -x v5 -b "$1"k -l "$3" /tmp/vol > "$d/mkfs" 2>&1 || { cat "$d/mkfs"; return 1; }
	dd if=/tmp/vol of=$dev bs=1M conv=fsync 2>/dev/null
	gzip -1 < /tmp/vol > "$d/vol.gz"
	rm /tmp/vol
	dmsetup create w --table "0 $((SIZE * 2048)) log-writes $dev /dev/vdc" || return 1
	mount -t advfs -o experimental /dev/mapper/w $M || {
		dmesg | tail -n 3; dmsetup remove w; return 1; }
	python3 /tmp/ops.py $M "$2" "$4" "$d/states" /tmp/v5ops.py
	local rc=$?
	umount $M && dmsetup remove w || return 1
	python3 /tmp/save.py /dev/vdc "$d/writes" || return 1
	return $rc
}
for seed in 1 2 3; do
	# The last one is long, so that the log is full and goes around
	n=$((seed == 3 ? 8000 : 1500))
	run 4 $seed 2m $n || bad=1
	run 16 $seed 8m $n || bad=1
	run 64 $seed 32m $n || bad=1
done
[ $bad = 0 ]
