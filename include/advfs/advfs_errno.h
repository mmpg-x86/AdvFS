/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * AdvFS error codes.
 * No dependency on errno.h -- these are used in both kernel and userspace.
 * Userspace tools map these to errno values in their main() wrappers.
 */

#ifndef _ADVFS_ERRNO_H_
#define _ADVFS_ERRNO_H_

/* SpecAgent: add error codes as structures are defined. */
/* Start with these basics, add more as needed.          */
#define ADVFS_E_OK              0
#define ADVFS_E_BAD_MAGIC       1   /* wrong magic number */
#define ADVFS_E_BAD_VERSION     2   /* unsupported ODS version */
#define ADVFS_E_BAD_CHECKSUM    3   /* CRC32C mismatch */
#define ADVFS_E_SIZE_OVERFLOW   4   /* field value exceeds device/image size */
#define ADVFS_E_BAD_ALIGN       5   /* block address not aligned */
#define ADVFS_E_IO              6   /* I/O error from backend */
#define ADVFS_E_CORRUPT         7   /* structural inconsistency */
#define ADVFS_E_NOENT           8   /* tag/entry not found */
#define ADVFS_E_NOMEM           9   /* allocation failure (userspace only) */
#define ADVFS_E_LEGACY_IMAGE   10   /* domain_root slot is zero-filled:
                                     * legacy Tru64/original AdvFS image that
                                     * predates the NetBSD port domain_root.
                                     * Caller must use BMT discovery instead.
                                     * advfs_dom_open(): a volume that Tru64
                                     * made, which cannot be read. */

/*
 * Alias: ADVFS_E_BADMAGIC is an alternate name for ADVFS_E_CORRUPT used
 * to signal that a struct's magic/type field was wrong or a field is
 * structurally invalid (bad magic implies corruption).
 */
#define ADVFS_E_BADMAGIC        ADVFS_E_CORRUPT

/*
 * ADVFS_E_WALK_STOP: returned by walk callbacks to request early
 * termination.  NOT an error -- the caller checks its own found/state
 * flag before treating a non-OK rc as an error.  Using a named constant
 * here documents intent clearly and avoids confusion with error codes.
 */
#define ADVFS_E_WALK_STOP      64

#endif /* _ADVFS_ERRNO_H_ */
