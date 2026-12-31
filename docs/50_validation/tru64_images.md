# Tru64 AdvFS Images — Validation Guide

**Audience:** Developers working on the AdvFS NetBSD port who need real Tru64
on-disk images to validate `advfsdb verify` output, cross-check struct layouts,
and confirm that our `mkfs_advfs` output is structurally equivalent.

**Scope:** Where to get Tru64 ISO images, which emulator runs on Debian, how to
create an AdvFS image inside the emulator, what to expect when you point our
tools at a real image, and a step-by-step validation checklist.

---

## Public test images

Test images made on Tru64 5.1B are public in
<https://github.com/aspann/advfs-fuse>, in format versions 3 and 4. No Tru64
installation is needed to use them. This project uses them for local tests only,
and nothing from them may be committed to this repository.

## What was tested

`fsck_advfs -S` copies the files of domains that Tru64 UNIX made, of the
on-disk versions 2, 3 and 4.  See
[Volumes of Tru64 UNIX](../20_tools/fsck_advfs.md#volumes-of-tru64-unix).  All
other tools and modes refuse such volumes.  Support is limited to what is
listed here.  No Tru64 system was available.

**Generated images** (`make tru64`).  26 domains, versions 2, 3 and 4, made by
`tests/tru64-image/mktru64.py` from the layout in the HP sources.  All files
that `-S` copies are compared with listings: names, types, contents, modes,
modification times, link counts, link targets and `user.*` attributes.  Owners
are not compared, nor are sticky bits and the set-id bits of files.  Device
nodes and sockets must be left out.  Images with changes that are only in the
log must give the files after recovery.  With their log damaged they must give
the files without recovery.
The single-volume images are also damaged at random and read again, with
`fsck_advfs` built with the address and undefined behaviour sanitizers.  These
images are not real Tru64 volumes.  See
[NOTES.md](../../tests/tru64-image/NOTES.md).

**Real volumes**, by hand, not part of the tests.  Six domains (8 images) that
Tru64 UNIX 5.1B made for the tests of
<https://github.com/aspann/advfs-fuse>: versions 3 and 4, with a single
volume, a fileset with a clone, and a domain of two volumes.  `-S` could read
all files without a reported problem.  Nothing of these volumes is in this
repository.

**Not tested on a real volume:** property lists, symbolic links, device nodes,
index files, striped files, logs that need recovery, and damage.  Striped
files are not in the generated images either, so the code for them is
untested.

## Collection of volumes

[`tests/vm/tru64-make-volumes.sh`](../../tests/vm/tru64-make-volumes.sh) makes
11 version 4 domains of one volume each, with `mkfs_advfs -T` and the kernel
module.  They are not volumes of Tru64 UNIX, and no Tru64 system has read them.
The script needs disks of 16 GB for all cases:

    ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh -s 16G <bzImage> \
        <advfs.ko> tests/vm/tru64-make-volumes.sh

The volumes are in the directory `volumes` of the results of the test.  To make
only some cases, run a copy of the script with their names in its name.  If
`<dir>` has `check.py` or HP's `fixfdmn`, the script runs them on each
unmounted volume.  `check.py` only runs on volumes of up to 2 GB.

| Case | Size | Contents |
|------|------|----------|
| tree | 512 MB | 2,500 files of many sizes in 150 directories, different owners |
| large-dir | 512 MB | One directory of 20,000 names, most of them hard links, without an index |
| many-files | 512 MB | 30,000 empty files |
| names | 128 MB | Names of 1 to 255 bytes, UTF-8, 300 directories deep |
| extents | 512 MB | Files with up to 9,000 extents |
| sparse | 256 MB | 80 files with holes, a file that is only a hole |
| special | 128 MB | Symbolic links of up to 1,023 bytes, device nodes, pipes, sockets, 3,000 hard links |
| owners | 128 MB | 1,500 files with different owners, far apart in the quota files |
| aged | 256 MB | 12,000 random steps: new files, writes, appends, truncates |
| full | 128 MB | New data gets no space, a few pages are left |
| big | 15 GB | 12 files with holes |

Each case gives two images:

- `made-NAME.img` is unmounted.  Its listing is `made-NAME.made.list`.
- `made-NAME-crashed.img` is the disk after a sync and before the unmount.  Many
  changes are only in the log.  Its listing, `made-NAME-crashed.made.list`, is
  right after a recovery.

The listings have the format of
[NOTES.md](../../tests/tru64-image/NOTES.md#output-files).  They hold what the
program has written, not what the module reads back.  So a mistake of the module
shows as a difference.  A few things are read from the mounted volume: the lines
of the quota files (with a new mount), the sizes of directories, and the mode of
a file after a change of its owner.

## An independent reader

[`tests/vm/tru64-fuse.sh`](../../tests/vm/tru64-fuse.sh) reads test images with
the FUSE driver of <https://github.com/aspann/advfs-fuse> at commit `328fb34`.
The driver shares no code with ours, and it is read-only by design.  The script
compares names, types, modes, owners, groups, sizes, link counts, modification
times, link targets, device numbers and checksums with the listings.  This is
not a test on a Tru64 system.

The driver needs [`tests/advfs-fuse.patch`](../../tests/advfs-fuse.patch) and
the FUSE development files (`libfuse3-dev` or `libfuse-dev`):

    git clone https://github.com/aspann/advfs-fuse
    cd advfs-fuse
    git checkout 328fb34
    git apply <AdvFS>/tests/advfs-fuse.patch
    make fuse
    cp advfs-fuse <dir>/
    cd <AdvFS>
    ADVFS_TEST_IMAGES=<dir> scripts/qemu-xfstests.sh <bzImage> <advfs.ko> \
        tests/vm/tru64-fuse.sh

What it cannot do:

- It does not read domains of version 2.
- It does not replay the log.  A volume after a crash is compared with its
  `norecovery` listing.  Without such a listing a `-crashed` volume is left out.
- Property lists are not compared.
- Files over 1 GB are not read, because the driver needs memory for the whole
  file.  Their other fields are compared.

### Mistakes found in the driver

The patch corrects these.  The references are in
`advfs-bsd/legacy-msfs/dist`.  They support our reading of the format.

| Mistake | HP source |
|---------|-----------|
| Owner and group are read 4 bytes too late: the owner is the group, and the group is the device number.  HP's structure has `uid`, `gid`, `rdev` after `mode`, the driver has `dev`, `uid`, `gid` | `struct fs_stat`, `msfs/fs_dir.h:70-77` |
| Nanoseconds are taken for microseconds | `osf/msfs_vnops.c:890-895` divides by 1000 |
| Device numbers are not reported | `osf/msfs_vnops.c:947`; 12 bits major, 20 bits minor: `bs/bs_domain.c:6552` |
| The tag of a name is read from the end of the entry.  It is directly behind the name and its NULs, so a name in an entry that is larger than needed gets a wrong tag and is not found | `GETTAGP`, `msfs/fs_dir.h:153-160` |
| The FUSE part does not look in the original fileset for the directories of a clone, so a clone looks empty (seen with real Tru64 5.1B volumes).  The library of the driver already has a function for it | A clone file with nothing copied uses the original: `bs/bs_stg.c:7092-7101`, `bs/bs_buffer2.c:1112-1121` |
| In a clone, a permanent hole (-2) is read from the original, and a page that was not copied (-1) as zeros.  It is the other way round.  The pages behind the end of the clone's map are also from the original | `msfs/bs_ods.h:285-289`, comment of `imm_get_xtnt_desc`, `bs/bs_inmem_map.c:363-375`, and `bs/bs_inmem_map.c:5421-5451` |
| Pages of version 2 in a domain that was raised to 3 are refused | `check_BMT_pg`, `bs/bs_bmt_util.c:5873-5877` accepts them |
| A file with more than 512 extent records gets zeros at its end, without a message.  This is a limit of the driver | HP follows the chain to its end: `bs/bs_extents.c:3062` |

---

## 1. Internet Archive Sources

All versions listed below are hosted on the Internet Archive
(<https://archive.org>) and are freely downloadable.  Legal status: HP
released the AdvFS source under GPLv2 in 2008.  The Tru64 OS binaries were
never released under an open license; check their license terms before
downloading or using them.  No warranty is implied.

### Tru64 UNIX 5.1B (V4 format — preferred for this project)

| Item | Value |
|------|-------|
| Identifier | `tru-64-unix-5.1-b` |
| Page | <https://archive.org/details/tru-64-unix-5.1-b> |
| Download | <https://archive.org/download/tru-64-unix-5.1-b/Tru64%20Unix%205.1B.zip> |
| Size | 4.69 GB (single ZIP containing ~14 files) |
| Format | ZIP archive; contents are ISOs |
| ODS version | V4 (`dmnVersion = 4`) |

The ZIP reportedly contains seven discs matching the WinWorld listing:
Disc 1 = Operating System (~313 MB), Disc 2 = Associated Products Vol 1
(~545 MB), Discs 3–7 = additional products, patch kit, firmware.
**Only Disc 1 is needed** to install and create AdvFS images.

### Compaq Tru64 UNIX 5.1A (V4 format — also usable)

| Item | Value |
|------|-------|
| Identifier | `compaq-tru64-unix-5.1a` |
| Page | <https://archive.org/details/compaq-tru64-unix-5.1a> |
| Size | ~4.3 GB total, nine individual ISOs |

Individual ISOs download directly — no ZIP extraction needed:

```
https://archive.org/download/compaq-tru64-unix-5.1a/
  compaq-tru64-unix-5.1a-operating-system-volume-1.iso   (599 MB)
  compaq-tru64-unix-5.1a-associated-products-vol-1.iso   (610 MB)
  compaq-tru64-unix-5.1a-associated-products-vol-2.iso   (499 MB)
  compaq-tru64-unix-5.1a-docs.iso                        (303 MB)
  ... (plus firmware, OSS, portability tools)
```

Only the `operating-system-volume-1.iso` is needed for installation.

### Compaq Tru64 UNIX 5.1 (V4 format)

| Item | Value |
|------|-------|
| Identifier | `compaqtru64unix51` |
| Page | <https://archive.org/details/compaqtru64unix51> |
| Size | ~2.8 GB, six individual ISOs |

Six discs available individually under
`https://archive.org/download/compaqtru64unix51/`.
Disc 1 is "Operating System Volume 1" (AG-RHB5C-BE, 629 MB).

### Digital UNIX 4.0A (V3 format — for V3 struct testing)

| Item | Value |
|------|-------|
| Identifier | `digitalunix40a` |
| Page | <https://archive.org/details/digitalunix40a> |
| ODS version | V3 (`dmnVersion = 3`) |
| Size | ~2.5 GB, five individual ISOs |

Use this version specifically to test V3 format handling (no RBMT,
`BFM_BMT_V3` in mcell 0 instead of `BFM_RBMT`).  The mcell layout
differs from V4; see §4 for details.

### Tru64 UNIX 4.0F (V3 format, single-disc option)

| Item | Value |
|------|-------|
| Identifier | `tru-64-unix-4.0-f` |
| Page | <https://archive.org/details/tru-64-unix-4.0-f> |
| Download | <https://archive.org/download/tru-64-unix-4.0-f/Tru64%20UNIX%204.0F.iso> |
| Size | 626 MB (single ISO) |
| ODS version | V3 (`dmnVersion = 3`) |

A single ISO for quick V3 tests.  Format version 4 came with Tru64 5, so 4.0F
writes version 3.  For a V4 image, the smallest download listed here is the
5.1A operating system disc (599 MB).

### Quick-download commands

```bash
# Recommended: 5.1B, all discs in one ZIP (4.69 GB)
# (Inside the zip; extract after download)
wget 'https://archive.org/download/tru-64-unix-5.1-b/Tru64%20Unix%205.1B.zip'

# Or: 5.1A OS disc, no extraction needed
wget 'https://archive.org/download/compaq-tru64-unix-5.1a/\
compaq-tru64-unix-5.1a-operating-system-volume-1.iso'

# Or: 4.0F, single file (gives a V3 image)
wget 'https://archive.org/download/tru-64-unix-4.0-f/Tru64%20UNIX%204.0F.iso'
```

---

## 2. Emulators — Which One to Use on Debian

Tru64 UNIX requires an Alpha CPU.  No Alpha emulator is bundled with Debian.
The landscape as of early 2026:

| Emulator | Cost | Debian native | Tru64 boots? | Tru64 installs? |
|----------|------|---------------|--------------|-----------------|
| SIMH (Alpha module) | Free | No (not in `apt`) | No | No |
| AXPbox | Free | Yes (build or binary) | Installer only | No |
| FreeAXP | Free | No (Windows only) | Yes | Yes |
| **AlphaVM-Basic** | ~$500 USD/yr | **Yes (Debian 9/10)** | **Yes** | **Yes** |
| AlphaVM-Pro | Quote | Yes | Yes | Yes |
| Charon-AXP (Stromasys) | Quote (enterprise) | RPM-based | Yes | Yes |
| vtAlpha (AVTware) | Quote (enterprise) | Via KVM | Yes | Yes |

### AXPbox — Free, builds on Debian, limited

AXPbox (<https://github.com/lenticularis39/axpbox>) is a fork of the
discontinued ES40 emulator.  It installs on Debian:

```bash
sudo apt install libpcap-dev build-essential cmake libpoco-dev \
                 libx11-dev libsdl2-dev git
git clone https://github.com/lenticularis39/axpbox
cd axpbox && mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
sudo make install
```

**Limitation:** As of early 2026 AXPbox boots the Tru64 installer environment
but cannot complete a full Tru64 installation.  OpenVMS 8.4 installs
successfully.  For AdvFS research, the boot environment may be enough to
examine a pre-existing disk image; see §3.

### AlphaVM-Basic — Paid, works on Debian, recommended

AlphaVM-Basic (<https://emuvm.com/products/alphavm-basic/>) runs natively on
Debian 9 and 10 (64-bit).  Supports Tru64 from 4.0e through 5.1B.
One-time fee ~€400/~$500 USD for the first year; ~€200/~$250/yr renewal.
A 30-day evaluation requires remote access to your host (EmuVM sets it up).

This is the only self-contained path to a **fully installed Tru64 on Debian**
without dual-booting Windows.

### FreeAXP — Free, Windows only, usable via Windows VM

FreeAXP (<https://www.migrationspecialties.com/index.php/products/freeaxp>)
fully supports Tru64 but runs only on Windows 64-bit.  If your Debian host
runs KVM you can run Windows inside a VM and FreeAXP inside that Windows
instance.  This works but adds complexity.  A confirmed Tru64 5.0 installation
on FreeAXP is documented at
<https://boxes-of-tat.blogspot.com/2021/06/hp-tru64-on-freeaxp-system-information.html>.

### Setting up a virtual Alpha machine (AlphaVM-Basic example)

After installing AlphaVM-Basic:

```ini
# example alphavm.cfg — AlphaServer DS10 profile
[machine]
type = DS10
memory = 256

[disk]
unit = 0
file = /path/to/system.img
size = 8192   # MiB

[cdrom]
unit = 0
file = /path/to/tru64-51b-disc1.iso

[serial]
unit = 0
type = telnet
port = 2300
```

Boot via SRM console (`boot dka400` for CD-ROM) and follow the Tru64
installation guide.  After installation, the system disk `system.img`
is a raw Alpha disk image containing an AdvFS root domain.

---

## 3. Creating AdvFS Images Inside the Emulator

Once Tru64 is running, AdvFS domains are created with two commands:
`mkfdmn` (make file domain) and `mkfset` (make fileset).

### Key commands

```sh
# Create a domain on an entire disk partition
mkfdmn /dev/rdisk/dsk1c my_domain

# Options:
#   -p N   pre-allocate N pages for the BMT (default: 0; useful for >50k files)
#   -x N   BMT extent growth increment in pages (default: 128)
#   -r     create a root domain (partition 'a' or 'c' only)

# Create a fileset within the domain
mkfset my_domain my_fileset

# Mount it
mkdir /mnt/test
mount -t advfs my_domain#my_fileset /mnt/test

# Create some files to populate the tag directory
cp /etc/passwd /mnt/test/
mkdir /mnt/test/subdir

# Cleanly unmount (sets vdState = DISMOUNTED in BSR_VD_ATTR)
umount /mnt/test

# Show domain layout
showfdmn my_domain

# Show volume attributes (block counts, stgCluster, etc.)
showfdmn -k my_domain
```

### Disk device names by Tru64 version

- Tru64 5.x: `/dev/disk/dsk0c` (block), `/dev/rdisk/dsk0c` (raw character)
- Digital UNIX 4.x: `/dev/rz0c` (raw), `/dev/disk/rz0c` may also work

The `c` partition refers to the entire disk.

### Exporting the raw image

From inside the emulator, copy the raw disk image to a host-shared path:

```sh
# Export via shared folder (NFS, 9p, or virtio-fs depending on emulator)
dd if=/dev/rdisk/dsk1c of=/mnt/shared/test_advfs.img bs=64k
sync
```

From the host:

```sh
# Verify it's not all-zeros (MSFS_MAGIC at expected byte offset)
python3 -c "
import struct, sys
d = open('test_advfs.img','rb').read()
# Real Tru64: fake SB at block 16 * 512 = 8192 bytes from start
off = 16 * 512 + 1372
magic = struct.unpack_from('<I', d, off)[0]
print(f'byte {off}: 0x{magic:08X}', '(MATCH)' if magic == 0x11081953 else '(NO MATCH)')
"
```

Note the byte offset formula for a **real Tru64 image**: the OG
`MSFS_FAKE_SB_BLK = 16` and `MSFS_RESERVED_BLKS = 32` constants are in
512-byte (`DEV_BSIZE`) units.  Our port's `read_blk()` multiplies by
`ADVFS_PGSZ = 8192` instead, so our tools use a different physical placement.
See §4 for the full comparison.

---

## 4. What `advfsdb verify` Should Show on a Real Image vs Our mkfs Image

### Key structural difference: block unit convention

The original AdvFS (Tru64) uses `DEV_BSIZE = 512` bytes as the block unit for
physical disk addresses.  Our port changes the block unit to `ADVFS_PGSZ =
8192` bytes in `read_blk()`, which shifts every structure to a different byte
offset on disk.

```
Structure          Real Tru64 (512-byte blks)   Our port (8192-byte blks)
---------          --------------------------    -------------------------
Fake superblock    byte  16 * 512  =   8 192     byte  16 * 8192 = 131 072
MSFS_MAGIC at +1372 byte 8192 + 1372 = 9 564     byte 131072 + 1372 = 132 444
RBMT page 0        byte  32 * 512  =  16 384     byte  32 * 8192 = 262 144
BMT first page     byte  48 * 512  =  24 576     byte  48 * 8192 = 393 216
Tag directory      byte  96 * 512  =  49 152     byte 400 * 8192 = 3 276 800
```

**Consequence:** our layout cannot be used to read a real Tru64 image.
`advfsdb` refuses such a volume, and `fsck_advfs -S` can copy its files out.
To examine the structures you must either:

1. Use the Python one-liner in §3 to manually locate structures, or
2. Add a `--512` flag to `advfsdb` that uses 512-byte block units.

### On-disk structure comparison

The in-memory struct layout (field order, field sizes, endianness) is the
same between a real Tru64 image and our mkfs image.  Only the physical
placement differs.

| Field | Real Tru64 5.x (V4) | Our `mkfs_advfs` |
|-------|---------------------|-----------------|
| `MSFS_MAGIC` | `0x11081953` | `0x11081953` |
| `dmnVersion` | `4` | `4` |
| `domain_root.magic` | `0x00000000` (legacy — not written by Tru64) | `0x11081953` (our extension) |
| `BSR_VD_ATTR.state` | `DISMOUNTED (2)` after clean unmount | `MOUNTED (1)` as written by mkfs |
| `BSR_VD_ATTR.stgCluster` | typically `128` (64 KB clusters) | `16` (8 KB = 1 page per cluster) |
| `BSR_DMN_ATTR.bfDomainId` | real `{tv_sec, tv_usec}` from creation time | synthetic value from mkfs |
| `domain_root` at fakesb+0 | all-zeros (`ADVFS_E_LEGACY_IMAGE`) | valid with CRC32C |
| Tag directory | populated with real files | fileset and root directory only |
| `BSR_VD_ATTR.vdBlkCnt` | disk-size dependent | image-size / `ADVFS_PGSZ` |

### `advfsdb verify` on a real V4 image

`advfsdb` refuses a Tru64 volume, so `verify` does not run on it.  On other
volumes `verify` prints a `[OK]` line for the journal and the
tag directory, an `[ERR]` or `[LEAK]` line for each problem, a summary, and
`verify: OK` or `verify: FAILED`.  See
[advfsdb.md](../20_tools/advfsdb.md).

Expected differences from a volume made by `mkfs_advfs`:
- no domain root at byte 0 of the fake superblock
- `state=DISMOUNTED` (not `MOUNTED`)
- `stgCluster=128` (not `16`), which affects how the storage bitmap is read

### V3 image differences (Digital UNIX 4.x)

On a V3 image the RBMT does not exist.  The page at `MSFS_RESERVED_BLKS`
is a regular BMT page, not an RBMT page.  Cell assignments differ:

| Cell | V3 (`bfdBfMetaT_v3`) | V4 (`bfdBfMetaT`) |
|------|----------------------|-------------------|
| 0 | `BFM_BMT_V3` — BMT | `BFM_RBMT` — RBMT self-map |
| 1 | `BFM_SBM_V3` — SBM | `BFM_SBM` — SBM |
| 2 | `BFM_BFSDIR_V3` — tag dir | `BFM_BFSDIR` — tag dir |
| 3 | `BFM_FTXLOG_V3` — FTX log | `BFM_FTXLOG` — FTX log |
| 4 | `BFM_BMT_EXT_V3` — BMT extension | `BFM_BMT` — BMT |
| 5 | `BFM_MISC_V3` — fake-sb owner | `BFM_MISC` — fake-sb owner |
| 6 | (not present in V3) | domain/volume attrs |

`advfsdb verify` on a V3 image will find `megaVersion=3` and succeed if V3
support is fully implemented in `ods_validate.h`; currently `FIRST_VALID_FS_VERSION = 3`
so validation accepts version 3.  However `BSR_VD_ATTR` and `BSR_DMN_ATTR`
live in cell 4 (V3 `BFM_BMT_EXT_V3`), not cell 6, so `scan_rbmt` needs to
scan the full range.

---

## 5. Step-by-Step Validation Checklist

Use this checklist when you have a real Tru64 disk image (raw `dd` copy)
to compare against our `mkfs_advfs` output.

### Step 1 — Confirm the image is AdvFS

```bash
IMAGE=/path/to/tru64_disk.img

python3 -c "
import struct
d = open('$IMAGE','rb').read()
# Real Tru64: MSFS_FAKE_SB_BLK=16 in 512-byte units
off = 16 * 512 + 1372
magic = struct.unpack_from('<I', d, off)[0]
print(f'MSFS_MAGIC at byte {off}: 0x{magic:08X}',
      'OK' if magic == 0x11081953 else 'NOT FOUND')
"
```

Expected output: `MSFS_MAGIC at byte 9564: 0x11081953 OK`

### Step 2 — Identify the ODS version

```bash
python3 -c "
import struct
d = open('$IMAGE','rb').read()
# BSR_DMN_ATTR.bfDomainId is in RBMT cell 6; but simplest approach:
# domain_root.ods_version is at fakesb+0+4 (magic at 0, version at 4)
# for a Tru64 image with our domain_root extension this would be:
# fakesb_off = 16*512 = 8192 bytes (real Tru64 512-byte block units)
# But real Tru64 has all-zeros at fakesb+0, so look at RBMT instead.
rbmt_off = 32 * 512  # MSFS_RESERVED_BLKS * DEV_BSIZE
# megaVersion is at offset 0 of the BMT page header
ver = struct.unpack_from('<I', d, rbmt_off)[0]
print(f'RBMT megaVersion at byte {rbmt_off}: {ver}',
      '(V4)' if ver == 4 else '(V3)' if ver == 3 else '(unknown)')
"
```

### Step 3 — Read BSR_VD_ATTR fields manually

BSR_VD_ATTR is in RBMT cell 6 for V4.  Cell 6 starts at:
`byte_off = 32*512 + 16 + 6*292 = 16384 + 16 + 1752 = 18152`

```bash
python3 - <<'EOF'
import struct

IMAGE = '/path/to/tru64_disk.img'
d = open(IMAGE,'rb').read()

DEV_BSIZE   = 512
RBMT_OFF    = 32 * DEV_BSIZE      # byte 16384
MCELL_HDR   = 16                   # bytes (nextMCId, tag, bfSetTag)
MCELL_SZ    = 292
REC_HDR_SZ  = 4
BSR_VD_ATTR = 3

VD_STATES = {0:'VIRGIN',1:'MOUNTED',2:'DISMOUNTED',3:'DMNT_INPROG',4:'ZOMBIE'}

for cell in range(7):
    cell_off = RBMT_OFF + MCELL_HDR + cell * MCELL_SZ
    p = cell_off + MCELL_HDR  # skip to bsMR0
    while p < cell_off + MCELL_HDR + 268:
        rec_type, bCnt = struct.unpack_from('<BxH', d, p)
        if rec_type == 0:   break
        if bCnt < 4:        break
        if rec_type == BSR_VD_ATTR:
            body = p + REC_HDR_SZ
            vdIndex, state, vdBlkCnt, stgCluster = struct.unpack_from('<IIII', d, body)
            print(f'BSR_VD_ATTR (cell {cell}):')
            print(f'  vdIndex={vdIndex}')
            print(f'  state={state} ({VD_STATES.get(state,"?")})')
            print(f'  vdBlkCnt={vdBlkCnt}')
            print(f'  stgCluster={stgCluster}')
        p += (bCnt + 3) & ~3
EOF
```

Expected for a cleanly unmounted Tru64 5.x volume:
```
BSR_VD_ATTR (cell 6):
  vdIndex=1
  state=2 (DISMOUNTED)
  vdBlkCnt=<disk_sectors>
  stgCluster=128
```

### Step 4 — Run `advfsdb` with block-unit adjustment

Until `advfsdb` supports a `--512` mode, use an offset-adjusted copy:

```bash
# Create a version of the image padded to align real structures
# to our 8192-byte block boundaries
python3 - <<'EOF'
import sys, shutil

src = '/path/to/tru64_disk.img'
dst = '/tmp/tru64_aligned.img'

SRC_BLKSZ = 512
DST_BLKSZ = 8192
RATIO = DST_BLKSZ // SRC_BLKSZ   # 16

with open(src,'rb') as f_in, open(dst,'wb') as f_out:
    while True:
        blk = f_in.read(SRC_BLKSZ)
        if not blk:
            break
        # pad each 512-byte block to 8192 bytes
        f_out.write(blk + b'\x00' * (DST_BLKSZ - SRC_BLKSZ))

print(f'Written {dst}')
print('Run: ./tools/advfsdb/advfsdb', dst, 'verify')
EOF

./tools/advfsdb/advfsdb /tmp/tru64_aligned.img verify
./tools/advfsdb/advfsdb /tmp/tru64_aligned.img domain
./tools/advfsdb/advfsdb /tmp/tru64_aligned.img block 32 as bmt
```

Note: this padding trick works for inspection-only because it preserves the
relative structure of each page while shifting their byte offsets to match
what our tools expect.  Extent references (vdBlk fields within the RBMT)
will still point to the unaligned locations and will not resolve correctly
in `block` commands — those require the full `--512` mode.

### Step 5 — Run `fsck_advfs` and compare

```bash
./tools/fsck/fsck_advfs /tmp/tru64_aligned.img 2>&1 | tee /tmp/fsck_real.txt

# Compare against our mkfs image
./tools/fsck/fsck_advfs /tmp/test.img 2>&1 | tee /tmp/fsck_mkfs.txt

diff /tmp/fsck_mkfs.txt /tmp/fsck_real.txt
```

`fsck_advfs` exits 0 for a clean volume, 4 if errors are left and 8 if it
cannot work on the file (see [fsck_advfs.md](../20_tools/fsck_advfs.md)).
These commands are for the padded copy of step 4, and what they report for it
is not known.  On the image itself `fsck_advfs` only takes `-S`.

### Step 6 — Record reference values

After a successful run against a real image, record the following in
`tests/images/README.md` for regression testing:

```
Image:           tru64_5.1b_clean.img
Source:          mkfdmn + mkfset on Tru64 5.1B in AlphaVM-Basic
dmnVersion:      4
stgCluster:      128
vdBlkCnt:        N
numAllocTMaps:   M
Expected fsck:   CLEAN (exit 0)
MSFS_MAGIC byte: 9564  (real Tru64 512-byte block convention)
```

Then add a test case to `tests/unit/test_corrupt.c` that loads this image
and verifies `advfs_bmt_page_validate` and `advfs_tdir_pg_hdr_validate`
return `ADVFS_E_OK`.

---

## Appendix A — Alternative: Pre-existing AdvFS Disk Images

If you cannot run a Tru64 emulator, look for pre-made AdvFS disk images in
the following places:

1. The `advfs-netbsd` project issues and pull requests on GitHub
   (<https://github.com/advfs-netbsd/src/issues>) — contributors have
   occasionally attached sample images for debugging.

2. The AdvFS SourceForge project (<https://advfs.sourceforge.net/>) — the
   original HP open-source release; no disk images are bundled but the
   developer mailing list may have participants with reference images.

3. Tru64/Digital UNIX users communities (comp.unix.tru64 on Usenet, now
   mostly archived at Google Groups).

4. The `tests/images/` directory in this repo will accumulate reference
   images as the project matures.

---

## Appendix B — Minimal Tru64 Install for AdvFS Testing Only

A minimal Tru64 5.1B installation sufficient to run `mkfdmn` and `mkfset`
requires only Disc 1 (Operating System Volume 1).  When the installer asks
for subsets, select:

- `BASE` — base operating system (required)
- `ADVFS` — AdvFS tools including `mkfdmn`, `mkfset`, `showfdmn`, `advfsstat`
- Skip `DECwindows`, `DECnet`, `NFS`, database subsets

A minimal install fits in approximately 500 MB of disk space.  Using a 2 GB
virtual disk leaves ample room for AdvFS test domains.

After boot, to create a second disk for AdvFS testing without touching the
root disk:

```sh
# Verify the second disk is visible
/sbin/hwmgr -show scsi
# e.g. dsk1 appears

# Initialize as AdvFS domain on entire disk
mkfdmn /dev/rdisk/dsk1c testdomain

# Create fileset and mount
mkfset testdomain testfs
mkdir /mnt/testfs
mount -t advfs testdomain#testfs /mnt/testfs

# Populate
for i in $(seq 1 100); do echo "file $i" > /mnt/testfs/file$i.txt; done
mkdir /mnt/testfs/subdir
cp /etc/passwd /mnt/testfs/subdir/

# Clean unmount
umount /mnt/testfs

# Export raw image (second disk only, not root)
dd if=/dev/rdisk/dsk1c of=/mnt/shared/testdomain.img bs=64k
```

The resulting `testdomain.img` is a raw Alpha disk image with a single AdvFS
V4 domain containing ~100 small files and one subdirectory.  It is the
primary reference image for validating our port.
