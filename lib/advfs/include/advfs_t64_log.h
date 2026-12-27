/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_t64_log.h -- write records to the log of a Tru64 domain.
 *
 * The caller has the memory of the pages and writes them to the disk.  No
 * allocation and no I/O here.
 */
#ifndef _ADVFS_T64_LOG_H_
#define _ADVFS_T64_LOG_H_

#include "advfs/advfs_compat.h"
#include "advfs/ods.h"
#include "advfs/ods_endian.h"
#include "advfs/ods_tru64.h"

/* The part of a page that has contents of a record, in words */
#define ADVFS_T64_SEG_WORDS	(ADVFS_DATA_WORDS_PG - ADVFS_LOG_REC_HDR_WORDS)

/* Where the next record goes.  In the order of the host. */
typedef struct advfs_t64_log {
	uint32_t pages;			/* of the log */
	uint32_t page;			/* the next one */
	uint32_t lsn;			/* the next one, even and not 0 */
	advfs_domain_id_t dmn;		/* as on the disk */
	advfs_log_rec_addr_t last;	/* the last record, as on the disk */
} advfs_t64_log_t;

/* A record that is being made */
typedef struct advfs_t64_rec {
	advfs_log_pg_t **pg;
	uint32_t max;			/* pages */
	uint32_t pos;			/* the next word, not counting headers */
} advfs_t64_rec_t;

uint32_t advfs_t64_lsn_add(uint32_t lsn, uint32_t n);
bool advfs_t64_lsn_gt(uint32_t a, uint32_t b);

void advfs_t64_log_init(advfs_t64_log_t *log, uint32_t pages,
    const advfs_domain_id_t *dmn, uint32_t end, uint32_t lsn,
    const advfs_log_rec_addr_t *last);

uint32_t advfs_t64_redo_words(const advfs_t64_range_t *r, uint32_t n);
uint32_t advfs_t64_rec_pages(uint32_t words);
void advfs_t64_rec_begin(advfs_t64_rec_t *rec, advfs_log_pg_t **pg,
    uint32_t max);
bool advfs_t64_rec_add(advfs_t64_rec_t *rec, const advfs_tag_t *set_tag,
    const advfs_tag_t *tag, uint32_t page, const void *data,
    advfs_t64_range_t *r, uint32_t n);
uint32_t advfs_t64_rec_end(advfs_t64_rec_t *rec, advfs_t64_log_t *log,
    uint32_t id, uint8_t pass, const advfs_log_rec_addr_t *redo);

#endif /* _ADVFS_T64_LOG_H_ */
