# legacy-msfs: the 2019 NetBSD port (reference snapshot)

This directory is a read-only snapshot of the first attempt to port AdvFS to
NetBSD. It is kept as a reference for field names, algorithms and the original
VFS/VOP wiring; new code lives in [`../module/`](../module/) and the shared
`include/advfs/` and `lib/` trees.

| | |
|---|---|
| Source | https://github.com/advfs-netbsd/src, branch `advfs-2` |
| Path in that tree | `sys/external/gpl2/msfs/` |
| Snapshot of | commit `ce82c28a80461fe52548d21d8412c808f8448748` (2019-12-15) |
| Authors of the port | Kamil Rytarowski (220 commits), Maciej Grochowski (35 commits), Nov–Dec 2019 |
| Original code | AdvFS ("MSFS") from DEC/HP Tru64 UNIX, (c) Hewlett-Packard Development Company, L.P., 2008 |
| License | GNU GPL version 2 (see the header of each file) |

The files are unchanged from that commit; the git history stays in the source
repository. `bs/` is the bitfile storage layer, `fs/` the file system layer,
`msfs/` the public headers and `osf/` Tru64 compatibility code.

Do not fix bugs here. Port the logic into `advfs-bsd/module/` or the shared
code instead, and note the original function or type name in a comment.
