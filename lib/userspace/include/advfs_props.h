/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs_props.h -- the property list of a file: extended attributes and ACLs.
 *
 * The entries are in the chain of mcells that starts with nextMCId of the
 * primary mcell; see advfs_pl_head_t in ods.h.
 */

#ifndef _ADVFS_PROPS_H_
#define _ADVFS_PROPS_H_

#include "advfs_dom.h"

typedef struct advfs_prop {
	uint32_t	cell;		/* of the head: index in cell[] */
	uint32_t	off;		/* of its record in that mcell */
	const char	*bad;		/* what is wrong with it, or NULL */
	bool		tiny;		/* ... it is shorter than a head */
	/* The rest is only valid if nothing is */
	char		name[ADVFS_PL_NAME_MAX + 1];
	uint32_t	namelen;	/* without the NUL */
	uint32_t	valuelen;
	uint8_t		*value;
} advfs_prop_t;

typedef struct advfs_props {
	/* The chain up to the first error.  cell[0] is the primary mcell. */
	advfs_cell_ref_t *cell;
	advfs_mcell_t	*mc;
	uint32_t	 ncell;
	uint32_t	 ncell_alloc;
	const char	*why;		/* what is wrong with the chain */
	bool		 io;		/* ... it could not be read */
	bool		 old;		/* entries of an older format, not read */
	advfs_prop_t	*prop;
	uint32_t	 nprop;
	uint32_t	 nprop_alloc;
} advfs_props_t;

/*
 * Read the property list of f.  Damage is no error here: see p->why and
 * p->prop[].bad.  Only fails if there is not enough memory.
 */
int  advfs_props_load(advfs_dom_t *dom, const advfs_file_t *f,
    advfs_props_t *p);
void advfs_props_free(advfs_props_t *p);

#endif /* _ADVFS_PROPS_H_ */
