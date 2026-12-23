# AdvFS Type Naming Map

Maps original Tru64/HP-UX type names to the new advfs_*_t names used in this port.

| Original (bs_ods.h / bs_public.h) | New name (ods.h)             | Notes                                       |
|-----------------------------------|------------------------------|---------------------------------------------|
| bfMCIdT                           | advfs_mcell_id_t             | BMT page/cell address; 5+27-bit bitfield    |
| bfTagT                            | advfs_tag_t                  | Unique bitfile identifier; num + seq        |
| bfDomainIdT / bsIdT               | advfs_domain_id_t            | Domain UUID = struct timeval (sec, usec)    |
| lsnT                              | advfs_lsn_t                  | Log sequence number; single uint32          |
| bsMRT                             | advfs_mcell_rec_t            | Mcell record header; 16+8+8-bit bitfield    |
| bsMCT / bsMC                      | advfs_mcell_t                | One metadata cell; 292 bytes                |
| bsMPgT                            | advfs_bmt_page_t             | BMT page; 8192 bytes, 28 mcells             |
| bsVdAttrT                         | advfs_vol_attr_t             | Volume attributes; BSR_VD_ATTR record       |
| bsDmnAttrT                        | advfs_domain_attr_t          | Permanent domain attributes; BSR_DMN_ATTR   |
| bsDmnMAttrT                       | advfs_domain_mattr_t         | Mutable domain attributes; BSR_DMN_MATTR    |
| bsXtntT                           | advfs_extent_t               | Single extent descriptor; bfPage + vdBlk    |
| delLinkT                          | advfs_del_link_t             | Deferred-delete doubly-linked list entry    |
| delRstT                           | advfs_del_rst_t              | Large-file deletion restart state           |
| bfPrimXT                          | advfs_prim_xt_t              | Primary extent array (2 entries)            |
| bsXtntRT                          | advfs_extent_rec_t           | Extent map record; BSR_XTNTS; 74 bytes      |
| bsTMapT                           | advfs_tag_record_t           | Tag directory slot (8B union: anchor/free/inuse) |
| bsTDirPgHdrT                      | advfs_tdir_pg_hdr_t          | Tag directory page header; 16 bytes         |
| bsTDirPgT                         | advfs_tdir_pg_t              | Tag directory page; 8192 bytes, 1022 slots  |
| bsBfSetAttrT                      | advfs_fileset_entry_t        | Fileset entry; state + name + tag; spec_004 |
| logRecAddrT (bs_public.h)         | advfs_log_rec_addr_t         | Log record address: page + offset + LSN; 8B |
| logPgHdrT (bs_ods.h)              | advfs_log_pg_hdr_t           | FTX log page header; 32 bytes               |
| logPgHdrT (alias)                 | advfs_log_header_t           | Alias for advfs_log_pg_hdr_t                |
| logPgTrlrT (bs_ods.h)             | advfs_log_pg_trlr_t          | FTX log page trailer; 72 bytes              |
| logPgT (bs_ods.h)                 | advfs_log_pg_t               | FTX log page; 8192 bytes                   |
| logRecHdrT (ms_logger.c only)     | advfs_log_rec_hdr_t          | Log record header; 48 bytes; not in bs_ods.h |
| logRecHdrT (alias)                | advfs_log_rec_t              | Alias for advfs_log_rec_hdr_t               |

## Conventions
- Original names follow bsXxxT or bfXxxT patterns (bitfile storage / bitfile)
- New names use advfs_ prefix and _t suffix
- Always add a comment in ods.h: `/* was: bsVdAttrT in bs_ods.h */`
- All structs have `__attribute__((packed))` and an `ADVFS_STATIC_ASSERT` size check

| (no OG equivalent)                | advfs_uuid_t                 | 128-bit RFC 4122 UUID; replaces bsIdT "tmp-should-be-real-uuid" |
| (no OG equivalent)                | advfs_domain_root_t          | Port-specific domain anchor at fake-sb offset 0; 64 bytes      |
| bsVdParamsT (subset, bs_public.h) | advfs_vol_member_t           | Per-volume membership entry in domain_root page; 32 bytes       |
| directory_header (fs_dir.h)       | advfs_dir_entry_t            | Dir entry header + max-name buf; variable length on disk; 263B  |
| struct dir_rec / dirRec (fs_dir.h)| advfs_dir_block_t            | Dir page trailer (last 12 bytes of 8192-byte page)              |

## Endianness note
The on-disk format is **LITTLE-ENDIAN** (native Tru64/Alpha).
No byte-swap calls exist anywhere in the original source; uint32T = uint32_t.
Use ADVFS_R32()/ADVFS_W32() etc. from ods_endian.h on big-endian hosts.
