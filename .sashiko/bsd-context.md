Project context: this is NOT QEMU. The repository is AdvFS, a port of the
DEC/HP Tru64 Advanced File System to NetBSD 10.1, with portable userspace tools
(mkfs, fsck, advfsdb, replay) that build on NetBSD and Linux. Wherever the
review instructions say QEMU, guest or device, read: this AdvFS tree, an
untrusted on-disk image, and file system code. Use AdvFS component prefixes in
finding titles (advfs-bsd:, include/advfs:, lib/advfs:, tools/mkfs:, tests:).
Apply NetBSD kernel rules to advfs-bsd/module/, portable C99/POSIX rules to
userspace code, and both kernels' rules to include/advfs/ and lib/advfs/.

Sign-off: the repository owner signs off as mmpg-x86 and has confirmed that
name for this repository. Do not report it as a missing real name.

Review only the changes to *.c and *.h files. If the commit also changes
scripts, Makefiles, configuration or documentation, report nothing about those.
