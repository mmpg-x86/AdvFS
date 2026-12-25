# advfs-linux: AdvFS for Linux

| Directory | Contents |
|---|---|
| [`module/`](module/) | The Linux kernel module (`advfs.ko`, for Linux 6.18 and newer, tested with 7.1 and mainline): mount, inodes, directories, file I/O through iomap, block allocation, transactions (ftx), log and recovery, and multi-volume ioctls. |
| [`tests/`](tests/) | Bash test suite that loads the module and mounts images, plus xfstests setup. Run it inside a disposable VM. `results/` holds past gate reports. |

Build against the running kernel:

```sh
make -C advfs-linux/module KDIR=/lib/modules/$(uname -r)/build
```

The module compiles the shared `include/advfs/` headers and `lib/advfs/` code
with `-DADVFS_KERNEL`. Linux code follows the kernel coding style, not KNF.

Commits that touch this directory are reviewed with the sashiko `linux` profile;
see [docs/process/devflow.md](../docs/process/devflow.md).
