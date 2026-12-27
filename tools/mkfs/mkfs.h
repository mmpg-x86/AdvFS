/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * mkfs.h -- what the files of mkfs_advfs have in common.
 */

#ifndef _MKFS_H_
#define _MKFS_H_

#include <stdbool.h>
#include <stdint.h>

#include "advfs/advfs_io.h"
#include "advfs/ods.h"
#include "advfs_dom.h"

/* An mcell without records */
void mk_rec_init(advfs_mcell_t *mc);

/* Add a record to an mcell.  Returns its body, sz zeros, or NULL if it does not
 * fit. */
void *mk_rec_put(advfs_mcell_t *mc, uint8_t type, uint16_t sz);

/* Mark cnt clusters from the one with this bit on as used, all on this page */
void mk_sbm_set_bits(advfs_sbm_page_t *pg, uint32_t bit, uint32_t cnt);

/* A volume in the layout of Tru64 UNIX */
typedef struct mk_t64 {
	advfs_io_ops_t	*io;
	uint32_t	 pgs;		/* pages on the volume */
	uint32_t	 log_pgs;
	const char	*name;		/* of the fileset */
	advfs_domain_id_t id;		/* of the domain, also the time */
} mk_t64_t;

#define MK_T64_LOG_MIN_PGS	512U	/* also the default (was:
					 * BS_MIN_LOG_PGS) */
#define MK_T64_LOG_MAX_PGS	65532U	/* 65536 / 4 - 1 times 4 */
#define MK_T64_SB_PG		1U	/* with ADVFS_TRU64_MAGIC_OFF */
#define MK_T64_RBMT_PG		2U

/* The fewest pages that a volume with this log can have */
uint32_t mk_t64_min_pgs(uint32_t log_pgs);

/* Write all but the superblock, without which nothing takes the volume for one
 * that is complete.  Returns 0, or -1 after a message. */
int mk_t64_write(const mk_t64_t *par);

/* Page MK_T64_SB_PG with it */
void mk_t64_sb(uint8_t page[ADVFS_PGSZ]);

#endif /* _MKFS_H_ */
