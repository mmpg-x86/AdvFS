Project context: this repository is AdvFS, an out-of-tree Linux file system
module (advfs-linux/module/, target kernel 7.1+ with 6.12 compatibility) for
the DEC/HP Tru64 AdvFS on-disk format. There is no MAINTAINERS file; review it
as fs/ code. Headers in include/advfs/ and code in lib/advfs/ are shared with a
NetBSD kernel port and with userspace tools, and are compiled here with
-DADVFS_KERNEL. Treat every on-disk structure as untrusted: it must pass its
advfs_*_validate() function before any field is used. The module is built with
both GCC and LLVM/Clang, and tested via QEMU TCG smoke tests and bare-metal
xfstests on 4x Samsung NVMe drives.
