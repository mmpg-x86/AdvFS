#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""faults.py -- make memory and the disk fail while a filesystem is used

faults.py <v4|v5> <device> <seconds> <seed>
    In each round the kernel refuses some allocations, or the disk some requests, while
    fsstress runs and while the filesystem is mounted and unmounted. Every error is fine for
    a program. But the kernel must not report a bug, nothing may hang, and once the errors
    are over the volume has to mount and fsck_advfs must find nothing.
"""
import os
import random
import re
import subprocess
import sys
import time

try:
    import stale
except ImportError:
    stale = None
    print("no stale.py: nobody looks for the old contents of other files", flush=True)

FORMAT, DEV, SECS, SEED = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
V5, M, DBG = FORMAT == "v5", "/mnt/test", "/sys/kernel/debug"
FAIL_DISK = f"/sys/class/block/{os.path.basename(DEV)}/make-it-fail"
rnd = random.Random(SEED)
BUGS = re.compile(r"BUG:|WARNING:|KASAN|UBSAN|possible circular|blocked for more|Oops|"
                  r"general protection|inconsistent lock|suspicious RCU")


class Bad(Exception):
    pass


def out(*a):
    print(f"[{time.monotonic():.0f}]", *a, flush=True)


def put(path, v):
    with open(path, "w") as f:
        f.write(str(v))


stuck = []
zeroing = [0, 0]        # steps of stale.py, and how many got an error


def dump():
    # What follows are no reports of the kernel, see qemu-xfstests.sh
    put("/dev/kmsg", "ADVFS_STATE_DUMP\n")
    put("/proc/sysrq-trigger", "w")
    time.sleep(2)
    with open(f"/out/stuck-{len(stuck)}.txt", "w") as f:
        subprocess.run(["dmesg"], stdout=f, check=False)


def run(*cmd, limit=300):
    """The exit status and what it says. Something that does not end while there are errors
    is a bug, but the rounds go on if it ends without them."""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         errors="replace")
    try:
        text = p.communicate(timeout=limit)[0]
        return p.returncode, text
    except subprocess.TimeoutExpired:
        pass
    dump()
    quiet()
    name = " ".join(os.path.basename(c) for c in cmd if c in ("mount", "umount"))
    try:
        text = p.communicate(timeout=120)[0]
    except subprocess.TimeoutExpired:
        raise Bad(f"{name or cmd[0]} hangs, also without errors") from None
    stuck.append(name or cmd[0])
    out(f"{stuck[-1]} did not end in {limit} s with errors, but ended without them")
    return p.returncode, text


def need(*cmd):
    rc, text = run(*cmd)
    if rc:
        raise Bad(f"{' '.join(cmd)}: exit {rc}\n" + "\n".join(text.splitlines()[:40]))


def mkfs():
    if V5:
        need("/opt/advfs/mkfs_advfs", "-F", "-x", "v5", "-b",
             f"{rnd.choice((4, 4, 16, 64))}k", DEV)
    else:
        size = int(run("blockdev", "--getsize64", DEV)[1]) >> 20
        need("/opt/advfs/mkfs_advfs", "-F", "-s", f"{size}m", "-d", "faults",
             "-f", "default", DEV)


OPTS = "usrquota,grpquota" + (",prjquota,experimental" if V5 else "")


def mount(*pre):
    return run(*pre, "mount", "-t", "advfs", "-o", OPTS, DEV, M)[0] == 0


def fault(name, **kv):
    for k, v in {"verbose": 0, "times": -1, "interval": 1, "space": 0, **kv}.items():
        put(f"{DBG}/{name}/{k.replace('_', '-')}", v)


def quiet():
    for f in "failslab", "fail_page_alloc", "fail_make_request":
        put(f"{DBG}/{f}/probability", 0)
    put(FAIL_DISK, 0)


# A program and its children get the errors, and no other
FAILING = ("bash", "-c", 'echo 1 > /proc/self/make-it-fail; exec "$@"', "-")


def running():
    return subprocess.run(["pgrep", "-x", "fsstress"], capture_output=True,
                          check=False).returncode == 0


def stress(where, secs, pre):
    subprocess.Popen([*pre, "/xfstests/ltp/fsstress", "-d", where,
                      "-p", str(rnd.choice((1, 4, 8))), "-n", "10000000",
                      "-s", str(rnd.randrange(1 << 30))], stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, start_new_session=True)
    time.sleep(secs)
    # Its children go on without it, so all of them are killed, and have to end
    late = time.time() + 300
    while running() and time.time() < late:
        subprocess.run(["pkill", "-9", "-x", "fsstress"], check=False)
        time.sleep(0.2)
    if not running():
        return
    dump()
    quiet()
    late = time.time() + 120
    while running():
        time.sleep(1)
        if time.time() > late:
            raise Bad("fsstress cannot be killed, also without errors")
    stuck.append("a killed fsstress")
    out("fsstress could not be killed for 300 s with errors, but ended without them")


# KINDS in the environment: only these, for a closer look at one
KINDS = os.environ.get("KINDS", "slab page both disk disk all" + " zeroing" * 2 * bool(stale)).split()


def one(n):
    kind = rnd.choice(KINDS)
    if not mount():
        raise Bad("no mount without errors")
    if stale and n % 3 == 0:
        stale.junk(M, 400)
    if kind in ("slab", "both", "all"):
        fault("failslab", probability=rnd.choice((1, 1, 3, 10)), task_filter="Y",
              ignore_gfp_wait="N", interval=rnd.choice((1, 10, 100)))
    if kind in ("page", "both", "all"):
        fault("fail_page_alloc", probability=rnd.choice((1, 3, 10)), task_filter="Y",
              ignore_gfp_wait="N", min_order=0, interval=rnd.choice((1, 10, 100)))
    d = f"{M}/r{n % 4}"
    run("mkdir", "-p", d)
    if kind in ("disk", "all"):
        put(FAIL_DISK, 1)
        fault("fail_make_request", probability=rnd.choice((1, 1, 5)), task_filter="N",
              interval=rnd.choice((1, 50, 1000)))
    if kind == "zeroing":       # see "fail" in stale.py
        put(FAIL_DISK, 1)
        fault("fail_make_request", probability=rnd.choice((10, 50, 100)), task_filter="Y")
    pre = FAILING if kind != "zeroing" else ()
    secs = rnd.randrange(5, 40)
    ranges = [] if not stale else [subprocess.Popen(
        [*pre, sys.executable, os.path.abspath(stale.__file__), "work", f"{M}/z{i}",
         f"/tmp/z{i}", str(secs), *(["fail"] if kind == "zeroing" else [])], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        text=True) for i in range(2)]
    stress(d, secs, pre)
    late = time.time() + 120
    for p in ranges:    # its time is over
        while p.poll() is None and time.time() < late:
            time.sleep(0.2)
        if p.poll() is None:
            p.kill()    # with errors it can wait for long, and that is looked at elsewhere
            p.wait()
        text = p.stdout.read()  # without memory python itself can fail, with nothing in it
        if p.returncode == 1 and "FAIL" in text:
            raise Bad("ranges: " + text[:2000])
        if m := re.search(r"steps, errors: \((\d+), (\d+)\)", text):
            zeroing[0] += int(m[1])
            zeroing[1] += int(m[2])
    for _ in range(rnd.randrange(4)):   # the start and the end get errors too
        run("umount", M)
        if not os.path.ismount(M):
            mount(*FAILING)
    quiet()
    for _ in range(100):
        if not os.path.ismount(M):
            break
        run("umount", M)
        time.sleep(0.2)
    else:
        raise Bad("umount does not work after the errors")
    # The log is replayed, now without errors
    if not mount():
        raise Bad(f"after errors ({kind}) it does not mount")
    for i in range(2 if stale else 0):
        try:
            stale.check(f"{M}/z{i}", f"/tmp/z{i}")
        except stale.Stale as e:
            raise Bad(f"after errors ({kind}), ranges {i}: {e}") from None
    s = os.statvfs(M)
    if s.f_bavail < s.f_blocks * 0.4:
        need("find", M, "-mindepth", "1", "-maxdepth", "1", "-name", "r[0-9]*",
             "-exec", "rm", "-r", "-f", "{}", "+")
    need("umount", M)
    need("/opt/advfs/fsck_advfs", "-n", *(["--strict"] if V5 else []), DEV)
    log = run("dmesg", "-c")[1]
    hits = [l for l in log.splitlines() if BUGS.search(l)]
    if hits and not stuck:
        with open("/out/faults-dmesg.txt", "w") as f:
            f.write(log)
        raise Bad("kernel: " + "\n".join(hits[:5]))
    return kind


n, kinds = 0, {}
end = time.time() + SECS
try:
    quiet()
    while time.time() < end:
        if n % 20 == 0:
            mkfs()
            for i in range(2):
                open(f"/tmp/z{i}", "w").close()
        k = one(n)
        kinds[k] = kinds.get(k, 0) + 1
        n += 1
        if n % 10 == 0:
            out(f"{n} rounds", kinds)
except Bad as e:
    out(f"FAIL: round {n}, seed {SEED}: {e}")
    quiet()
    log = subprocess.run(["dmesg"], capture_output=True, text=True, errors="replace").stdout
    with open("/out/faults-dmesg.txt", "a") as f:
        f.write(log)
    subprocess.run(["umount", M], check=False)
    subprocess.run(f"dd if={DEV} bs=1M iflag=direct status=none | "
                   "xz -T4 -1 > /out/faults.img.xz", shell=True, check=False)
    sys.exit(1)
if stuck:
    out(f"FAIL: {' and '.join(sorted(set(stuck)))} did not end while there were errors, "
        f"seed {SEED}, {len(stuck)} times in {n} rounds")
    sys.exit(1)
out(f"{n} rounds, nothing found:", kinds, "steps and errors of stale.py:", zeroing)
