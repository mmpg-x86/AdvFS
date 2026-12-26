#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Use and limits of users, groups and projects in version 5. The use must always be what a
# walk over all files finds. After each step the volume is checked by v5check if
# that is in the guest tools. For scripts/qemu-xfstests.sh, which runs it in a VM:
#   scripts/qemu-xfstests.sh <bzImage> <advfs.ko> tests/vm/v5-quota.sh
set -u
M=/mnt/test W=/mnt/v5 I=/mnt/v5/vol.img
umount $M 2>/dev/null
mkdir -p $M $W
mount -t tmpfs -o size=2g none $W || exit 1
cat > /tmp/v5quota.py <<'P'
"""v5quota.py <command> <device> <mountpoint> ..."""
import ctypes, errno, fcntl, mmap, os, random, stat, struct, sys, time

libc = ctypes.CDLL(None, use_errno=True)
ON, OFF, FMT, INFO, SETINFO, GET, SET, NEXT = \
    0x800002, 0x800003, 0x800004, 0x800005, 0x800006, 0x800007, 0x800008, 0x800009
CMD, DEV, M = sys.argv[1:4]

def call(cmd, kind, id=0, buf=None):
    if libc.quotactl(ctypes.c_uint(cmd << 8 | kind), DEV.encode(),
                     ctypes.c_uint(id), buf):
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e))

def get(kind, id, cmd=GET):
    """space, files, hard and soft limits of both, times, id"""
    b = ctypes.create_string_buffer(72)
    call(cmd, kind, id, b)
    v = struct.unpack("<8QII", b.raw)
    return v[2], v[5], v[0] * 1024, v[1] * 1024, v[3], v[4], v[6], v[7], v[9]

def limits(kind, id, bh=0, bs=0, ih=0, isoft=0):
    call(SET, kind, id, struct.pack("<8QII", bh // 1024, bs // 1024, 0, ih,
                                    isoft, 0, 0, 0, 5, 0))

def used(kind):
    out, id = {}, 0
    while id < 0xffffffff:
        try:
            v = get(kind, id, NEXT)
        except OSError as e:
            if e.errno == errno.ENOENT:
                break
            raise
        if v[0] or v[1]:
            out[v[8]] = v[:2]
        id = v[8] + 1
    return out

INHERIT, IMMUTABLE, APPEND, SYNC, NOATIME, NODUMP = 0x200, 8, 0x10, 0x20, 0x40, 0x80

def attrs(p, xflags=None, project=None):
    """flags as in struct fsxattr and the project of any file, or new ones"""
    b = ctypes.create_string_buffer(24)
    if xflags is not None:
        b.raw = struct.pack("<QIIII", xflags, 0, 0, project, 0)
    if libc.syscall(ctypes.c_long(468 if xflags is None else 469), -100,
                    os.fsencode(p), b, ctypes.c_size_t(24), 0x100):
        e = ctypes.get_errno()
        raise OSError(e, os.strerror(e), p)
    v = struct.unpack("<QIIII", b.raw)
    return v[0], v[3]

def walk(kind):
    out, seen = {}, set()
    todo = [M]
    while todo:
        p = todo.pop()
        st = os.lstat(p)
        if st.st_ino in seen:
            continue
        seen.add(st.st_ino)
        id = attrs(p)[1] if kind == 2 else st.st_gid if kind else st.st_uid
        s, n = out.get(id, (0, 0))
        out[id] = s + st.st_blocks * 512, n + 1
        if stat.S_ISDIR(st.st_mode):
            todo += [f"{p}/{n}" for n in os.listdir(p)]
    return out

def compare(what):
    for kind in 0, 1, 2:
        a, b = used(kind), walk(kind)
        bad = [i for i in set(a) | set(b) if a.get(i) != b.get(i)]
        if bad:
            sys.exit(f"{what}: kind {kind}: {len(bad)} ids are wrong, {bad[0]}: "
                     f"{a.get(bad[0])}, and the files have {b.get(bad[0])}")
    print(f"{what}: {len(a)} groups are right")

def work(seed, count, stop=None):
    """Random changes of files with many owners"""
    r = random.Random(seed)
    ids = [0, 1, 61, 62, 63, 2000, 65534, 100000, 4294967294] + \
        [r.randrange(1, 0xffffffff) for i in range(30)]
    top = f"{M}/w{seed}"
    os.mkdir(top)
    dirs, files, n = [top], [], 0
    while n < count and not (stop and os.path.exists(stop)):
        n += 1
        x = r.random()
        p = f"{r.choice(dirs)}/n{n}"
        if x < 0.3 or not files:
            with open(p, "wb") as f:
                f.write(bytes(r.choice([0, 10, 5000, 70000])))
            files.append(p)
        elif x < 0.34:
            os.mkdir(p)
            dirs.append(p)
        elif x < 0.37:
            os.symlink("x" * r.choice([5, 3000]), p)
            files.append(p)
        elif x < 0.42:
            f = r.choice(files + dirs)
            attrs(f, INHERIT if f in dirs and r.random() < 0.3 else 0,
                  r.choice(ids[:8]))
        elif x < 0.62:
            os.chown(r.choice(files + dirs), r.choice([-1] + ids),
                     r.choice([-1] + ids), follow_symlinks=False)
        elif x < 0.72:
            f = r.choice(files)
            if not os.path.islink(f):
                os.truncate(f, r.choice([0, 1, 9000, 200000]))
        elif x < 0.80:
            f = r.choice(files)
            if not os.path.islink(f):
                fd = os.open(f, os.O_WRONLY)
                os.pwrite(fd, bytes(9000), r.randrange(50) * 8192)
                if r.random() < 0.1:
                    os.fsync(fd)
                os.close(fd)
        elif x < 0.86:
            f = r.choice(files + dirs)
            if not os.path.islink(f):
                os.setxattr(f, f"user.{r.randrange(4)}",
                            bytes(r.choice([5, 700, 5000, 30000])))
        elif x < 0.95:
            os.unlink(files.pop(r.randrange(len(files))))
        else:
            i, j = r.randrange(len(files)), r.randrange(len(files))
            if i != j:
                try:
                    os.rename(files[i], files[j])
                except OSError as e:            # a folder with one project
                    if e.errno != errno.EXDEV:
                        raise
                    continue
                files.pop(i)

def fails(want, fn, *a, **k):
    try:
        fn(*a, **k)
    except OSError as e:
        if e.errno == want:
            return
        raise
    raise ValueError(f"line {sys._getframe(1).f_lineno}: no error "
                     f"{errno.errorcode[want]}")

def expect(got, want):
    if got != want:
        raise ValueError(f"line {sys._getframe(1).f_lineno}: {got}, not {want}")

def child(fn):
    pid = os.fork()
    if not pid:
        try:
            fn()
        except BaseException as e:
            print("child:", repr(e))
            sys.stdout.flush()
            os._exit(1)
        os._exit(0)
    return os.waitpid(pid, 0)[1]

def as_user(fn, uid=2000):
    """In a process without the rights of root"""
    def run():
        os.setgroups([])
        os.setresgid(uid, uid, uid)
        os.setresuid(uid, uid, uid)
        fn()
    return child(run)

def project():
    """Flags of files, and a folder whose files have one project"""
    bs = os.statvfs(M).f_bsize
    d, f = M + "/p", M + "/p/f"
    os.mkdir(d)
    open(M + "/before", "w").close()
    attrs(d, INHERIT, 42)
    os.mkdir(d + "/sub")
    open(d + "/sub/f", "w").close()
    os.symlink("x" * 100, d + "/link")
    os.mkfifo(d + "/fifo")
    for x in "/sub", "/sub/f", "/link", "/fifo":
        expect(attrs(d + x), (INHERIT if x == "/sub" else 0, 42))
    expect(get(2, 42)[1], 5)
    # Nothing of another project gets in
    fails(errno.EXDEV, os.link, M + "/before", d + "/l")
    fails(errno.EXDEV, os.rename, M + "/before", d + "/l")
    attrs(M + "/before", 0, 42)
    os.rename(M + "/before", d + "/l")
    os.mkdir(M + "/before2")
    expect(get(2, 42)[1], 6)
    # Its limits count for everybody but root
    os.chmod(d, 0o777)
    limits(2, 42, bh=get(2, 42)[0] + 10 * bs, ih=8)
    st, all = os.statvfs(d + "/sub"), os.statvfs(M)
    expect((st.f_blocks, st.f_bavail, st.f_files, st.f_ffree),
           (get(2, 42)[0] // bs + 10, 10, 8, 2))
    if all.f_blocks <= st.f_blocks or os.statvfs(M + "/before2").f_blocks != all.f_blocks:
        raise ValueError("size of the whole volume")
    def hard():
        with open(f, "wb", 0) as h:
            n = 0
            try:
                while n < 100:
                    n += h.write(bytes(bs)) // bs
            except OSError as e:
                expect(e.errno, errno.EDQUOT)
        expect(n, 10)
        open(d + "/one", "w").close()
        fails(errno.EDQUOT, os.open, d + "/two", os.O_CREAT)
        # One from elsewhere has no room either
        with open(M + "/mine/f", "wb") as h:
            h.write(bytes(bs))
        fails(errno.EDQUOT, attrs, M + "/mine/f", 0, 42)
        expect(attrs(M + "/mine/f"), (0, 0))
    os.mkdir(M + "/mine")
    os.chown(M + "/mine", 2001, 2001)
    expect(as_user(hard, 2001), 0)
    # Flags
    fails(errno.EOPNOTSUPP, attrs, f, 0x8000, 42)      # DAX
    fails(errno.EOPNOTSUPP, attrs, f, INHERIT, 42)
    attrs(f, IMMUTABLE | NODUMP, 42)
    fails(errno.EPERM, os.open, f, os.O_WRONLY)
    fails(errno.EPERM, os.unlink, f)
    attrs(f, 0, 42)
    os.close(os.open(f, os.O_WRONLY))
    attrs(f, APPEND | SYNC | NOATIME, 42)
    fails(errno.EPERM, os.open, f, os.O_WRONLY)
    with open(f, "ab", 0) as h:
        h.write(b"x")

def flags():
    """The same after a mount"""
    expect(attrs(M + "/p/f"), (APPEND | SYNC | NOATIME, 42))
    fails(errno.EPERM, os.open, M + "/p/f", os.O_WRONLY)
    expect(attrs(M + "/p/link"), (0, 42))
    attrs(M + "/p/f", 0, 0)
    print("projects and flags are right")

def limit():
    bs = os.statvfs(M).f_bsize
    d = M + "/u"
    os.mkdir(d)
    os.chown(d, 2000, 2000)
    expect(get(0, 2000)[:2], (bs, 1))
    limits(0, 2000, bh=20 * bs, ih=5)
    def hard():
        fd = os.open(d + "/f", os.O_CREAT | os.O_WRONLY)
        # As much as there is room for, and then nothing
        n = 0
        try:
            while n < 100:
                n += os.write(fd, bytes(30 * bs)) // bs
        except OSError as e:
            expect(e.errno, errno.EDQUOT)
        expect(n, 19)
        fails(errno.EDQUOT, os.pwrite, fd, b"x", 30 * bs)
        os.pwrite(fd, b"x" * bs, 0)             # it has this block
        fails(errno.EDQUOT, os.posix_fallocate, fd, 40 * bs, bs)
        fails(errno.EDQUOT, os.mkdir, d + "/d")
        fails(errno.EDQUOT, os.setxattr, d + "/f", "user.a", bytes(20000))
        os.ftruncate(fd, 10 * bs)
        os.close(fd)
        for i in range(3):
            os.close(os.open(f"{d}/n{i}", os.O_CREAT))
        fails(errno.EDQUOT, os.open, d + "/n3", os.O_CREAT)
        fails(errno.EDQUOT, os.symlink, "x", d + "/l")
        if os.path.lexists(d + "/l") or os.path.exists(d + "/n3"):
            raise ValueError("a file is there")
        os.link(d + "/f", d + "/hard")          # no new file
        os.unlink(d + "/hard")
        os.rename(d + "/n0", d + "/n1")
        os.close(os.open(d + "/n3", os.O_CREAT))
    expect(as_user(hard), 0)
    expect(get(0, 2000)[:2], (11 * bs, 5))
    def mapped():
        fd = os.open(d + "/n1", os.O_RDWR)
        os.ftruncate(fd, 64 * bs)
        m = mmap.mmap(fd, 64 * bs)
        for i in range(64):
            m[i * bs] = 1
    expect(as_user(mapped), 7)                  # SIGBUS
    expect(get(0, 2000)[0], 20 * bs)
    # Root can go over it
    with open(d + "/f", "ab") as f:
        f.write(bytes(5 * bs))
    os.sync()
    expect(get(0, 2000)[0], 25 * bs)
    # chown to somebody who has no room, with only the right to do that
    open(M + "/other", "w").close()
    os.chown(M + "/other", 3000, 3000)
    def give():
        head = ctypes.create_string_buffer(struct.pack("<Ii", 0x20080522, 0))
        sets = ctypes.create_string_buffer(struct.pack("<6I", 1, 1, 0, 0, 0, 0))
        if libc.capset(head, sets):
            raise OSError(ctypes.get_errno(), "capset")
        fails(errno.EDQUOT, os.chown, M + "/other", 2000, -1)
        os.chown(M + "/other", 3000, 2000)
    expect(child(give), 0)
    expect(get(0, 3000)[:2], (0, 1))
    expect(get(1, 3000)[:2], (0, 0))
    st = os.stat(M + "/other")
    expect((st.st_uid, st.st_gid), (3000, 2000))
    # chown takes setuid away
    os.chmod(M + "/other", 0o4755)
    os.chown(M + "/other", 3001, -1)
    expect(os.stat(M + "/other").st_mode & 0o7777, 0o755)

    # Soft limits, with a time of two seconds
    call(SETINFO, 0, 0, struct.pack("<QQII", 2, 2, 0, 3))
    for x in "f", "n1", "n2", "n3":
        os.unlink(f"{d}/{x}")
    limits(0, 2000, bs=4 * bs, isoft=3)
    expect(get(0, 2000)[6:8], (0, 0))
    def soft():
        with open(d + "/s", "wb") as f:
            f.write(bytes(6 * bs))
        time.sleep(3)
        fd = os.open(d + "/s", os.O_WRONLY)
        fails(errno.EDQUOT, os.pwrite, fd, b"x", 10 * bs)
        os.ftruncate(fd, 2 * bs)
        os.pwrite(fd, bytes(2 * bs), 2 * bs)    # the time starts again
        os.close(fd)
        for i in range(2):
            os.close(os.open(f"{d}/q{i}", os.O_CREAT))
        time.sleep(3)
        fails(errno.EDQUOT, os.open, d + "/q3", os.O_CREAT)
        os.unlink(d + "/q0")
        os.unlink(d + "/q1")
        os.close(os.open(d + "/q0", os.O_CREAT))
    expect(as_user(soft), 0)
    # Those of root are kept, but do not count
    limits(0, 0, bh=1 << 20, isoft=1)
    expect(get(0, 0)[2:8], (1 << 20, 0, 0, 1, 0, 0))
    with open(M + "/root", "wb") as f:
        f.write(bytes(3 << 20))
    b = ctypes.create_string_buffer(24)
    call(INFO, 0, 0, b)
    expect(struct.unpack("<QQ", b.raw[:16]), (2, 2))
    b = ctypes.create_string_buffer(4)
    call(FMT, 1, 0, b)
    expect(b.raw, b"\4\0\0\0")
    print("limits are right")

if CMD == "on":
    for kind in 0, 1, 2:
        call(ON, kind, 4, M.encode())
elif CMD == "off":
    for kind in 0, 1, 2:
        call(OFF, kind)
    fails(errno.ESRCH, get, 0, 0)
elif CMD == "work":
    work(int(sys.argv[4]), int(sys.argv[5]))
elif CMD == "same":
    compare(sys.argv[4])
elif CMD == "limit":
    limit()
elif CMD == "project":
    project()
elif CMD == "flags":
    flags()
elif CMD == "load":
    # Turn quotas off and on while others work
    kids = []
    for s in range(int(sys.argv[4])):
        kids.append(os.fork())
        if not kids[-1]:
            try:
                work(100 + s, 10 ** 9, "/tmp/stop")
            except BaseException as e:
                print("work:", repr(e))
                sys.stdout.flush()
                os._exit(1)
            os._exit(0)
    end, n = time.time() + int(sys.argv[5]), 0
    while time.time() < end:
        for kind in 0, 1, 2:
            call(OFF, kind)
        time.sleep(0.05)
        for kind in 0, 1, 2:
            call(ON, kind, 4, M.encode())
        time.sleep(0.2)
        n += 1
    open("/tmp/stop", "w").close()
    for k in kids:
        expect(os.waitpid(k, 0)[1], 0)
    os.unlink("/tmp/stop")
    print(f"counted {n} times")
elif CMD == "stall":
    # Whoever writes must not wait until all files are counted
    r, w = os.pipe()
    kid = os.fork()
    if not kid:
        fd, worst, n = os.open(M + "/w", os.O_RDWR | os.O_CREAT), 0, 0
        while not os.path.exists("/tmp/stop"):
            t = time.time()
            os.pwrite(fd, b"x" * (1 << 20), (n % 64) << 20)
            worst, n = max(worst, time.time() - t), n + 1
        os.write(w, f"{worst} {n}".encode())
        os._exit(0)
    time.sleep(1)
    t = time.time()
    call(ON, 0, 4, M.encode())
    t = time.time() - t
    open("/tmp/stop", "w").close()
    expect(os.waitpid(kid, 0)[1], 0)
    os.unlink("/tmp/stop")
    worst, n = os.read(r, 100).decode().split()
    print(f"counted in {t:.1f} s, {n} MiB written, one of them took "
        f"{float(worst):.1f} s")
    if t < 3:
        print("that was too fast to see a stall")
    elif float(worst) > 1 + t / 2:
        sys.exit("a write waited for the count")
elif CMD == "down":
    fd = os.open(M, os.O_RDONLY)
    fcntl.ioctl(fd, 0x8004587D, struct.pack("I", int(sys.argv[4])))
P
bad=0 V=
fail() { echo "FAIL: $*"; dmesg | tail -n 8; bad=$((bad + 1)); }
mnt() { mount -t advfs -o "experimental,usrquota,grpquota,prjquota,$1" "$V" $M 2>/tmp/err; }
q() { local c=$1; shift; python3 /tmp/v5quota.py "$c" "$V" $M "$@"; }
check() {
	command -v v5check >/dev/null || return 0
	v5check $I > /tmp/check 2>&1 && { tail -n 1 /tmp/check; return 0; }
	fail "$*: v5check"; head -n 20 /tmp/check; return 1
}
mkfs() {	# KiB of a block, size
	[ -z "$V" ] || losetup -d "$V"
	V=
	rm -f $I
	truncate -s "${2:-600m}" $I
	/opt/advfs/mkfs_advfs -x v5 -b "$1"k $I > /tmp/err 2>&1 || return 1
	V=$(losetup -f --show $I)
}

page=$(getconf PAGESIZE)
for bs in 4 16 64; do
	mkfs $bs || { fail "mkfs $bs: $(cat /tmp/err)"; break; }
	if ! mnt rw; then
		[ $((bs * 1024)) -gt "$page" ] && { echo "no blocks of $bs KiB"; break; }
		fail "$bs: no mount"; break
	fi
	echo "== blocks of $bs KiB: files from before"
	grep "$M" /proc/mounts | grep -q "usrquota,grpquota,prjquota" || fail "options"
	q work 1 1500 || fail "$bs: work"
	q on || fail "$bs: on"
	q same "$bs, counted" || fail "$bs: counted"
	q work 2 3000 || fail "$bs: work"
	q same "$bs, more work" || fail "$bs: more work"
	umount $M; check "$bs: work"
	mnt ro || fail "$bs: read-only"
	q same "$bs, read-only" || fail "$bs: read-only"
	umount $M
	mnt rw || fail "$bs: mount"
	q same "$bs, mounted again" || fail "$bs: mounted again"

	echo "== blocks of $bs KiB: a crash"
	q work 3 1000 || fail "$bs: work"
	q down 2
	umount $M
	mnt rw || fail "$bs: mount after a crash"
	q same "$bs, after a crash" || fail "$bs: after a crash"
	umount $M; check "$bs: crash"
	mnt rw || fail "$bs: mount"

	echo "== blocks of $bs KiB: counting while files change"
	q load 4 20 || fail "$bs: load"
	q same "$bs, load" || fail "$bs: load"
	umount $M; check "$bs: load"
	# Quotas that are off have no use any more
	mnt rw; q off || fail "$bs: off"
	q work 4 500 || fail "$bs: work"
	umount $M; mnt rw
	q same off > /tmp/out 2>&1 && fail "$bs: on after a mount"
	{ q on && q same "$bs, on again"; } || fail "$bs: on again"
	rm -r /mnt/test/w*
	q same "$bs, empty" || fail "$bs: empty"

	echo "== blocks of $bs KiB: limits"
	q limit || fail "$bs: limits"
	q same "$bs, limits" || fail "$bs: limits"
	q project || fail "$bs: projects"
	q same "$bs, projects" || fail "$bs: projects"
	umount $M; check "$bs: limits"
	mnt rw
	q flags || fail "$bs: flags"
	q same "$bs, flags" || fail "$bs: flags"
	umount $M
done

echo "== write while many files are counted"
mkfs 4; mnt rw
python3 -c '
import os, sys
for d in range(250):
    os.mkdir(f"{sys.argv[1]}/d{d}")
    for i in range(1000):
        os.close(os.open(f"{sys.argv[1]}/d{d}/{i}", os.O_CREAT | os.O_WRONLY))
' $M || fail "many files"
old=$(cat /proc/sys/vm/dirty_ratio /proc/sys/vm/dirty_background_ratio)
echo 4194304 > /proc/sys/vm/dirty_background_bytes
echo 8388608 > /proc/sys/vm/dirty_bytes
q stall || fail stall
set -- $old
echo $1 > /proc/sys/vm/dirty_ratio
echo $2 > /proc/sys/vm/dirty_background_ratio
q off; q on; q same stall || fail "count after stall"
umount $M; check stall

echo "== a full volume"
{ mkfs 4 40m && mnt rw && q on; } || fail "small volume"
for i in {1..200}; do
	head -c 300000 /dev/zero > $M/f$i
	chown $((i * 1000)) $M/f$i
done 2>/dev/null
for i in {1..200}; do chown $((i * 1000 + 500)) $M/f$i; done 2>/dev/null
q same full || fail full
rm /mnt/test/f* || fail "rm on a full volume"
q same "emptied" || fail emptied
umount $M; check full

if command -v repquota >/dev/null; then
	echo "== the tools"
	mkfs 4; mnt rw
	{ quotacheck -ugc $M && quotaon -ug $M; } || fail quotaon
	setquota -u 2000 0 100 0 6 $M || fail setquota
	quota -u -v -w -p 2000 | grep -q " 100 .* 6 " ||
	    { quota -u -v -w -p 2000; fail quota; }
	# It reads the files of quotacheck if it does not know that the quotas
	# of this filesystem are somewhere else, and refuses their format
	if repquota -unv $M > /tmp/out 2>&1; then
		grep -q "^#2000 .* 100 .* 6" /tmp/out ||
		    { cat /tmp/out; fail repquota; }
	else
		echo "this repquota does not know version 5"
	fi
	quotaoff -ug $M || fail quotaoff
	umount $M; check tools
fi
dmesg | grep -E "corrupt|turn quotas" && fail "messages"
echo "$bad failures"
[ $bad = 0 ]
