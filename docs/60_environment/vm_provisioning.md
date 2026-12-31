# VM Provisioning Runbook — AdvFS Kernel Development

Reproduces the AdvFS kernel development environment from scratch on a Linux
host with KVM.  Every command is copy-pasteable and has been verified against
the reference environment.

**Time to complete:** ~2 hours (dominated by kernel build, ~20–40 min)

---

## §1 Host Setup

Install libvirt, QEMU, and helper tools.  All subsequent work runs as your
normal user except where `sudo` is explicit.

```bash
sudo apt install -y \
  qemu-kvm libvirt-daemon-system virt-install virtinst \
  bridge-utils cpu-checker

# Add yourself to the required groups (log out and back in after this)
sudo usermod -aG libvirt,kvm $USER

# Verify KVM is available
kvm-ok
# Expected: INFO: /dev/kvm exists  /  KVM acceleration can be used

# Verify libvirt is running
virsh list --all
# Expected: empty list (no VMs yet) without error
```

**Host requirements:**

| Resource | Minimum | Recommended |
|----------|---------|-------------|
| CPU cores | 2 | 4+ |
| Host RAM | 6 GB | 8+ GB |
| Free disk | 55 GB | 70+ GB |
| KVM | required | — |

If `kvm-ok` reports that KVM is unavailable, check that VT-x/AMD-V is
enabled in the host BIOS.  The VM will boot without KVM but kernel builds
will take 3–4× longer and KGDB timing becomes unreliable.

---

## §2 Create the VM

The VM uses two disks: a 40 GB root disk and a 10 GB scratch disk for AdvFS
test images.  The scratch disk is kept separate so it can be snapshotted and
replaced independently.

```bash
virt-install \
  --name advfs-dev \
  --ram 4096 \
  --vcpus 4 \
  --os-variant debian12 \
  --disk path=/var/lib/libvirt/images/advfs-dev.qcow2,size=40,format=qcow2 \
  --disk path=/var/lib/libvirt/images/advfs-scratch.qcow2,size=10,format=qcow2 \
  --network network=default,model=virtio \
  --channel unix,target_type=virtio,name=org.qemu.guest_agent.0 \
  --console pty,target_type=serial \
  --location 'https://deb.debian.org/debian/dists/bookworm/main/installer-amd64/' \
  --extra-args 'console=ttyS0,115200n8 --- console=ttyS0,115200n8' \
  --nographics
```

### Debian installer answers

The installer runs in the serial console.  Use these answers:

| Prompt | Answer |
|--------|--------|
| Hostname | `advfs-dev` |
| Domain | *(leave blank)* |
| Root password | set a password, or leave blank to disable root login |
| Full name / username | your choice; suggest `advfs` |
| Partitioning | Guided — use entire disk; single partition is fine |
| Package manager mirror | nearest mirror for your region |
| Participate in popularity contest | No |
| Software selection | **SSH server** ✓, **standard system utilities** ✓; deselect desktop |
| Install GRUB to MBR | Yes, `/dev/vda` |

After reboot the VM will be accessible via serial console.  Find its IP:

```bash
virsh domifaddr advfs-dev
# or
virsh net-dhcp-leases default
```

Add an SSH alias for convenience:

```bash
# ~/.ssh/config
Host advfs-dev
    HostName <VM-IP>
    User advfs
    IdentityFile ~/.ssh/id_ed25519
```

---

## §3 Inside the VM — Build Dependencies

```bash
sudo apt update && sudo apt install -y \
  build-essential gcc make bc flex bison \
  libelf-dev libssl-dev libncurses-dev \
  git wget curl \
  qemu-guest-agent \
  gdb crash
```

Verify GDB is at least 12.x (required for kernel GDB scripts):

```bash
gdb --version
# GNU gdb (Debian ...) 12.x or later
```

---

## §4 Download and Build Linux 6.18

The kernel is built inside the VM.  The build uses `localmodconfig` as a
base (only modules currently loaded in the VM) and then enables the AdvFS
development flags on top.

The module is developed and tested on Linux 6.18 and on mainline.  Linux 6.12
is not supported: the module does not build on it.

```bash
cd /usr/src
sudo wget https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.tar.xz
sudo tar xf linux-6.18.tar.xz
sudo chown -R $(whoami) linux-6.18
cd linux-6.18
```

### Configure

```bash
# Start from the running kernel's module set
make localmodconfig

# Enable mandatory AdvFS development flags
./scripts/config --enable CONFIG_KASAN
./scripts/config --enable CONFIG_KASAN_INLINE
./scripts/config --enable CONFIG_UBSAN
./scripts/config --enable CONFIG_DEBUG_INFO
./scripts/config --set-val CONFIG_DEBUG_INFO_DWARF5 y
./scripts/config --enable CONFIG_GDB_SCRIPTS
./scripts/config --enable CONFIG_KGDB
./scripts/config --enable CONFIG_KGDB_SERIAL_CONSOLE
./scripts/config --enable CONFIG_DYNAMIC_DEBUG
./scripts/config --enable CONFIG_KALLSYMS
./scripts/config --enable CONFIG_KALLSYMS_ALL
./scripts/config --enable CONFIG_MODULES
./scripts/config --enable CONFIG_MODULE_UNLOAD
./scripts/config --enable CONFIG_BLOCK
./scripts/config --enable CONFIG_BLK_DEV_LOOP
./scripts/config --enable CONFIG_BUFFER_HEAD
./scripts/config --enable CONFIG_FS_IOMAP

# Resolve any new dependencies introduced by the above
make olddefconfig
```

### Build

```bash
make -j$(nproc) 2>&1 | tee /tmp/kernel-build.log

# Check for errors before installing
grep -c "^scripts/\|^  LD\|error:" /tmp/kernel-build.log | head -5
```

**Expected build time:** 20–40 minutes with 4 vCPUs.  KASAN adds ~2× kernel
memory overhead at runtime.  If the VM OOMs during boot after enabling KASAN,
see §9.

### Install

```bash
sudo make modules_install
sudo make install
sudo update-grub

# Verify the new entry appears in grub
grep -A2 "menuentry.*6\.18" /boot/grub/grub.cfg | head -6
```

Reboot into the new kernel:

```bash
sudo reboot
# After reconnecting:
uname -r
# Expected: 6.18.x
```

---

## §5 Configure KGDB

KGDB connects a GDB session on the host to the kernel running in the VM via
a second serial port (`ttyS1`).

### VM side — GRUB configuration

```bash
sudo nano /etc/default/grub
```

Change `GRUB_CMDLINE_LINUX` to:

```
GRUB_CMDLINE_LINUX="kgdboc=ttyS1,115200 kgdbwait"
```

`kgdbwait` halts the kernel at boot until GDB connects.  Remove it after
initial verification — it is too disruptive for day-to-day builds.

```bash
sudo update-grub
```

### Host side — expose the serial port and connect GDB

The VM's `ttyS1` maps to a QEMU chardev.  Expose it as a PTY:

```bash
# Find the chardev path (run on host)
virsh dumpxml advfs-dev | grep -A3 "serial type"

# Bridge QEMU socket to a PTY (adjust path to match dumpxml output)
socat /tmp/advfs-kgdb PTY,link=/tmp/advfs-gdb-pty,raw,echo=0 &

# Connect GDB — run from the kernel source directory
gdb /usr/src/linux-6.18/vmlinux
(gdb) target remote /tmp/advfs-gdb-pty
(gdb) continue
```

To trigger a breakpoint manually from inside the VM:

```bash
# Inside VM — force entry into KGDB
echo g > /proc/sysrq-trigger
```

---

## §6 Clone the Repo and Verify

```bash
git clone <repo-url> ~/fs_research
cd ~/fs_research
make qa
```

Expected output:

```
Overall: PASS (11/11)
```

All 11 checks must pass before any module development begins.  A failing
`make qa` inside the VM means the build environment is not clean — do not
proceed to module loading until it is green.

---

## §7 Create the Base Snapshot

Snapshot the VM immediately after the kernel build and `make qa` pass.
Restoring this snapshot takes ~10 seconds.  A bad kernel module can corrupt
kernel data structures in ways that take hours to debug without it.

**Rule: snapshot before every experimental module load.**

```bash
# From host
virsh snapshot-create-as advfs-dev \
  --name base-6.18-clean \
  --description "Debian 12 + Linux 6.18 + build deps, no advfs.ko loaded" \
  --atomic

# Verify the snapshot was created
virsh snapshot-list advfs-dev
```

Expected output:

```
 Name              Creation Time               State
------------------------------------------------------
 base-6.18-clean   2024-xx-xx xx:xx:xx +0000   shutoff
```

### Restoring

```bash
# Restore to clean state (works from any state including mid-panic)
virsh snapshot-revert advfs-dev base-6.18-clean
virsh start advfs-dev
```

Take additional named snapshots at stable milestones:

```bash
# Example: after first successful advfs.ko load
virsh snapshot-create-as advfs-dev \
  --name advfs-ko-first-load \
  --description "advfs.ko mounts read-only, dmesg clean" \
  --atomic
```

---

## §8 Scratch Disk Setup

The second disk (`/dev/vdb`, 10 GB) holds AdvFS test images.  It is kept
separate from the root disk so test image corruption never affects the OS.

```bash
# Inside VM — format and mount
sudo mkfs.ext4 /dev/vdb
sudo mkdir -p /mnt/advfs-images

# Add to fstab for automatic mount on boot
echo '/dev/vdb /mnt/advfs-images ext4 defaults 0 2' | sudo tee -a /etc/fstab
sudo mount -a

# Verify
df -h /mnt/advfs-images
# Expected: ~9.8G available
```

### Create and verify a test AdvFS image

```bash
cd ~/fs_research

# Create a 64 MiB test image
./tools/mkfs/mkfs_advfs -s 64m /mnt/advfs-images/test.img

# Verify the image is structurally sound
./tools/advfsdb/advfsdb /mnt/advfs-images/test.img verify
# Must exit 0 — this is the image used for mount testing with advfs.ko
```

---

## §9 Troubleshooting

### KASAN out-of-memory at boot

KASAN shadows all addressable memory.  With 4 GB RAM allocated the shadow
region is ~512 MB.  If the VM OOMs immediately after boot:

```bash
# Option 1: disable KASAN_INLINE (reduces shadow performance, not coverage)
./scripts/config --disable CONFIG_KASAN_INLINE
make olddefconfig && make -j$(nproc) && sudo make install && sudo update-grub

# Option 2: increase VM RAM to 6 GB (from host)
virsh setmaxmem advfs-dev 6291456 --config
virsh setmem advfs-dev 6291456 --config
virsh reboot advfs-dev
```

### Module load causes kernel panic

1. Do not try to fix in place.
2. Restore from snapshot immediately:
   ```bash
   virsh snapshot-revert advfs-dev base-6.18-clean
   virsh start advfs-dev
   ```
3. Add `pr_debug()` tracing to the module init path and rebuild.
4. Use `dynamic_debug` to enable selective output:
   ```bash
   echo 'module advfs +p' > /sys/kernel/debug/dynamic_debug/control
   ```

### Kernel build fails on `DEBUG_INFO_DWARF5`

DWARF5 requires binutils ≥ 2.35 and GCC ≥ 11.  Check:

```bash
ld --version | head -1
gcc --version | head -1
```

If either is too old, fall back to DWARF4:

```bash
./scripts/config --disable CONFIG_DEBUG_INFO_DWARF5
./scripts/config --set-val CONFIG_DEBUG_INFO_DWARF4 y
make olddefconfig
```

### virtio-serial device not found in VM

Check the QEMU version supports virtio-serial (requires QEMU ≥ 2.0):

```bash
# On host
qemu-system-x86_64 --version

# Verify the channel is present in the VM definition
virsh dumpxml advfs-dev | grep -A4 "channel type"
```

If the channel is missing, add it:

```bash
virsh edit advfs-dev
# Add inside <devices>:
# <channel type='unix'>
#   <target type='virtio' name='org.qemu.guest_agent.0'/>
# </channel>
```

### SSH refuses connection after reboot

The VM may have gotten a new DHCP lease.  Re-check the IP:

```bash
virsh net-dhcp-leases default
```

Assign a static IP by editing `/etc/network/interfaces` inside the VM, or
configure a DHCP reservation by MAC in libvirt:

```bash
virsh net-update default add ip-dhcp-host \
  "<host mac='$(virsh dumpxml advfs-dev | grep 'mac address' | awk -F"'" '{print $2}')' \
   ip='192.168.122.10'/>" \
  --live --config
```

---

## §10 Quick Reference

```bash
# ── Daily workflow ────────────────────────────────────────────────────────
virsh start advfs-dev
ssh advfs-dev
cd ~/fs_research

# ── Build and load the advfs module ──────────────────────────────────────
make -C sys/advfs
sudo insmod sys/advfs/advfs.ko
dmesg | tail -20

# ── Mount a test image ────────────────────────────────────────────────────
sudo losetup /dev/loop0 /mnt/advfs-images/test.img
sudo mount -t advfs /dev/loop0 /mnt/test
ls /mnt/test

# ── Unmount and unload ────────────────────────────────────────────────────
sudo umount /mnt/test
sudo losetup -d /dev/loop0
sudo rmmod advfs

# ── Restore clean state after panic ──────────────────────────────────────
virsh snapshot-revert advfs-dev base-6.18-clean
virsh start advfs-dev

# ── Run full test suite ───────────────────────────────────────────────────
cd ~/fs_research && make qa
# Expected: Overall: PASS (11/11)

# ── Take a named checkpoint ───────────────────────────────────────────────
virsh snapshot-create-as advfs-dev --name <name> --description "<note>" --atomic
virsh snapshot-list advfs-dev
```
