Project context: this repository is AdvFS, an out-of-tree Linux file system
module (advfs-linux/module/, target kernel 6.12) for the DEC/HP Tru64 AdvFS
on-disk format. There is no MAINTAINERS file; review it as fs/ code. Headers in
include/advfs/ and code in lib/advfs/ are shared with a NetBSD kernel port and
with userspace tools, and are compiled here with -DADVFS_KERNEL. Treat every
on-disk structure as untrusted: it must pass its advfs_*_validate() function
before any field is used. The test scripts in advfs-linux/tests/ are bash and
run inside a QEMU/KVM test VM.
