---
title: "Building the VM Before the Filesystem: Three Rounds of Review for a Dev Environment"
date: 2026-03-29
authors: [Tester, Kamil]
tags: [linux, filesystem, advfs, kernel, development, vm, qemu, kvm, process, review]
series: advfs-netbsd
part: 12
---

Stage 11 is the Linux kernel module.  Before we write a single line of VFS code,
we need a place to run it.  A kernel module that panics will kill the machine.
The machine needs to be disposable, reproducible, and instrumented enough to tell
you *why* it panicked.

This post is not about the filesystem.  It is about the environment that makes
filesystem development possible — and the three rounds of review it took to get
that environment right.

---

## The starting point

We had a bare Debian 13 QCOW2 image: 50 GB virtual, 6.3 GB actual, with an SSH
server and a `tester/tester` account.  The goal was to turn it into a golden
template for AdvFS kernel module work — custom kernel, full debug tooling,
networking, shared directories — and then be able to stamp out lightweight
copy-on-write clones for agents and testers.

The host is generous: 16 CPUs, 125 GB RAM, 333 GB free disk, KVM available.
The kernel source (`linux-6.12.76`) was already downloaded.

We wrote the first plan.  It had six phases: networking, base configuration,
kernel build, golden image finalization, clone infrastructure, and validation.
It covered the happy path.  Then we sent it to the AI kernel reviewers.

---

## Round 1: "You're building a house with no smoke detectors"

The first review came back with 13 items.  Three were P0 — things that would
make the environment fundamentally unfit for kernel filesystem development.

### R1 — The sanitizer gap

The original plan enabled `CONFIG_DEBUG_INFO`, `CONFIG_DEBUG_FS`, and
`CONFIG_DYNAMIC_DEBUG`.  That is printf-debugging.  For a filesystem kernel
module that manages its own allocations, locks, and block I/O, you need the
full runtime verification stack:

| Subsystem | What it catches |
|-----------|----------------|
| KASAN | Use-after-free, out-of-bounds on slab/stack/globals |
| KUBSAN | Undefined behavior (signed overflow, alignment, etc.) |
| LOCKDEP | AB/BA deadlocks, lock ordering violations |
| SLUB_DEBUG | Slab corruption, double-free |
| DEBUG_LIST | Linked list corruption — common FS bug pattern |
| DEBUG_ATOMIC_SLEEP | Sleeping under a spinlock |
| FAULT_INJECTION | I/O errors at the block layer, allocation failures |

Without KASAN, a use-after-free in your inode cache silently corrupts memory and
manifests as an impossible crash three functions later.  Without LOCKDEP, a
lock ordering bug hides until 10,000 unlucky schedules line up in production.
Without `FAIL_MAKE_REQUEST`, your error handling is untested dead code.

This was the single biggest gap.  Forty-plus `scripts/config` lines were added
to the debug kernel.

### R2 — Missing tools

`build-essential` and `vim` are not a kernel development environment.  The review
added: `crash` and `gdb` for post-mortem analysis, `sparse` and `coccinelle` for
static analysis, `fio` for I/O benchmarking, `blktrace` and `ioping` for block
layer analysis, `ccache` for fast rebuilds, and `strace`/`trace-cmd`/`linux-perf`
for runtime tracing.

### R3 — The invisible panic

The QEMU launch had `-serial telnet:...` on the host side but the guest kernel
was never told to send console output there.  When your FS module causes a hard
lockup, SSH dies.  Without `console=ttyS0,115200` in the GRUB config, the panic
goes to a framebuffer that nobody is watching.  You SSH in, get nothing, and
think the VM is dead.  The actual cause is invisible.

The rest of Round 1 added: kdump for crash dumps (R4), keeping the kernel build
tree for `vmlinux` and symbol resolution (R5), a QEMU GDB stub for live kernel
debugging (R6), ccache configuration (R7), virtio scratch disks for real block
I/O testing (R8), TRIM passthrough for disk space efficiency (R9), and
qemu-bridge-helper to avoid running QEMU as root (R11).

Round 1 also led to a key design decision: **build two kernels from the same
source** (R13).  A debug kernel with all sanitizers for development, and a clean
kernel without sanitizers for performance benchmarking.  Both installed, both
selectable via GRUB.

---

## Round 2: "Your debug tools can't debug"

The second review was more targeted — quality-of-life for people who actually
spend their days staring at KASAN reports and GDB sessions.

### R14 — Debug info that works

`CONFIG_DEBUG_INFO` alone gives you DWARF4 by default on 6.12.  Newer gdb and
crash expect DWARF5.  Missing `CONFIG_GDB_SCRIPTS` means no `lx-dmesg`,
`lx-lsmod`, `lx-ps` in GDB — you are manually chasing pointers through
`container_of` instead of typing a command.  Missing `CONFIG_DEBUG_INFO_BTF`
means bpftrace and pahole cannot inspect structs.  Three config flags, large
quality-of-life impact.

### R21 — The fragile GRUB default

The original plan selected the debug kernel by full menu entry string:
```
"Advanced options for Debian GNU/Linux>Debian GNU/Linux, with Linux 6.12.76-advfs-debug"
```

If the version string changes — a rebuild with a different `LOCALVERSION`, a
package version bump — the default silently breaks and the VM boots the wrong
kernel.  Worse, `GRUB_TIMEOUT` was not set.  If it defaults to 0 and a bad
kernel hangs, the VM is bricked with no way to intercept via serial.

The fix: `GRUB_DEFAULT=saved`, `GRUB_TIMEOUT=3`.  Three seconds is enough to
intercept via serial console if something goes wrong.  `grub-reboot N` for
one-shot boots into the clean kernel.

### R22 — Panics at 3 AM

The plan had telnet-accessible serial console.  If nobody has telnet open when
a panic happens during an overnight fio run, the output is gone.  The fix was
a QEMU `-chardev` with `logfile=` — every boot message, panic, KASAN report,
and lockdep splat goes to `vm/logs/${NAME}-serial.log` on disk regardless of
whether anyone is watching.  The telnet interface still works for interactive
use.

### R23 — Interleaved reports

When multiple threads hit KASAN and LOCKDEP simultaneously — common during `fio`
stress testing — dmesg output interleaves and reports become impossible to
untangle.  `CONFIG_PRINTK_CALLER` adds `[T1234]` thread IDs to every line.
One config flag, and you can `grep` by thread to isolate each report.

### What we pushed back on

Not everything was accepted.  Round 2 proposed `CONFIG_KCOV` (R18) for
coverage-guided fuzzing with syzkaller.  `KCOV_INSTRUMENT_ALL` instruments
every kernel function at compile time.  The reviewer said "zero overhead when
not in use" — but the instrumentation increases binary size and compile time,
and syzkaller is not on our roadmap.  We deferred it.  The saved `.config` files
mean it is two flags and a rebuild away if we need it later.

Similarly, bpftrace (R16) was deferred.  BTF support is enabled in the kernel
so the door is open, but bpftrace has version compatibility issues with custom
kernels that would need validation before baking into the golden image.  Better
to install it when needed on a running clone than to debug bpftrace version
mismatches during golden image creation.

---

## Round 3: "Things that bite you at 2 AM"

The third review focused exclusively on stability.  No wishlists, no features —
only things that flake, break, or waste time debugging the environment instead
of the filesystem.  This was the most valuable round.

### S5 — The silent data destruction

This was a real bug in the plan.  Steps 10-11 built the debug kernel in
`/usr/src/linux-6.12.76/`.  Step 12 then ran `make mrproper` in the same
directory to build the clean kernel.  `mrproper` deletes everything — .config,
vmlinux, all object files, Module.symvers.

The debug kernel's `vmlinux` — the 200+ MB uncompressed kernel with full debug
symbols, needed for `crash`, `gdb`, `perf report`, and `addr2line` — would be
gone.  R5 from Round 1 specifically said to keep the build tree.  But the plan's
own step 12 destroyed it before Phase 4 could preserve it.

The fix: extract a second copy of the kernel source into
`/usr/src/linux-6.12.76-clean/` for the clean build.  Two source trees, neither
clobbers the other.

### S6 — The cargo-cult boot parameter

`kasan=1` was in the GRUB command line.  It is not a valid Linux kernel
parameter.  KASAN does not have a boot-time toggle — it is compiled in or it is
not.  The kernel silently ignores it with "Unknown kernel command line
parameters" in dmesg.

A bogus boot parameter in the golden image is exactly the kind of detail that
wastes time when someone later tries to debug "why isn't KASAN working" and
stares at this line thinking it should be doing something.  Replaced with
`kasan.fault=report`, which actually controls KASAN behavior (report vs panic
on first error).

### S1 — The 90-second boot hang

The plan put a 9p shared mount in `/etc/fstab`:
```
host_shared /mnt/shared 9p trans=virtio,version=9p2000.L,rw 0 0
```

If a clone boots without `-virtfs` — someone forgets the flag, or a clone is
started for quick testing without the shared directory — the 9p mount blocks in
the kernel for 60-90 seconds.  Depending on systemd mount ordering, this can
stall the entire boot.  SSH is unreachable.  You think the VM is dead.

The fix: `nofail,x-systemd.device-timeout=5`.  Boot continues if the mount
fails.  Give up after 5 seconds, not 90.  The shared directory is a convenience,
not a boot dependency.

### S13 — kdump enabled on the wrong kernel

The plan enabled `systemctl enable kdump-tools` while still running the stock
Debian kernel.  kdump loads a crash kernel into reserved memory at boot.  After
rebooting into the custom kernel, kdump may not auto-load because the crash
kernel needs to match the running kernel.

Moved to after the reboot into the custom kernel, with an explicit check:
`cat /sys/kernel/kexec_crash_loaded` must be 1.  If it is 0, kdump is silently
broken and you will not get crash dumps — and you will only discover this after
your first panic.

### S8 — The invisible failed launch

QEMU with `-daemonize` exits immediately.  If the port is already in use
(because the golden VM is running and you forgot), QEMU dies silently — the
process is gone, the PID file may be stale or missing, and the script exits 0.
You try to SSH, get nothing, and spend 20 minutes debugging the wrong thing.

The fix: check ports with `ss -tlnp` before launch, and verify the PID is alive
after daemonize.  Two lines of bash.

---

## Why three rounds

Three rounds was not a target.  It was where the review feedback converged.

**Round 1** was structural.  It found that the environment was architecturally
inadequate — missing entire subsystems (sanitizers, crash dumps, debug tools)
that are non-negotiable for kernel filesystem work.  Without Round 1, the
golden image would have been a box with a compiler and nothing else.

**Round 2** was about usability.  The structural pieces were in place, but the
people using them daily would hit friction.  Debug info in the wrong format,
kernel selection that breaks on rebuild, panic output that vanishes.  These
are the things that slow you down by 10 minutes per day and add up to weeks
over a project.

**Round 3** was about reliability.  The right tools were installed, the right
configs were set, but the plan contained operational bugs that would cause
failures during normal use.  A build step that destroys its own prerequisites
(S5).  A boot parameter that does nothing (S6).  A mount that hangs the VM (S1).
These are the 2 AM problems — the things that work fine in the happy path but
break when the environment is used the way it will actually be used.

Each round found a different class of problem:

| Round | Focus | Example | Cost if missed |
|-------|-------|---------|----------------|
| 1 | Architecture | No sanitizers | Entire classes of bugs invisible |
| 2 | Usability | No serial log to disk | Overnight panics lost |
| 3 | Reliability | mrproper destroys debug symbols | Hours of rebuild + lost debugging capability |

A fourth round would likely find only cosmetic issues.  The plan has been
reviewed for what it needs (Round 1), how well it works (Round 2), and how it
fails (Round 3).  The feedback in Round 3 was already focused on edge cases and
operational details rather than missing capabilities — a signal that the design
is converging.

We also deliberately pushed back on scope creep.  Not every suggestion was
accepted.  KCOV was deferred because syzkaller is not on the roadmap.  bpftrace
was deferred because version compatibility with custom kernels is fragile.
xfstests dependencies are baked in, but the suite itself is built on first use
to avoid network dependencies in the golden image.  A dev environment that tries
to include everything is a dev environment that takes a week to build and breaks
in ways nobody can diagnose.

---

## The resulting plan

Six phases, 24 steps, two kernels, and a clone infrastructure:

1. **Networking** — libvirt NAT on virbr0, qemu-bridge-helper (no root)
2. **Base configuration** — strip GUI, install 30+ dev packages, serial console,
   debug sysctls, fstab with nofail
3. **Kernel build** — debug kernel (KASAN + LOCKDEP + fault injection + 40 debug
   configs) and clean kernel (FTRACE only) from the same 6.12.76 source
4. **Golden image** — preserve build trees, compact qcow2, snapshot
5. **Clone infrastructure** — CoW clones via backing files, unique MACs, port
   allocation, IP discovery
6. **Validation** — hello-world kernel module, GDB attach, scratch disk I/O,
   serial log capture, kdump verification

The full plan with all three rounds of feedback applied is in
`planning/debian-vm-setup.md`.  The review documents are in
`planning/debian-vm-setup-review.md`, `planning/debian-vm-setup-review-r2.md`,
and `planning/debian-vm-setup-review-r3.md`.

Kernel configs will be saved to `configs/` on the host and committed to the
repo — the authoritative source for future rebuilds.

---

## What this means for Stage 11

The golden image is the foundation.  Once validated, every kernel developer and
AI agent working on the AdvFS Linux VFS module gets a clone that boots in
seconds with:

- A debug kernel that catches UAF, OOB, deadlocks, and sleeping-under-spinlock
  on first occurrence
- Persistent serial logging that captures every panic even at 3 AM
- Scratch block devices for real I/O testing
- A GDB stub for live stepping through VFS paths
- ccache and kernel headers for fast iterative module rebuilds
- Full crash dump support for post-mortem analysis

The filesystem code has not changed.  But the environment it will run in went
from "a Debian box with SSH" to an instrumented kernel development platform.
Three rounds of review is what it took to get there.

*The plan is in `planning/debian-vm-setup.md`.  Review feedback tracking:
R1-R13 (round 1), R14-R24 (round 2), S1-S14 (round 3).  All review documents
preserved in `planning/`.*
