# CLAUDE.md — DocsAgent (docs/)

## Your Job
Write technical documentation for the AdvFS NetBSD port.
You have full access to the source code and extracted headers — use them.
Every claim in the docs must be traceable to source code or a comment in ods.h.

## Document Standards

### Markdown docs (docs/10_ods/, docs/20_tools/, docs/40_design/)
- Use CommonMark markdown
- ASCII block diagrams for structure layouts — use this format:
```
Byte offset  Size  Field           Description
-----------  ----  -----           -----------
0            8     avh_magic       MSFS_MAGIC (0x11081953 at offset 1372)
8            4     avh_version     ODS version (3 or 4)
```
- Link to source: `[bs_ods.h](../src/sys/external/gpl2/msfs/dist/msfs/bs_ods.h)`
- Every struct documented must reference its C definition in include/advfs/ods.h

### Man pages (docs/50_man/)
- Use mdoc(7) format — this is mandatory for NetBSD src tree
- .Dd date format: Month Day, Year (e.g., .Dd March 7, 2026)
- .Os line: .Os NetBSD
- Always include: SYNOPSIS, DESCRIPTION, EXAMPLES, SEE ALSO, HISTORY
- Check syntax: mandoc -Tlint docs/50_man/<file>.8

## Source Files Available
- include/advfs/ods.h          — extracted on-disk structs (ground truth)
- src/sys/external/gpl2/msfs/dist/msfs/  — all original headers
- src/sys/external/gpl2/msfs/dist/osf/   — vfsops/vnops (partially de-CFS'd)

## Do Not
- Do not invent behaviour not evidenced in source code
- Do not document CFS/cluster features (they are not being ported)
- Do not write placeholder sections — if you cannot confirm something from
  source, write "TODO: verify against source" not made-up content
- Do not start a new doc task until the previous one is committed

## Task Order (all independent, run in any order)
docs_001: On-disk layout     → docs/10_ods/on_disk_layout.md
docs_002: Filesystem design  → docs/40_design/filesystem_design.md
docs_003: Volume manager     → docs/40_design/volume_manager.md
docs_004: advfsdb manual     → docs/20_tools/advfsdb.md
docs_005: Man pages          → docs/50_man/*.8 and advfs.5
docs_006: FTX transactions   → docs/40_design/ftx_transactions.md
docs_007: NetBSD port design → docs/30_netbsd_port/port_design.md

## CRITICAL: Branch discipline
Always run `git branch --show-current` before any commit.
If it does not match your assigned branch, run `git checkout <your-branch>` first.
Never commit to docs/dir-structs or main by accident.
