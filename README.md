# AdvFS

**The Advanced File System from DEC's Tru64 UNIX, revived for Linux and NetBSD.**

AdvFS was built around ideas that still feel modern: a *domain* is a storage
pool that spans several volumes, *filesets* are mounted from it, and every
metadata update goes through a transaction log. This repository holds a Linux
kernel module, the start of a NetBSD port, and the userspace tools both share:
`mkfs`, `fsck`, a log replay tool and `advfsdb`, an on-disk debugger. All of
them build on a single, validated description of the on-disk format.

> **Status: experimental research code.** Do not use it for data you care about.

## History

- **Early 1990s.** Digital Equipment Corporation designs AdvFS for OSF/1, later
  Digital UNIX and Tru64 UNIX.
- **2008.** HP releases the AdvFS source code under the GPLv2.
- **2019.** Kamil Rytarowski and Maciej Grochowski start porting that code to
  NetBSD ([advfs-netbsd/src](https://github.com/advfs-netbsd/src), branch
  `advfs-2`): 255 commits that strip out Tru64 cluster (CFS) dependencies and
  NUMA extensions so the code compiles in the NetBSD tree. Two people, evenings
  and weekends, a 40-year-old on-disk format with sparse documentation: the
  work stalled. A snapshot is kept in
  [`advfs-bsd/legacy-msfs/`](advfs-bsd/legacy-msfs/).
- **2026.** The project restarts with AI-assisted development. The on-disk
  format is extracted into an OS-independent header with compile-time size
  checks and a validator for every structure; the userspace tools come next;
  then a Linux kernel module grows from a read-only mount to transactional
  writes, log recovery and multi-volume domains. Every step, and every bug, is
  written up in the [blog series](blog/posts/).
- **Next.** Write real Tru64 volumes on Linux, and pass as many xfstests as
  possible on them. Reading them works, `mkfs_advfs -T` makes volumes in the
  real Tru64 layout, and writing has only started, for tests. Format version
  5, the project's own, is paused as a backup option. A NetBSD kernel module
  in [`advfs-bsd/module/`](advfs-bsd/module/), built on the same shared format
  code, stays a goal and is planned after Linux is ready for upstream.
  Development is paused for now. See the
  [roadmap](docs/40_design/linux_production_roadmap.md), the
  [requirements for the format versions](docs/40_design/format_requirements.md),
  the notes on [Tru64 volumes](docs/40_design/tru64_layout.md) and on
  [format version 5](docs/40_design/format_v5.md), and the
  [test results](docs/50_validation/results.md).

## Repository layout

```
include/advfs/   on-disk format: the one definition of every structure (ods.h)
lib/             shared library code (BMT walk, extents) and I/O backends
tools/           mkfs_advfs, fsck_advfs, advfsdb, advfs-replay, advfs-vrestore,
                 advfs-migrate (docs/20_tools)
tests/           unit, integration and fuzz tests for the shared code and tools
advfs-linux/     Linux kernel module (module/) and its test suite (tests/)
advfs-bsd/       NetBSD kernel module (module/) and the 2019 port (legacy-msfs/)
docs/            on-disk format, design notes, NetBSD port notes, process
blog/            the development blog series
planning/        implementation plans for the kernel work
.sashiko/        sashiko code review configuration (Linux and NetBSD profiles)
```

## Building

```sh
make all            # userspace tools and libraries
make test           # header checks and unit tests (no VM needed)
make fuzz           # damage volumes at random and repair them
make -C advfs-linux/module KDIR=/lib/modules/$(uname -r)/build   # Linux module
```

The Linux test suite in `advfs-linux/tests/` loads the module and mounts
images, so it runs inside a disposable VM (see `docs/60_environment/`).
On NetBSD, each tool directory also has a `Makefile.netbsd` for `bsd.prog.mk`.
These builds have not been run.

The userspace tools and their tests are described in
[docs/20_tools/](docs/20_tools/README.md).  One of them,
[`advfs-vrestore`](docs/20_tools/advfs-vrestore.md), copies files out of
backups made by `vdump` of Tru64 UNIX.
[`advfs-migrate`](docs/20_tools/advfs-migrate.md) moves the files of an old
volume to a new one.

## Development flow

See [GitHub maintenance](docs/process/github.md) for the backlog and branch
inventory, and the [release policy](docs/process/release-policy.md) for CI
evidence and support status.

Every commit that changes C code is reviewed by
[sashiko](https://github.com/sashiko-dev/sashiko), using its Linux kernel
profile for `advfs-linux/` and a NetBSD profile kept in `.sashiko/netbsd/` for
`advfs-bsd/` and the portable code; shared format code gets both. Enable it
once per clone with `make hooks`. The Linux module is tested in QEMU on debug
kernels. The full rules are in
[docs/process/devflow.md](docs/process/devflow.md).

## Credits

- Digital Equipment Corporation and Hewlett-Packard, for AdvFS and its release
  under the GPLv2.
- Kamil Rytarowski and Maciej Grochowski, for the 2019 NetBSD port.
- [Unity](https://github.com/ThrowTheSwitch/Unity) (MIT) is vendored in
  `tests/unity/`.

## License

AdvFS is licensed under the GNU General Public License, version 2 only
(GPL-2.0-only). The full text is in [LICENSE](LICENSE), and every source file
carries an `SPDX-License-Identifier: GPL-2.0-only` line.

The license is not a free choice: the on-disk format code follows HP's GPLv2
AdvFS headers (`bs_ods.h`), which HP released under version 2 only. The 2019
code in `advfs-bsd/legacy-msfs/` keeps HP's original GPLv2 headers.
`tests/unity/` is third-party code under the MIT license.
