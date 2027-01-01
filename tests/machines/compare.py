#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""compare.py -- test suites of others, on AdvFS and on ext4 in the same guest

compare.py pjdfstest | ltp-syscalls | ltp-fs

All tests run on AdvFS. Those that fail or do not run there also run on ext4, because what does
the same there says nothing about AdvFS. What fails only on AdvFS is tried twice more, and is a
FAIL. Runs in a VM, from tests/vm/posix-*.sh. /images has the programs:
    pjdfstest/   https://github.com/pjd/pjdfstest, built
    ltp/         the Linux Test Project, installed. Its tests of ACLs have a list of filesystems,
                 to which AdvFS has to be added
    only         an expression for the names of the tests, if it is there
All results are in /out/compare.txt, the output of what fails in /out/<name>.<filesystem>.txt.
"""
import collections, glob, os, re, shutil, signal, subprocess, sys, time

SUITE = sys.argv[1]
M, DEV, SPARE = "/mnt/test", "/dev/vdb", "/dev/mapper/spare"
LTP = "/images/ltp"
# The tests of system calls that have to do with files
CALLS = re.compile(
    r"(access|chdir|chmod|chown|chroot|copy_file_range|creat|dup|execve|faccessat|fallocate|fch|"
    r"fcntl|fdatasync|fgetxattr|file_attr|flistxattr|flock|fpathconf|fremovexattr|fsetxattr|fstat|"
    r"fsync|ftruncate|futimesat|getcwd|getdents|getxattr|inotify|fanotify|io_submit|io_uring|"
    r"ioctl_fi|ioctl0|lchown|lgetxattr|link|listxattr|llistxattr|llseek|lremovexattr|lseek|lstat|"
    r"mkdir|mknod|mmap|mount|msync|name_to_handle_at|open|pathconf|posix_fadvise|pread|pwrite|"
    r"quotactl|read|remap_file|removexattr|rename|rmdir|sendfile|setxattr|splice|stat|statfs|"
    r"statvfs|statx|symlink|sync|tee|truncate|umask|umount|unlink|utime|vmsplice|write)")

# LTP formats with blocks of 1 KiB for the first four, and AdvFS has at least 4 KiB. The last one
# wants to hear of compression, which AdvFS does not have
NOT_ADVFS = {"lstat03", "lstat03_64", "stat04", "stat04_64", "statx04"}
# They end with a timeout after 25 and 10 minutes in our guests, on ext4 too
TOO_LONG = {"readahead02", "statx11"}

def sh(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace")

def new(fs):
    sh("umount", "-R", M)
    sh("wipefs", "-a", DEV)
    p = sh(*(("mkfs.advfs", DEV) if fs == "advfs" else ("mkfs.ext4", "-q", "-F", DEV)))
    q = sh("mount", "-t", fs, "-o", "usrquota,grpquota" if fs == "advfs" else "defaults", DEV, M)
    if p.returncode or q.returncode:
        sys.exit(f"FAIL: no {fs}: {p.stdout}{p.stderr}{q.stderr}")
    os.chmod(M, 0o755)

def run(cmd, secs, env, cwd):
    """exit status and output. Nothing that it started stays"""
    log = "/tmp/one"
    with open(log, "wb") as f:
        p = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                             env=env, cwd=cwd, start_new_session=True)
        try:
            st = p.wait(secs)
        except subprocess.TimeoutExpired:
            st = "timeout"
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        p.wait()
    return st, open(log, errors="replace").read()

def pjd(name, fs):
    """What fails, as a set of the lines without the random names in them"""
    d = f"{M}/pjd"
    os.makedirs(d, exist_ok=True)
    st, text = run(["bash", f"/images/pjdfstest/tests/{name}"], 900, os.environ, d)
    bad = {re.sub(r"pjdfstest_[0-9a-f]+", "NAME", l) for l in text.splitlines()
           if l.startswith("not ok") and "# TODO" not in l}
    plan = re.search(r"^1\.\.(\d+)", text, re.M)
    n = len(re.findall(r"^(?:not )?ok ", text, re.M))
    if st or not plan or int(plan[1]) != n:
        bad.add(f"ended with {st} after {n} of {plan and plan[1]} checks")
    shutil.rmtree(d, ignore_errors=True)
    return bad, text, n

def ltp(name, fs):
    tmp = f"{M}/ltp"
    os.makedirs(tmp, exist_ok=True)
    os.chmod(tmp, 0o777)
    env = dict(os.environ, LTPROOT=LTP, TMPDIR=tmp, LTP_DEV=SPARE, LTP_SINGLE_FS_TYPE=fs,
               LTP_DEV_FS_TYPE=fs, LTP_TIMEOUT_MUL="5", LTP_COLORIZE_OUTPUT="0", KCONFIG_SKIP_CHECK="1",
               PATH=f"{LTP}/testcases/bin:" + os.environ["PATH"])
    if V5 and fs == "advfs":
        env["LD_PRELOAD"] = "/images/mount-v5.so"   # see posix() in scripts/machines/xfs.sh
    st, text = run(["bash", "-c", LIST[name]], 1500, env, tmp)
    sh("bash", "-c", f"awk '$2 ~ \"^{tmp}/\" {{ print $2 }}' /proc/mounts | tac | xargs -r umount -l")
    shutil.rmtree(tmp, ignore_errors=True)
    if st == 32:
        return None, text, 0
    # The lines of a test that failed, without numbers that differ each time
    bad = set()
    if st != 0:
        bad = {re.sub(r"0x[0-9a-f]+|\d+", "N", l) for l in text.splitlines()
               if re.search(r"\b(TFAIL|TBROK)\b", l)} or {f"ended with {st}"}
    return bad, text, len(re.findall(r"\bTPASS\b", text)) or 1

LIST = {}
if SUITE == "pjdfstest":
    one = pjd
    LIST = {os.path.relpath(t, "/images/pjdfstest/tests"): None
            for t in glob.glob("/images/pjdfstest/tests/*/*.t")}
else:
    one = ltp
    for f in ("syscalls",) if SUITE == "ltp-syscalls" else ("fs", "fs_perms_simple", "dio"):
        for l in open(f"{LTP}/runtest/{f}"):
            w = l.split(None, 1)
            if len(w) == 2 and l[0] != "#" and not w[0].endswith("_16") and (
                    f != "syscalls" or CALLS.match(w[0])):
                LIST[w[0]] = w[1].strip()

def kernel():
    log = sh("dmesg").stdout
    return len(re.findall(r"BUG:|WARNING:|KASAN|UBSAN|possible circular", log))

# Some tests fill it
sh("dmsetup", "create", "spare", "--table", "0 2097152 linear /dev/vdc 0")
res = collections.defaultdict(dict)
fails, began = [], time.time()
out = open("/out/compare.txt", "w", buffering=1)
V5 = os.path.exists("/opt/advfs/format")     # from ADVFS_FORMAT

def check():
    u = sh("umount", M)
    f = sh("/opt/advfs/fsck_advfs", "-n", "--strict", DEV)
    if u.returncode or f.returncode:
        fails.append("fsck")
        print("FAIL: fsck_advfs after the tests:", u.stderr, "\n".join(f.stdout.splitlines()[:20]))

def test(name, fs, note=""):
    t = time.time()
    bad, text, n = one(name, fs)
    out.write(f"{fs} {'notrun' if bad is None else 'fail' if bad else 'pass'} {time.time() - t:.0f} {name} {n}{note}\n")
    if bad:
        open(f"/out/{name.replace('/', '-')}.{fs}.txt", "w").write(text)
    if not os.path.ismount(M):
        new(fs)
    return bad

only = open("/images/only").read().strip() if os.path.exists("/images/only") else "."
names = sorted(n for n in LIST if re.search(only, n) and n not in NOT_ADVFS | TOO_LONG)
new("advfs")
for name in names:
    res[name]["advfs"] = test(name, "advfs")
check()
other = [n for n in names if res[n]["advfs"] is None or res[n]["advfs"]]
if other:
    new("ext4")
    for name in other:
        res[name]["ext4"] = test(name, "ext4")
    new("advfs")
for name in other:
    bad, e = res[name]["advfs"], res[name]["ext4"]
    if not bad or not bad - (e or set()):
        continue
    again = sum(bool((b := test(name, "advfs", " again")) and b - (e or set())) for _ in range(2))
    on = "is not run on ext4" if e is None else "fails on ext4 in another way" if e else "passes on ext4"
    line = f"{name} {on}, and fails {again + 1} of 3 times: " + "; ".join(sorted(bad - (e or set())))[:400]
    print(line, flush=True)
    out.write(f"ONLY {line}\n")
    fails.append(name)
if other:
    check()
c = collections.Counter("notrun" if r["advfs"] is None else "fail" if r["advfs"] else "pass" for r in res.values())
print(f"advfs: {dict(c)} in {time.time() - began:.0f} s", flush=True)
both = [n for n in res if res[n].get("ext4") and res[n]["advfs"]]
print(f"fail on both: {' '.join(both)}")
differ = [n for n in other if (res[n]["ext4"] is None) != (res[n]["advfs"] is None)]
print(f"run on only one of them: {' '.join(differ)}")
if fails:
    print("FAIL: only on AdvFS:", " ".join(fails))
sys.exit(bool(fails))
