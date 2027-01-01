#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Many files get new extents at the same time, each with its own fsync(), and
# the filesystem is shut down in the middle of that. An extent map that needs
# another mcell must get it and the mcell must get into the map, or neither:
# fsck_advfs --strict finds a mcell that no file has. That is so for any number
# of mcells: "volumes" has files whose extents are on three volumes in turn, so
# that each extent takes a mcell of its own, and that lose them again.
# "attributes" replaces long extended attributes. For scripts/qemu-xfstests.sh,
# which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/crash-mcells.sh
set -u
A=/dev/vda B=/dev/vdb C=/dev/vdc M=/mnt/test ROUNDS=${ROUNDS:-40}
umount $M 2>/dev/null
/opt/advfs/mkfs_advfs 2>&1 | grep -q -e "-F" && F=-F
cat > /tmp/mcells.py <<'P'
import fcntl, os, random, struct, sys, time
top, seed, kind = sys.argv[1], int(sys.argv[2]), sys.argv[3]
WRITERS, PAGE, STEP, MOST = 24, 8192, 8, 400
rnd = random.Random(seed)

def writer(i):
    fd = os.open("%s/f%d" % (top, i), os.O_CREAT | os.O_RDWR)
    # A hole after every page, so each one is an extent of its own. Every other
    # fsync() needs a new mcell.
    n = (os.fstat(fd).st_size // PAGE // 2 + STEP) // STEP * STEP
    try:
        while True:
            if n > MOST:
                n = 0
                os.ftruncate(fd, 0)
            for k in range(STEP):
                os.pwrite(fd, b"x" * PAGE, (n + k) * 2 * PAGE)
            os.fsync(fd)
            n += STEP
    except OSError:
        os._exit(0)

def volumes(i):
    rnd = random.Random(seed * 1000 + i)
    name = "%s/v%d" % (top, i)
    try:
        while True:
            fd = os.open(name, os.O_CREAT | os.O_RDWR)
            # Three mcells or more, up to many transactions
            n = rnd.choice((3, 4, 5, 8, 20, 60, 200))
            for k in range(n):
                os.pwrite(fd, b"v" * PAGE, k * 2 * PAGE)
            os.fsync(fd)
            # A change near the start replaces all mcells behind it
            for k in range(1, rnd.choice((1, 3, n))):
                os.pwrite(fd, b"w" * PAGE, (k * 2 - 1) * PAGE)
                os.fsync(fd)
            if rnd.random() < 0.5:
                os.ftruncate(fd, rnd.choice((0, PAGE, n * PAGE)))
                os.fsync(fd)
            else:
                os.unlink(name)
            os.close(fd)
    except OSError:
        os._exit(0)

def attributes(i):
    rnd = random.Random(seed * 1000 + i)
    name = "%s/a%d" % (top, i)
    try:
        fd = os.open(name, os.O_CREAT | os.O_RDWR)
        while True:
            for a in "user.one", "user.two":
                os.setxattr(name, a, bytes([97 + rnd.randrange(26)]) * 1500)
            os.fsync(fd)
    except OSError:
        os._exit(0)

work = {"one": writer, "volumes": volumes, "attributes": attributes}[kind]
kids = []
for i in range(WRITERS):
    pid = os.fork()
    if not pid:
        work(i)
    kids.append(pid)
time.sleep(1 + 2 * rnd.random())
fd = os.open(top, os.O_RDONLY)
fcntl.ioctl(fd, 0x8004587D, struct.pack("I", 2))    # without the log
os.close(fd)
for pid in kids:
    os.waitpid(pid, 0)
P
cat > /tmp/add.py <<'P'
import fcntl, os, struct, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
for dev in sys.argv[2:]:
    buf = bytearray(struct.pack("256sII", dev.encode(), 0, 0))
    fcntl.ioctl(fd, 1 << 30 | len(buf) << 16 | ord("A") << 8 | 1, buf)
P
bad=0
rounds() { # kind, number of rounds, options, devices
	local kind=$1 rounds=$2 opt=$3 n
	shift 3
	for ((n = 1; n <= rounds; n++)); do
		mount -t advfs $opt $A $M || exit 1
		python3 /tmp/mcells.py $M "$n" "$kind" || exit 1
		umount $M || exit 1
		# Replay
		mount -t advfs $opt $A $M && umount $M || exit 1
		/opt/advfs/fsck_advfs -n --strict "$@" > /tmp/fsck.txt 2>&1 || {
			# Blocks can get lost if a file gets more than 8 runs at
			# once, see docs/40_design/crash_leaks.md
			if [ "$kind" = volumes ] &&
			    ! grep -E '^\[[A-Z]+\]' /tmp/fsck.txt | grep -qv 'nothing uses them'; then
				/opt/advfs/fsck_advfs -p "$@" > /dev/null 2>&1
				continue
			fi
			bad=$((bad + 1))
			echo "FAIL: $kind, round $n:"; grep -v "^ *$" /tmp/fsck.txt | head -5
			/opt/advfs/fsck_advfs -p "$@" > /dev/null 2>&1; }
	done
	echo "$kind: $rounds rounds, $bad with something wrong so far;" \
	    "$(dmesg | grep -c "extent mcells they did not use") times a mount found unused mcells"
}
format() { /opt/advfs/mkfs_advfs ${F:-} -s 900m -d mcells -f default $A > /dev/null || exit 1; }

# A note about unused mcells must not free what is in use: fsck, or a module
# that does not know the notes, can have freed the mcells since, and the file or
# another one can have them again.
cat > /tmp/note.py <<'P'
import struct, sys
# dev, tag of the file, whose first extent mcell (0: one that nobody has)
dev, tag, whose = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
PG, found, free = 8192, {}, None
with open(dev, "r+b") as f:
    for b in range((900 << 20) // PG):
        page = f.read(PG)
        head, _, count, number = struct.unpack_from("<4I", page)
        if number >> 27 not in (3, 4, 5) or count > 28:
            continue
        for c in range(28):
            at = 16 + c * 292
            t = struct.unpack_from("<I", page, at + 8)[0]
            size, kind = struct.unpack_from("<HB", page, at + 24)
            if t in (tag, whose) and kind == 1 and size == 78:
                found[t] = b * PG + at + 28, struct.unpack_from("<II", page, at + 28 + 4)
    vd, mcell = found[whose][1]
    print("note of", tag, "names mcell", mcell >> 5, mcell & 31, "of", whose)
    assert mcell
    f.seek(found[tag][0] + 36)
    f.write(struct.pack("<IH", mcell, vd or 1))
P
notes() {
	local n crash f
	format
	mount -t advfs $A $M || exit 1
	for f in a b; do
		for ((n = 0; n < 200; n++)); do
			dd if=/dev/urandom of=$M/$f bs=8k count=1 seek=$((n * 2)) conv=notrunc status=none
		done
	done
	sync
	set -- $(stat -c %i $M/a $M/b)
	(cd $M && md5sum a b) > /tmp/sums
	umount $M
	for crash in no yes; do
		for n in $1 $2; do
			python3 /tmp/note.py $A "$1" "$n" || { bad=$((bad + 1)); return; }
			mount -t advfs $A $M || exit 1
			if [ $crash = yes ]; then
				# The recovery reads the note
				touch $M/c
				python3 -c 'import fcntl, os, struct
fcntl.ioctl(os.open("/mnt/test", os.O_RDONLY), 0x8004587D, struct.pack("I", 1))'
			else
				dd if=/dev/zero of=$M/a bs=8k count=1 seek=1000 conv=notrunc,fsync status=none
				truncate -s $((399 * 8192)) $M/a
			fi
			umount $M; mount -t advfs $A $M || exit 1
			echo 3 > /proc/sys/vm/drop_caches
			(cd $M && md5sum --quiet -c /tmp/sums) ||
			    { bad=$((bad + 1)); echo "FAIL: note, crash $crash, mcell of $n: files changed"; }
			umount $M
			/opt/advfs/fsck_advfs -n --strict $A > /tmp/fsck.txt 2>&1 ||
			    { bad=$((bad + 1)); echo "FAIL: note, crash $crash, mcell of $n:"; grep '^\[' /tmp/fsck.txt | head -5; }
		done
	done
	echo "notes that are wrong: $bad with something wrong so far"
}

notes

format
rounds one "$ROUNDS" "" $A
rounds attributes $((ROUNDS / 4)) "" $A

format
wipefs -aq $B $C
mount -t advfs $A $M && python3 /tmp/add.py $M $B $C && umount $M || exit 1
rounds volumes "$ROUNDS" "-o volumes=$B:$C" $A $B $C

dmesg | grep -E "BUG|WARNING|KASAN|corrupt" && exit 1
[ $bad = 0 ]
