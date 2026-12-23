# AdvFS FTX Log On-Disk Structures

Extracted for spec_007.  Reference source: `dist/bs/ms_logger.c`,
`dist/msfs/bs_ods.h` (logPgHdrT, logPgTrlrT, logPgT),
`dist/msfs/bs_public.h` (lsnT, logRecAddrT).

---

## Structures Extracted

| Port name                  | Original name   | Size  | File           |
|----------------------------|-----------------|-------|----------------|
| `advfs_log_rec_addr_t`     | `logRecAddrT`   | 8 B   | bs_public.h    |
| `advfs_log_pg_hdr_t`       | `logPgHdrT`     | 32 B  | bs_ods.h       |
| `advfs_log_pg_trlr_t`      | `logPgTrlrT`    | 72 B  | bs_ods.h       |
| `advfs_log_pg_t`           | `logPgT`        | 8192 B| bs_ods.h       |
| `advfs_log_rec_hdr_t`      | `logRecHdrT`    | 48 B  | ms_logger.c    |

Aliases: `advfs_log_header_t` = `advfs_log_pg_hdr_t`;
         `advfs_log_rec_t`    = `advfs_log_rec_hdr_t`.

---

## Layout Arithmetic

```
DATA_WORDS_PG = (ADVFS_PGSZ - sizeof(logPgHdrT) - sizeof(logPgTrlrT)) / 4
              = (8192 - 32 - 72) / 4
              = 8088 / 4
              = 2022          ← exact (8088 % 4 == 0; no ceiling needed)

logPgT total  = 32 + 2022*4 + 72 = 8192 ✓
```

---

## Ambiguities and Design Decisions

### 1. `pgType` stored as `uint32_t` (CONFIRMED SAFE)

`logPgHdrT.pgType` and `logPgTrlrT.pgType` are declared as `bfdBfMetaT`
in the OG code, which is a C `enum` (`int` on Tru64/Alpha, 4 bytes).
Our port uses `uint32_t` explicitly.  This matches the ABI on all
GCC/Clang targets including NetBSD/amd64.

Values confirmed from bs_ods.h:

| Constant          | Value | Meaning                       |
|-------------------|-------|-------------------------------|
| `ADVFS_PGT_FTXLOG`| 3     | FTX log page — required value |

A valid log page must have `pgType == ADVFS_PGT_FTXLOG` in both header
and trailer.  `advfs_log_header_validate()` enforces this for the header.

### 2. `chkBit` — opaque LSN parity field (**FLAG FOR HUMAN REVIEW**)

`logPgHdrT.chkBit` is a `uint16T` (2 bytes) used internally by
`lgr_make_pg_safe()` / `lgr_valid_blk()` in ms_logger.c.

From ms_logger.c lines 569–574:
```c
if (pgp->hdr.chkBit) {
    logPgBlks->blks[b].lsn.num |= 0x00000001;   /* set low bit */
} else {
    logPgBlks->blks[b].lsn.num &= 0xfffffffe;   /* clear low bit */
}
```

This suggests `chkBit` is a single-bit flag (0 or 1) that controls
whether the LSN low bit is forced set or cleared in each block's
stamp.  This is used by `lgr_valid_blk()` to verify each block's LSN
is self-consistent.

**The exact on-disk contract for `chkBit` is not specified in bs_ods.h**.
It is used only by the logger's internal crash-safety mechanism and is
not needed for passive recovery scanning.  Treatment: validate only that
`pgType == ADVFS_PGT_FTXLOG`; do not validate `chkBit` beyond noting
that 0 and 1 are the observed values.

### 3. `curLastRec` / `prevLastRec` — signed word offsets

Both fields are `int16_t`.  The value `-1` is the sentinel meaning "no
record has been written to this page yet" (used in `lgr_writev` and
`lgr_chk_last_rec`).  Valid offsets are in `[0, DATA_WORDS_PG-1]`.

`advfs_log_header_validate()` checks `>= -1` and `< ADVFS_DATA_WORDS_PG`.

### 4. `logRecHdrT` defined only in ms_logger.c

Unlike all other on-disk structures, `logRecHdrT` is **not** in
`bs_ods.h` — it is defined in the private C file `dist/bs/ms_logger.c`.
This is intentional: the logger treats the record format as internal.
Our extraction is based on the ms_logger.c definition (lines 138–149).

### 5. `segment` field — bit 31 is `MORE_SEGS`

`logRecHdrT.segment` encodes:
- Bits [30:0]: 0-based segment index within the logical record.
- Bit 31 (`MORE_SEGS = 0x80000000`): set if more segments follow.

A single-segment record has `segment == 0` with bit 31 clear.

---

## Recovery Scanning Algorithm (informational)

Forward scan of one page:

```c
offset = 0;
while (offset + REC_HDR_WORDS <= DATA_WORDS_PG) {
    rec = (logRecHdrT *)&page->data[offset];
    if (rec->wordCnt == 0) break;          /* end sentinel */
    /* process rec */
    offset += rec->wordCnt;
}
```

This is what `advfs_log_iter_next()` in `ods_log.h` implements.
