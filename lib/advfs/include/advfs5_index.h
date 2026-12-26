/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_index.h -- the index of a large folder, version 5
 *
 * A tree from the hash of a name to the block of the folder that has it. Names with
 * the same hash have the positions 0, 1 and so on, without a gap. The names in the
 * folder always count, the index only says where to look.
 *
 * A block does not know which keys belong to it, only its parent does. No block is
 * without entries. As for a map, all changes are made in copies.
 */

#ifndef _ADVFS5_INDEX_H
#define _ADVFS5_INDEX_H

#include "advfs/advfs_compat.h"
#include "advfs/ods5_file.h"
#include "advfs5_map.h"
#include "advfs5_tree.h"

struct advfs5_index {
	uint64_t	count;		/* entries in all leaves */
	uint64_t	root;		/* address, or 0 without entries */
	uint32_t	height;
};

/* The most blocks that a new name can take from the caller. It also changes those on
 * the way to a leaf. */
#define ADVFS5_INDEX_NEW_BLKS	(ADVFS5_INDEX_MAX_HEIGHT + 1U)
/* The most blocks that one name less changes or frees: the way to a leaf, and if the
 * root goes, the way to another one. */
#define ADVFS5_INDEX_OLD_BLKS	(2U * ADVFS5_INDEX_MAX_HEIGHT - 1U)

/* SipHash-2-4 of the bytes of a name, of which the index has the lowest 48 bits */
uint64_t advfs5_name_hash(const uint8_t seed[16], const void *name, size_t len);

/* The key of the name at a position of those with this hash */
static inline uint64_t
advfs5_index_key(uint64_t hash, uint32_t pos)
{
	return hash << ADVFS5_INDEX_POS_BITS | pos;
}

/*
 * One step on the way to a key, for a reader. want is what the block has to be:
 * { height - 1, 0, ~0 } for the root. False if it is something else. *at gets the
 * address of the next block, and *want what that is. In a leaf, *at gets the block
 * of the folder, or all ones if the key is not there.
 */
bool advfs5_index_step(const void *blk, uint64_t key,
    struct advfs5_tree_want *want, uint64_t *at);

/*
 * The changes. io is as for a map, with look and without list_max, and tree_max is 4
 * or more. Blocks that are only read come from look, and not from get.
 * After an error the caller throws all changes away. ADVFS5_MAP_FULL if the index
 * cannot have this name.
 */

/* The block of the folder with the name at a position, or all ones */
enum advfs5_map_state advfs5_index_find(const struct advfs5_index *ix,
    const struct advfs5_map_io *io, uint64_t hash, uint32_t pos,
    uint64_t *blk);

/* A block of the folder gets a name with this hash */
enum advfs5_map_state advfs5_index_add(struct advfs5_index *ix,
    const struct advfs5_map_io *io, uint64_t hash, uint64_t blk);

/* A block of the folder loses a name with this hash. ADVFS5_MAP_DAMAGED if the index
 * does not have it there. This never needs a new block. */
enum advfs5_map_state advfs5_index_remove(struct advfs5_index *ix,
    const struct advfs5_map_io *io, uint64_t hash, uint64_t blk);

/* Free the last leaf, and what is empty then. The whole index is gone after enough
 * of these. The count can be wrong, as nothing else of the index is used then. */
enum advfs5_map_state advfs5_index_cut(struct advfs5_index *ix,
    const struct advfs5_map_io *io);

#endif /* _ADVFS5_INDEX_H */
