/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_space.h -- blocks of the free space bitmap of version 5
 *
 * For the kernel and for the tools. No I/O. All functions take a block with its
 * header, whose checks have been done. A set bit is a block in use.
 * The maps of the cell file and of file directories have the same form.
 */

#ifndef _ADVFS5_SPACE_H
#define _ADVFS5_SPACE_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_file.h"
#include "advfs5_cell.h"

/* Bits in a block: advfs5_group_blks() */

/* The first bit from the one at from on that is set or not, or the number of
 * bits in the block if there is none */
uint32_t advfs5_bits_next(const void *blk, uint32_t blk_size, uint32_t from,
    bool set);

/* The first free run behind from that has want bits, or else the longest one.
 * Its length, which can be more than want, or 0 if all are in use. A run that
 * from is in counts from there on. */
uint32_t advfs5_bits_find(const void *blk, uint32_t blk_size, uint32_t from,
    uint32_t want, uint32_t *first);

/* Set or clear a run. False if one of its bits has that value already, which is
 * damage, or if it is not in the block. Then nothing has changed. */
bool advfs5_bits_change(void *blk, uint32_t blk_size, uint32_t first,
    uint32_t len, bool set);

/* Count again what the summary has for this block. The marks stay. */
void advfs5_area_count(const void *blk, uint32_t blk_size, advfs5_area_t *a);

#endif /* _ADVFS5_SPACE_H */
