# advfs-bsd: AdvFS for NetBSD

| Directory | Contents |
|---|---|
| [`module/`](module/) | The NetBSD 10.1 kernel file system (VFS/VOP), built on `include/advfs/` and `lib/advfs/`. Not started yet; see `module/CLAUDE.md` for the plan and rules. |
| [`legacy-msfs/`](legacy-msfs/) | Read-only snapshot of the 2019 NetBSD port of HP's original code, for reference. |

The userspace tools in `tools/` already build on NetBSD with `Makefile.netbsd`.
NetBSD code follows KNF (`style(9)`); see `docs/30_netbsd_port/` for the port
design, naming map and style notes.

Commits that touch this directory are reviewed with the sashiko `bsd` profile;
see [docs/process/devflow.md](../docs/process/devflow.md).
