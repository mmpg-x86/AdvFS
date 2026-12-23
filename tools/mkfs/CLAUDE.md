# CLAUDE.md — mkfsAgent (tools/mkfs/)

## Your Job
Implement mkfs_advfs: creates valid AdvFS images in a plain file or block device.
This is Stage 1. advfsdb and the kernel module cannot start until your gate test passes.

## BLOCKED UNTIL
agents/tasks/spec_vol_header.json has "status": "done"
AND agents/tasks/spec_domain_root.json has "status": "done"
AND agents/tasks/spec_fileset_root.json has "status": "done"
AND agents/tasks/spec_tag_record.json has "status": "done"
AND agents/tasks/spec_dir_block.json has "status": "done"
Check task files before starting. If any are not done, stop and notify Orchestrator.

## Stage 1 Gate Test
  make -C tests/unit test_mkfs
Must exit 0. This test:
1. Runs: ./tools/mkfs/mkfs_advfs -s 64m -b 8192 -d testdom -f default /tmp/test.img
2. Runs: ./tools/advfsdb/advfsdb /tmp/test.img verify  (must exit 0)
3. Runs: ./tools/advfsdb/advfsdb /tmp/test.img ls /     (must show empty root dir)

## What mkfs Must Write (in order)
1. Volume header at LBN 0   → advfs_vol_header_t
2. Domain root block        → advfs_domain_root_t  (LBN stored in vol header)
3. Volume membership table  → advfs_vol_member_t   (follows domain root)
4. Fileset table entry      → advfs_fileset_entry_t
5. Journal region (empty, clean marker set)
6. Tag table root           → advfs_tag_table_t    (allocated via extent)
7. Root directory block     → advfs_dir_block_t    (tag 2 by convention)
8. Free space bitmap        → marks all above LBNs allocated
9. Re-write volume header   → update CRC32C now all addresses are known

## Validate-on-Write (MANDATORY)
After EVERY write, immediately read back and validate:
  io->write(io, offset, &hdr, sizeof(hdr));
  io->read(io, offset, &verify, sizeof(verify));
  assert(advfs_vol_header_validate(&verify, vol_size_blks) == 0);
This is not optional. It catches endianness and offset bugs immediately.

## I/O Backend
Use advfs_io_ops_t from include/advfs/advfs_io.h.
Wrap a file descriptor in lib/userspace/advfs_io_posix.c.
mkfs must not call read()/write() directly — only through the io ops.

## Invocation
  mkfs_advfs [-b block_size] [-s size[kmg]] [-d domain_name] [-f fileset_name] <image>
  mkfs_advfs -b 8192 -s 64m -d mydomain -f default /tmp/advfs.img
Default block size: 8192. Default domain name: "default". Default fileset: "default".

## Build
Standalone (on Debian host or NetBSD VM):
  make -C tools/mkfs
On VM via shared dir:
  cp -r tools/mkfs ~/research/advfs/shared/
  ssh -p 2222 -i ~/.ssh/netbsd_vm root@localhost "cd /mnt/shared/mkfs && make"

## Do Not
- Do not use malloc for the image buffer — use fixed-size stack buffers or mmap
- Do not hardcode paths — use the image path argument
- Do not skip the validate-on-write step even during development
- Do not call advfsdb directly from mkfs — they are separate tools
