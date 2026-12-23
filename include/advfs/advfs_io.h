/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_io_ops_t -- the I/O abstraction seam
 *
 * This is the ONLY interface between OS-agnostic ODS logic and actual I/O.
 * Userspace backend: lib/userspace/advfs_io_posix.c  (wraps file descriptor)
 * Kernel backend:    lib/kernel/advfs_io_netbsd.c     (wraps bread/bwrite)
 *
 * All functions in ods_validate.h, ods_extent.h, ods_log.h, ods_dir.h
 * take an advfs_io_ops_t * as their first argument.
 */

#ifndef _ADVFS_IO_H_
#define _ADVFS_IO_H_

#include "advfs_compat.h"

typedef struct advfs_io_ops {
	/*
	 * Read exactly len bytes from byte offset off into buf.
	 * Returns 0 on success, ADVFS_E_* on failure.
	 */
	int (*read)(void *ctx, uint64_t off, void *buf, size_t len);

	/*
	 * Write exactly len bytes from buf to byte offset off.
	 * May be NULL for read-only contexts (advfsdb default, kernel RO mount).
	 * Callers must check for NULL before writing.
	 */
	int (*write)(void *ctx, uint64_t off, const void *buf, size_t len);

	/*
	 * Flush pending writes to stable storage.
	 * May be NULL if write is NULL.
	 */
	int (*flush)(void *ctx);

	/* Opaque context passed to every call (fd, buf cache ref, etc.) */
	void *ctx;
} advfs_io_ops_t;

#endif /* _ADVFS_IO_H_ */
