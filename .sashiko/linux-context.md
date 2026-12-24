Project context: this repository is AdvFS, an out-of-tree Linux file system
module (advfs-linux/module/, developed against mainline, tested on 7.1 as well) for
the DEC/HP Tru64 AdvFS on-disk format. There is no MAINTAINERS file; review it
as fs/ code. Headers in include/advfs/ and code in lib/advfs/ are shared with a
NetBSD kernel port and with userspace tools, and are compiled here with
-DADVFS_KERNEL. Treat every on-disk structure as untrusted: it must pass its
advfs_*_validate() function before any field is used. The module is built with
both GCC and LLVM/Clang, and tested in QEMU/KVM with a smoke test and xfstests
under KASAN and lockdep. It is meant to go upstream.

Sign-off: the repository owner signs off as mmpg-x86 and has confirmed that
name for this repository. Do not report it as a missing real name.

Review only the changes to *.c and *.h files. If the commit also changes
scripts, Makefiles, configuration or documentation, report nothing about those.
