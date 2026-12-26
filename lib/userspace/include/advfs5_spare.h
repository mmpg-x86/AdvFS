/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_spare.h -- fields of version 5 that nothing uses yet
 */

#ifndef _ADVFS5_SPARE_H_
#define _ADVFS5_SPARE_H_

#include <stdbool.h>
#include <stdint.h>

#include "advfs/ods5.h"
#include "advfs/ods5_log.h"

/*
 * True if a spare field in this block of metadata, which advfs5_blk_check() has
 * found to be good, is not zero.  With clear all of them are set to zero, and
 * the checksum is wrong then.  Records that are not known here are left out.
 */
bool advfs5_blk_spares(void *blk, uint32_t size, bool clear);

/* The same for a header, and for an anchor of the log */
bool advfs5_hdr_spares(advfs5_hdr_t *h, bool clear);
bool advfs5_anchor_spares(advfs5_anchor_t *a, bool clear);

#endif /* _ADVFS5_SPARE_H_ */
