/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_scramble.h -- other names, for images that are sent to others
 */

#ifndef _ADVFS_SCRAMBLE_H_
#define _ADVFS_SCRAMBLE_H_

#include <stddef.h>
#include <stdint.h>

/* A new random key.  ADVFS_E_IO, with a message, if there is none. */
int advfs_scramble_key(uint8_t key[16]);

/*
 * Give a name other characters, the same for the same name and key, and never
 * the same for two names of one length.  The length and dots stay, and so does
 * the name "lost+found".
 */
void advfs_scramble(const uint8_t key[16], uint8_t *name, size_t len);

#endif /* _ADVFS_SCRAMBLE_H_ */
