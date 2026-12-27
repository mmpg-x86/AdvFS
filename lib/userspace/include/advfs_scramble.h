/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_scramble.h -- take out of metadata what is not for others
 */

#ifndef _ADVFS_SCRAMBLE_H_
#define _ADVFS_SCRAMBLE_H_

#include <stddef.h>
#include <stdint.h>

#include "advfs/ods.h"

/* A new random key.  ADVFS_E_IO, with a message, if there is none. */
int advfs_scramble_key(uint8_t key[16]);

/*
 * Give a name other characters, the same for the same name and key, and never
 * the same for two names of one length.  The length and dots stay, and so does
 * the name "lost+found".
 */
void advfs_scramble(const uint8_t key[16], uint8_t *name, size_t len);

/* The same for each part of a path.  It ends at its NUL, or at len bytes. */
void advfs_scramble_path(const uint8_t key[16], uint8_t *path, size_t len);

/* Slots of a tag directory that are not in use only have a sequence number and
 * the next one.  Clear what else is in them. */
void advfs_tagdir_clean(advfs_tdir_pg_t *td);

#endif /* _ADVFS_SCRAMBLE_H_ */
