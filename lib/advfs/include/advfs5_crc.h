/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_crc.h -- CRC32C for version 5
 */

#ifndef _ADVFS5_CRC_H
#define _ADVFS5_CRC_H

#include "advfs/advfs_compat.h"

uint32_t advfs5_crc32c(const void *buf, size_t len);

/* Go on after crc, the checksum of what is in front. 0 if there is nothing. */
uint32_t advfs5_crc32c_more(uint32_t crc, const void *buf, size_t len);

/* With zero in the 4 bytes at off, where the checksum itself has its place */
uint32_t advfs5_crc32c_hole(const void *buf, size_t len, size_t off);

#endif /* _ADVFS5_CRC_H */
