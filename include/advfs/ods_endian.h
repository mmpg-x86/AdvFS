/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AdvFS (MSFS) endianness.
 *
 * CONFIRMED: The on-disk format is LITTLE-ENDIAN (native Tru64/Alpha).
 * There are zero byte-swap calls anywhere in the original source.
 * uint32T = uint32_t, uint16T = uint16_t, uint64T = uint64_t (bs_public.h).
 *
 * On little-endian hosts (x86, amd64): no conversion needed.
 * On big-endian hosts: must swap on read and write.
 */
#ifndef _ADVFS_ODS_ENDIAN_H_
#define _ADVFS_ODS_ENDIAN_H_

#include "advfs_compat.h"

#ifdef ADVFS_KERNEL
/* Linux kernel: le*_to_cpu / cpu_to_le* from <linux/types.h> */
#  include <asm/byteorder.h>
#  define ADVFS_R16(x)  le16_to_cpu(x)
#  define ADVFS_R32(x)  le32_to_cpu(x)
#  define ADVFS_R64(x)  le64_to_cpu(x)
#  define ADVFS_W16(x)  cpu_to_le16(x)
#  define ADVFS_W32(x)  cpu_to_le32(x)
#  define ADVFS_W64(x)  cpu_to_le64(x)
#else /* userspace */
#  if defined(__NetBSD__) || defined(__FreeBSD__) || defined(__OpenBSD__)
#    include <sys/endian.h>
#  elif defined(__linux__)
#    include <endian.h>
#  endif
#  if defined(le16toh)  /* glibc with _DEFAULT_SOURCE or BSD */
#    define ADVFS_R16(x)  le16toh(x)
#    define ADVFS_R32(x)  le32toh(x)
#    define ADVFS_R64(x)  le64toh(x)
#    define ADVFS_W16(x)  htole16(x)
#    define ADVFS_W32(x)  htole32(x)
#    define ADVFS_W64(x)  htole64(x)
#  elif defined(__BYTE_ORDER) && __BYTE_ORDER == __LITTLE_ENDIAN
     /* LE host: identity (no arch-specific assumptions) */
#    define ADVFS_R16(x)  ((uint16_t)(x))
#    define ADVFS_R32(x)  ((uint32_t)(x))
#    define ADVFS_R64(x)  ((uint64_t)(x))
#    define ADVFS_W16(x)  ((uint16_t)(x))
#    define ADVFS_W32(x)  ((uint32_t)(x))
#    define ADVFS_W64(x)  ((uint64_t)(x))
#  elif defined(__BYTE_ORDER) && __BYTE_ORDER == __BIG_ENDIAN
     /* BE host: byte-swap via compiler builtins */
#    define ADVFS_R16(x)  __builtin_bswap16(x)
#    define ADVFS_R32(x)  __builtin_bswap32(x)
#    define ADVFS_R64(x)  __builtin_bswap64(x)
#    define ADVFS_W16(x)  __builtin_bswap16(x)
#    define ADVFS_W32(x)  __builtin_bswap32(x)
#    define ADVFS_W64(x)  __builtin_bswap64(x)
#  else
#    error "Cannot determine endianness — define _DEFAULT_SOURCE or set __BYTE_ORDER"
#  endif
#endif

#endif /* _ADVFS_ODS_ENDIAN_H_ */
