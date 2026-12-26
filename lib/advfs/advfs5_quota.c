/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * advfs5_quota.c -- use and limits of users and groups of version 5
 */

#include "advfs/advfs_compat.h"
#include "advfs/ods_endian.h"
#include "advfs5_quota.h"

/* Of blocks or of files */
struct one {
	uint64_t	use, hard, soft, until;
};

static struct one
get_blks(const advfs5_quota_t *q)
{
	struct one o;

	o.use = ADVFS_R64(q->blks);
	o.hard = ADVFS_R64(q->blks_hard);
	o.soft = ADVFS_R64(q->blks_soft);
	o.until = ADVFS_R64(q->blks_until);
	return o;
}

static struct one
get_files(const advfs5_quota_t *q)
{
	struct one o;

	o.use = ADVFS_R64(q->files);
	o.hard = ADVFS_R64(q->files_hard);
	o.soft = ADVFS_R64(q->files_soft);
	o.until = ADVFS_R64(q->files_until);
	return o;
}

/* When the soft limit begins to count as a hard one */
static uint64_t
until(const struct one *o, uint64_t now, uint64_t grace)
{
	if (o->soft == 0 || o->use <= o->soft)
		return 0;
	return o->until != 0 ? o->until : now + grace;
}

static enum advfs5_quota_state
charge(struct one *o, bool limits, int64_t more, uint64_t now, uint64_t grace)
{
	enum advfs5_quota_state state = ADVFS5_QUOTA_OK;

	if (more < 0 && o->use < -(uint64_t)more) {
		o->use = 0;
		state = ADVFS5_QUOTA_WRONG;
	} else if (more > 0 && o->use > ~(uint64_t)0 - (uint64_t)more) {
		o->use = ~(uint64_t)0;
		state = ADVFS5_QUOTA_WRONG;
	} else {
		o->use += (uint64_t)more;
	}
	if (!limits)
		return state;
	o->until = until(o, now, grace);
	/* Damage is told, and no reason to refuse something */
	if (state == ADVFS5_QUOTA_OK && more > 0 &&
	    ((o->hard != 0 && o->use > o->hard) ||
	    (o->until != 0 && now >= o->until)))
		state = ADVFS5_QUOTA_OVER;
	return state;
}

struct advfs5_quota_grace
advfs5_quota_get_grace(const advfs5_quota_t *zero)
{
	struct advfs5_quota_grace g;

	g.blks = ADVFS_R64(zero->blks_until);
	g.files = ADVFS_R64(zero->files_until);
	if (g.blks == 0)
		g.blks = ADVFS5_QUOTA_GRACE;
	if (g.files == 0)
		g.files = ADVFS5_QUOTA_GRACE;
	return g;
}

enum advfs5_quota_state
advfs5_quota_charge(advfs5_quota_t *q, uint32_t id, int64_t blks,
    int64_t files, uint64_t now, const struct advfs5_quota_grace *grace)
{
	struct one b = get_blks(q), f = get_files(q);
	enum advfs5_quota_state sb, sf;

	sb = charge(&b, id != 0, blks, now, grace->blks);
	sf = charge(&f, id != 0, files, now, grace->files);
	q->blks = ADVFS_W64(b.use);
	q->files = ADVFS_W64(f.use);
	if (id != 0) {
		q->blks_until = ADVFS_W64(b.until);
		q->files_until = ADVFS_W64(f.until);
	}
	if (sb == ADVFS5_QUOTA_WRONG || sf == ADVFS5_QUOTA_WRONG)
		return ADVFS5_QUOTA_WRONG;
	return sb != ADVFS5_QUOTA_OK ? sb : sf;
}

void
advfs5_quota_new_limits(advfs5_quota_t *q, uint64_t now,
    const struct advfs5_quota_grace *grace)
{
	struct one b = get_blks(q), f = get_files(q);

	q->blks_until = ADVFS_W64(until(&b, now, grace->blks));
	q->files_until = ADVFS_W64(until(&f, now, grace->files));
}

void
advfs5_quota_clear(advfs5_quota_t *q, uint32_t id)
{
	q->blks = 0;
	q->files = 0;
	if (id != 0) {
		q->blks_until = 0;
		q->files_until = 0;
	}
}
