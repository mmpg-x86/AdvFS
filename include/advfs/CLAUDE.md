# CLAUDE.md — SpecAgent (include/advfs/)

## Your Job
Extract the AdvFS on-disk format into clean C headers in include/advfs/.
This is Stage 0. Everything else in the project depends on your output.

## Primary Sources (read in this order)
1. OG code: https://github.com/src/sys/external/gpl2/msfs/dist/msfs/
   src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h    — THE primary source for on-disk structs
   src/sys/external/gpl2/msfs/dist/msfs/fs_dir.h    — directory entry formats
   src/sys/external/gpl2/msfs/dist/msfs/bs_public.h — field sizes, tag formats, extent types
2. docs/10_ods/structures/*.md — design notes from the port kit
3. docs/10_ods/10_disk_layout.md — layered layout model

## What You Produce
- include/advfs/ods.h          — ALL on-disk structs, packed, annotated
- include/advfs/ods_validate.h — static inline validate() per struct
- include/advfs/ods_endian.h   — byte-swap macros (AdvFS is BIG-ENDIAN)
- include/advfs/ods_extent.h   — extent arithmetic helpers
- include/advfs/ods_log.h      — journal record types
- include/advfs/ods_dir.h      — directory block parsing
- include/advfs/advfs_io.h     — advfs_io_ops_t definition (the I/O seam)
- include/advfs/advfs_errno.h  — error codes (no errno.h dependency)

## Strict Rules for include/advfs/

### Compiles standalone
Every header must pass:
  cc -std=c99 -Wall -Wextra -pedantic -Werror -c <file>
with NO other includes. Only <stdint.h>, <stddef.h>, <stdbool.h> allowed.

### Endianness
AdvFS on-disk format is BIG-ENDIAN (Tru64/Alpha origin).
All multi-byte on-disk fields must use be16toh/be32toh/be64toh on read.
Define helper macros in ods_endian.h. Example:
  #define ADVFS_R16(x) be16toh(x)   /* read 16-bit on-disk field */
  #define ADVFS_R32(x) be32toh(x)   /* read 32-bit on-disk field */
  #define ADVFS_R64(x) be64toh(x)   /* read 64-bit on-disk field */

### Struct layout
Use __attribute__((packed)) on all on-disk structs.
Add static_assert for size: static_assert(sizeof(advfs_vol_header_t) == 64, "");
Comment every field with: offset, size, original name from bs_ods.h, semantics.

### Naming
New names use advfs_ prefix and _t suffix: advfs_vol_header_t
Map from original names in a comment: /* was: bsVdAttrT in bs_ods.h */
Also update docs/30_netbsd_port/naming_map.md with every mapping.

### Validate functions
Every struct gets a static inline validate function in ods_validate.h:
  static inline int advfs_vol_header_validate(const advfs_vol_header_t *h,
      uint64_t vol_size_blks);
Returns 0 on success, ADVFS_E_* on failure.
Must check: magic, version, all range constraints, checksum.

### Checksum
CRC32C (Castagnoli). Implement advfs_crc32c() in ods_validate.h as
a pure C static inline function (no external library dependency).

## Your Tasks (read agents/tasks/spec_*.json)
Tasks are ordered. Do not start spec_002 until spec_001 is done and tested.
Each task specifies:
  - which struct to extract
  - which source file in the OG code to reference
  - the acceptance test to run

## Acceptance Test for Each Structure
After adding a struct + validate function, run:
  make -C tests/unit test_ods
This test reads a reference image from tests/images/ and validates
every structure you have implemented so far. It must exit 0.

## Do Not
- Do not add any function that calls malloc, printf, or any syscall
- Do not define the same struct twice
- Do not guess field sizes — verify against bs_ods.h field by field
- Do not proceed past your current task until its test passes
