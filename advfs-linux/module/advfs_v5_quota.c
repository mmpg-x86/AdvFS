// SPDX-License-Identifier: GPL-2.0-only
/*
 * advfs_v5_quota.c -- the use and the limits of users and groups in version 5
 *
 * They are in files 3 and 4 of a fileset, which have no names. The use changes in
 * the same transaction as the files and blocks that it counts, so it is right
 * after a crash. That is why the quota code of the VFS, which has its own files
 * and its own copy of the use, is not used here, only its system calls.
 *
 * A mark of the fileset tells that everything is counted. Turning quotas on
 * clears the use, counts all files in as many transactions as it takes, and sets
 * the mark in the last one. Files can change while that runs: those that are
 * counted already change the use, and the others do not yet.
 *
 * ->state, ->next and ->grace belong to transactions. s_umount keeps turning
 * quotas on or off from running twice.
 */

#include <linux/buffer_head.h>
#include <linux/quotaops.h>
#include <linux/statfs.h>

#include "advfs_v5.h"

/* Files to count, or pieces of a quota file to look at, in one transaction */
#define COUNT_FILES	512U

static const uint32_t quota_mark[V5_QUOTAS] = {
	[USRQUOTA] = ADVFS5_FSET_USRQUOTA,
	[GRPQUOTA] = ADVFS5_FSET_GRPQUOTA,
	[PRJQUOTA] = ADVFS5_FSET_PRJQUOTA,
};

static uint64_t quota_file(int type)
{
	return ADVFS5_FILE_USRQUOTA + type;
}

static struct advfs5_blk_owner quota_owner(const struct v5_quota *q,
    uint64_t pos)
{
	struct advfs5_blk_owner owner = q->map.owner;

	owner.magic = ADVFS5_BLK_QUOTA;
	owner.pos = pos;
	return owner;
}

static struct advfs5_cell_owner cell_owner(const struct v5_quota *q)
{
	return (struct advfs5_cell_owner){ .fileset = q->map.owner.fileset,
		.file = q->map.owner.file, .reuse = q->reuse };
}

static uint32_t quota_per_blk(struct super_block *sb)
{
	return advfs5_per_blk(V5_SB(sb)->blk_size, sizeof(advfs5_quota_t));
}

/* ------------------------------------------------------------------ */
/* Entries                                                            */
/* ------------------------------------------------------------------ */

/* The entry of an id, to change it. NULL with an error in the transaction, or if
 * there is none and it need not be made. */
static advfs5_quota_t *txn_entry(struct v5_txn *t, struct v5_quota *q,
    uint32_t id, bool make)
{
	struct super_block *sb = advfs_v5_txn_sb(t);
	struct advfs5_blk_owner owner;
	struct advfs5_extent x;
	uint32_t i;
	void *blk;
	int err;

	owner = quota_owner(q, div_u64_rem(id, quota_per_blk(sb), &i));
	err = advfs_v5_lookup(sb, &q->map, owner.pos, &x);
	if (err) {
		advfs_v5_txn_fail(t, err);
		return NULL;
	}
	if (!x.vd) {
		if (make)
			advfs_v5_txn_grow_quota(t, q, owner.pos);
		return NULL;
	}
	blk = advfs_v5_txn_map_get(t, &q->map, &owner);
	return blk ? (advfs5_quota_t *)(blk + sizeof(advfs5_blk_t)) + i : NULL;
}

/* A copy of the entry of an id. Zeros if there is none. */
static int read_entry(struct super_block *sb, struct v5_quota *q, uint32_t id,
    advfs5_quota_t *e)
{
	struct advfs5_blk_owner owner;
	struct buffer_head *bh;
	struct advfs5_extent x;
	uint32_t i;
	int err;

	memset(e, 0, sizeof(*e));
	owner = quota_owner(q, div_u64_rem(id, quota_per_blk(sb), &i));
	err = advfs_v5_lookup(sb, &q->map, owner.pos, &x);
	if (err || !x.vd)
		return err;
	bh = advfs_v5_map_bread(sb, &q->map, &owner);
	if (IS_ERR(bh))
		return PTR_ERR(bh);
	/* The end of a transaction changes the buffer with this lock */
	lock_buffer(bh);
	memcpy(e, bh->b_data + sizeof(advfs5_blk_t) + i * sizeof(*e),
	    sizeof(*e));
	unlock_buffer(bh);
	brelse(bh);
	return 0;
}

struct grow {
	struct v5_quota	*q;
	uint64_t	pos;
	bool		keep;
};

/* A block without entries */
static int grow_txn(struct v5_txn *t, void *arg)
{
	const struct grow *a = arg;
	struct super_block *sb = advfs_v5_txn_sb(t);
	struct advfs5_blk_owner owner = quota_owner(a->q, a->pos);
	const struct advfs5_cell_owner cell = cell_owner(a->q);
	const uint32_t bits = V5_SB(sb)->blk_bits;
	struct advfs5_extent x;
	struct txn_map *m;
	advfs5_file_t *f;
	advfs5_cell_t *c;
	int err;

	err = advfs_v5_lookup(sb, &a->q->map, a->pos, &x);
	if (err || x.vd)	/* somebody was faster */
		return err;
	if (a->keep)
		advfs_v5_txn_keep_reserve(t);
	x = (struct advfs5_extent){ .off = a->pos };
	x.len = advfs_v5_alloc(t, &x.vd, 0, 1, &x.blk);
	if (!x.len || !advfs_v5_init_blk(t, advfs5_addr(x.vd, x.blk), &owner))
		return -EIO;
	m = advfs_v5_txn_map(t, &a->q->map, a->q->cell, &cell);
	if (!m || advfs_v5_map_set(m, &x))
		return -EIO;
	/* These blocks are not of anybody, and not counted for the fileset */
	advfs_v5_map_done(m, 1);
	c = advfs_v5_txn_cell(t, a->q->cell, &cell);
	if (!c)
		return -EIO;
	f = (advfs5_file_t *)advfs5_cellrec_find(c, ADVFS5_CR_FILE);
	f->size = ADVFS_W64(max(ADVFS_R64(f->size), (a->pos + 1) << bits));
	f->change = ADVFS_W64(ADVFS_R64(f->change) + 1);
	return 0;
}

/* For a transaction that has asked for it */
int advfs_v5_quota_grow(struct super_block *sb, struct v5_quota *q,
    uint64_t pos, bool keep)
{
	struct grow a = { .q = q, .pos = pos, .keep = keep };

	return advfs_v5_run(sb, grow_txn, NULL, &a);
}

/* ------------------------------------------------------------------ */
/* Counting in transactions                                           */
/* ------------------------------------------------------------------ */

/* Change the use of an id. It has an entry if it gets more. */
static void change_use(struct v5_txn *t, struct v5_quota *q, uint32_t id,
    int64_t files, int64_t blks)
{
	const struct advfs5_blk_owner *owner = &q->map.owner;
	advfs5_quota_t *e = txn_entry(t, q, id, files > 0 || blks > 0);

	/* It is tried again with the entry, or has failed */
	if (advfs_v5_txn_err(t))
		return;
	if (!e)
		advfs_corrupt(advfs_v5_txn_sb(t), "file %llu of fileset %llu: the use of id %u is missing, turn quotas off and on\n",
		    owner->file, owner->fileset, id);
	/* A wrong use is no reason to keep a file from being deleted */
	else if (advfs5_quota_charge(e, id, blks, files,
	    ktime_get_real_seconds(), &q->grace) == ADVFS5_QUOTA_WRONG)
		advfs_corrupt(advfs_v5_txn_sb(t), "file %llu of fileset %llu: the use of id %u was wrong, turn quotas off and on\n",
		    owner->file, owner->fileset, id);
}

/* The end of a transaction */
void advfs_v5_quota_book(struct v5_txn *t, const struct v5_wish *w)
{
	change_use(t, w->q, w->id, w->files, w->blks);
}

/* Tell the others what this transaction adds */
static void tell_wish(struct v5_wish *w)
{
	const int64_t files = max(w->files, 0), blks = max(w->blks, 0);

	atomic64_add(files - w->told_files, &w->q->wish_files);
	atomic64_add(blks - w->told_blks, &w->q->wish_blks);
	w->told_files = files;
	w->told_blks = blks;
}

/* Do these, which are in w already, go over a limit? What others add meanwhile can be
 * for this id, and what they free does not count yet. */
static bool over_limit(struct v5_txn *t, const struct v5_wish *w, int64_t files,
    int64_t blks)
{
	const uint64_t now = ktime_get_real_seconds();
	int64_t f = w->files - files, b = w->blks - blks;
	advfs5_quota_t e;
	int err;

	if (advfs_v5_txn_beside(t)) {
		f += atomic64_read(&w->q->wish_files) - w->told_files;
		b += atomic64_read(&w->q->wish_blks) - w->told_blks;
		/* Those that have ended meanwhile count twice, but never not at
		 * all, see txn_end() */
		smp_rmb();
	}

	err = read_entry(advfs_v5_txn_sb(t), w->q, w->id, &e);
	if (err) {
		advfs_v5_txn_fail(t, err);
		return false;
	}
	advfs5_quota_charge(&e, w->id, b, f, now, &w->q->grace);
	return advfs5_quota_charge(&e, w->id, blks, files, now,
	    &w->q->grace) == ADVFS5_QUOTA_OVER;
}

/* The end of the transaction changes the use of an id */
static int charge_id(struct v5_txn *t, struct v5_quota *q, uint32_t id,
    int64_t files, int64_t blks)
{
	struct super_block *sb = advfs_v5_txn_sb(t);
	struct advfs5_blk_owner owner;
	struct advfs5_extent x;
	struct v5_wish *w;
	uint32_t i;
	int err;

	owner = quota_owner(q, div_u64_rem(id, quota_per_blk(sb), &i));
	err = advfs_v5_lookup(sb, &q->map, owner.pos, &x);
	if (err)
		return advfs_v5_txn_fail(t, err);
	if (x.vd) {
		advfs_v5_txn_share(t, &q->map, &owner);
	} else if (files > 0 || blks > 0) {
		advfs_v5_txn_grow_quota(t, q, owner.pos);
		return -EAGAIN;
	}
	w = advfs_v5_txn_wish(t, q, id);
	if (!w)
		return -EIO;
	w->files += files;
	w->blks += blks;
	if (advfs_v5_txn_beside(t))
		tell_wish(w);
	if (advfs_v5_txn_limits(t) && over_limit(t, w, files, blks) &&
	    !capable(CAP_SYS_RESOURCE))
		return advfs_v5_txn_fail(t, -EDQUOT);
	return advfs_v5_txn_err(t);
}

/* Is the use of this file in the quota? */
static bool counted(const struct v5_quota *q, uint64_t file)
{
	return q->state == V5_QUOTA_ON ||
	    (q->state == V5_QUOTA_COUNT && file < q->next);
}

/* A file is new or gone, or has more or fewer blocks */
int advfs_v5_quota_charge(struct v5_txn *t, struct inode *inode,
    int64_t files, int64_t blks)
{
	const uint32_t id[V5_QUOTAS] = {
		[USRQUOTA] = i_uid_read(inode),
		[GRPQUOTA] = i_gid_read(inode),
		[PRJQUOTA] = V5_I(inode)->project,
	};
	struct v5_inode *vi = V5_I(inode);
	int type, err;

	for (type = 0; type < V5_QUOTAS; type++) {
		struct v5_quota *q = &vi->set->quota[type];

		if (!counted(q, vi->file))
			continue;
		err = charge_id(t, q, id[type], files, blks);
		if (err)
			return err;
	}
	return 0;
}

/* A file with these blocks gets another owner or project */
int advfs_v5_quota_move(struct v5_txn *t, struct inode *inode, uint32_t uid,
    uint32_t gid, uint32_t project, uint64_t blks)
{
	const uint32_t from[V5_QUOTAS] = {
		[USRQUOTA] = i_uid_read(inode),
		[GRPQUOTA] = i_gid_read(inode),
		[PRJQUOTA] = V5_I(inode)->project,
	};
	const uint32_t to[V5_QUOTAS] = {
		[USRQUOTA] = uid,
		[GRPQUOTA] = gid,
		[PRJQUOTA] = project,
	};
	struct v5_inode *vi = V5_I(inode);
	int type, err;

	for (type = 0; type < V5_QUOTAS; type++) {
		struct v5_quota *q = &vi->set->quota[type];

		if (from[type] == to[type] || !counted(q, vi->file))
			continue;
		err = charge_id(t, q, to[type], 1, blks);
		if (!err)
			err = charge_id(t, q, from[type], -1, -(int64_t)blks);
		if (err)
			return err;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Turning quotas on and off                                          */
/* ------------------------------------------------------------------ */

/* The file of a quota that is on or was on */
static int load_file(struct super_block *sb, struct v5_set *set, int type,
    advfs5_cell_t *c)
{
	struct v5_quota *q = &set->quota[type];
	struct advfs5_cell_owner owner = { .fileset = set->num,
		.file = quota_file(type) };
	advfs5_quota_t zero;
	uint64_t cell;
	int err;

	err = advfs_v5_file_lookup(sb, &set->dir,
	    ADVFS5_DIRECTORY_FILE(set->num), set->reuse, owner.file, &cell,
	    &owner.reuse);
	if (!err)
		err = advfs_v5_read_cell(sb, cell, &owner, c);
	if (!err && advfs5_cell_access(c) != ADVFS5_READ_WRITE)
		err = -EOPNOTSUPP;
	if (!err)
		err = advfs_v5_map_init(&q->map, c);
	if (err)
		return err;
	q->reuse = owner.reuse;
	err = read_entry(sb, q, 0, &zero);
	if (err) {
		advfs_v5_map_free(&q->map);
		return err;
	}
	q->grace = advfs5_quota_get_grace(&zero);
	q->cell = cell;
	return 0;
}

/* For the quota tools, after a mount or a change. The caller has s_umount. */
void advfs_v5_quota_show(struct super_block *sb, const struct v5_set *set)
{
	/* They ask for a format, and this is one with the same calls. No code
	 * of the VFS uses it, as it does not have the files. */
	static struct quota_format_type format = {
		.qf_fmt_id	= QFMT_VFS_V1,
	};
	struct quota_info *info = sb_dqopt(sb);
	int type;

	for (type = 0; type < V5_QUOTAS; type++) {
		const unsigned int flags = dquot_state_flag(
		    DQUOT_USAGE_ENABLED | DQUOT_LIMITS_ENABLED, type);

		info->info[type].dqi_format = &format;
		if (set->quota[type].state == V5_QUOTA_ON)
			info->flags |= flags;
		else
			info->flags &= ~flags;
	}
}

/* A fileset is being loaded, with these marks. c is for a cell. */
int advfs_v5_quota_load(struct super_block *sb, struct v5_set *set,
    uint32_t flags, advfs5_cell_t *c)
{
	int type, err;

	for (type = 0; type < V5_QUOTAS; type++)
		init_rwsem(&set->quota[type].map.sem);
	for (type = 0; type < V5_QUOTAS; type++) {
		if (!(flags & quota_mark[type]))
			continue;
		err = load_file(sb, set, type, c);
		if (err == -ENOMEM || err == -EINTR)
			return err;
		if (err) {
			advfs_err(sb, "the quotas of fileset %s cannot be read, error %d, so its files cannot be changed. Run fsck.\n",
			    set->name, err);
			set->read_only = set->uncounted = true;
			continue;
		}
		set->quota[type].state = V5_QUOTA_ON;
	}
	return 0;
}

void advfs_v5_quota_free(struct v5_set *set)
{
	int type;

	for (type = 0; type < V5_QUOTAS; type++)
		advfs_v5_map_free(&set->quota[type].map);
}

/* The system calls are for a whole super block. The fileset that is meant: */
static struct v5_set *quota_set(struct super_block *sb, bool change)
{
	struct v5_sb *vs = V5_SB(sb);
	struct v5_set *set, *found = NULL;
	int n = 0;

	mutex_lock(&vs->lock);
	list_for_each_entry(set, &vs->sets, list) {
		if (set->mounted) {
			found = set;
			n++;
		}
	}
	mutex_unlock(&vs->lock);
	if (n == 1)
		return found;
	/* Everybody can ask for the state */
	if (change)
		advfs_err(sb, "more than one fileset was mounted, and the calls for quotas do not tell which one is meant. Mount only that one.\n");
	return ERR_PTR(-EINVAL);
}

/* The same for a quota that is on */
static struct v5_quota *quota_on(struct super_block *sb, int type)
{
	struct v5_set *set = quota_set(sb, false);

	if (IS_ERR(set))
		return ERR_CAST(set);
	if (type >= V5_QUOTAS)
		return ERR_PTR(-EINVAL);
	return READ_ONCE(set->quota[type].state) == V5_QUOTA_ON ?
	    &set->quota[type] : ERR_PTR(-ESRCH);
}

struct turn_on {
	struct v5_set	*set;
	unsigned int	types;		/* QTYPE_MASK_ */
	uint64_t	next;		/* block of the quota, or file */
	bool		end;
	advfs5_cell_t	c;

	/* Of a new quota file */
	struct v5_quota	*q;
	int		type;
	uint64_t	cell;
	uint32_t	reuse;
};

/* The record of the fileset. This is in all these transactions, as the end of
 * one that changes nothing would not call done(). */
static advfs5_fileset_t *txn_set(struct v5_txn *t, struct v5_set *set)
{
	const struct advfs5_cell_owner owner = {
		.file = ADVFS5_DIRECTORY_FILE(set->num), .reuse = set->reuse };
	advfs5_cell_t *c = advfs_v5_txn_cell(t, set->cell, &owner);

	return c ? (advfs5_fileset_t *)advfs5_cellrec_find(c,
	    ADVFS5_CR_FILESET) : NULL;
}

/* A quota file without blocks */
static int make_txn(struct v5_txn *t, void *arg)
{
	struct turn_on *a = arg;
	struct advfs5_cell_owner owner = { .fileset = a->set->num,
		.file = quota_file(a->type) };
	struct timespec64 now;
	advfs5_filenum_t *num;
	advfs5_cell_t *c;
	advfs5_file_t *f;

	num = advfs_v5_txn_num(t, a->set, owner.file);
	if (!num)
		return -EIO;
	advfs_v5_txn_keep_reserve(t);
	owner.reuse = ADVFS_R32(num->reuse) + 1;
	c = advfs_v5_new_cell(t, &owner, 0, &a->cell);
	if (!c)
		return -EIO;
	a->reuse = owner.reuse;
	num->reuse = ADVFS_W32(owner.reuse);
	num->cell = ADVFS_W64(a->cell);
	ktime_get_real_ts64(&now);
	f = advfs5_cellrec_add(c, ADVFS5_CR_FILE, sizeof(*f));
	f->mode = ADVFS_W16(S_IFREG | 0600);
	f->nlink = ADVFS_W32(1);
	f->btime = ADVFS_W64(now.tv_sec);
	f->btime_ns = ADVFS_W32(now.tv_nsec);
	f->atime = f->mtime = f->ctime = f->btime;
	f->atime_ns = f->mtime_ns = f->ctime_ns = f->btime_ns;
	return 0;
}

static void make_done(void *arg)
{
	struct turn_on *a = arg;
	struct v5_quota *q = a->q;

	q->cell = a->cell;
	q->reuse = a->reuse;
	q->map.owner = (struct advfs5_blk_owner){ .magic = ADVFS5_BLK_TREE,
		.fileset = a->set->num, .file = quota_file(a->type),
		.reuse = a->reuse };
	q->grace.blks = q->grace.files = ADVFS5_QUOTA_GRACE;
}

/* Nobody uses anything. Limits stay. */
static int clear_txn(struct v5_txn *t, void *arg)
{
	struct turn_on *a = arg;
	struct super_block *sb = advfs_v5_txn_sb(t);
	const uint32_t per = quota_per_blk(sb);
	const uint64_t last = div_u64(U32_MAX, per);
	uint64_t pos = a->q->next;
	uint32_t n, i;
	int err;

	if (!txn_set(t, a->set))
		return -EIO;
	for (n = 0; pos <= last && n < COUNT_FILES &&
	    !advfs_v5_txn_half_full(t); n++) {
		struct advfs5_blk_owner owner = quota_owner(a->q, pos);
		struct advfs5_extent x;
		advfs5_quota_t *e;
		void *blk;

		err = advfs_v5_lookup(sb, &a->q->map, pos, &x);
		if (err)
			return err;
		if (!x.vd) {
			pos = x.off + x.len;
			continue;
		}
		blk = advfs_v5_txn_map_get(t, &a->q->map, &owner);
		if (!blk)
			return -EIO;
		e = blk + sizeof(advfs5_blk_t);
		for (i = 0; i < per; i++)
			advfs5_quota_clear(&e[i], pos * per + i);
		pos++;
	}
	a->next = pos;
	a->end = pos > last;
	return 0;
}

static void clear_done(void *arg)
{
	struct turn_on *a = arg;

	a->q->next = a->next;
	if (a->end) {
		a->q->next = 0;
		a->q->state = V5_QUOTA_COUNT;
	}
}

static int count_file(struct v5_txn *t, struct turn_on *a, uint64_t file,
    const advfs5_filenum_t *e)
{
	const struct advfs5_cell_owner owner = { .fileset = a->set->num,
		.file = file, .reuse = ADVFS_R32(e->reuse) };
	const advfs5_file_t *f;
	int type, err;

	/* Quotas are not files of anybody */
	if (!e->cell || (file != ADVFS5_FILE_ROOT && file < ADVFS5_FILE_FIRST))
		return 0;
	err = advfs_v5_txn_read_cell(t, ADVFS_R64(e->cell), &owner, &a->c);
	if (err)
		return err;
	f = advfs5_cellrec_find(&a->c, ADVFS5_CR_FILE);
	if (!f)
		return -EOPNOTSUPP;	/* of a newer version */
	/* These are the ids of many files, and nobody else has a transaction now */
	for (type = 0; type < V5_QUOTAS && !err; type++) {
		if (!(a->types & BIT(type)))
			continue;
		change_use(t, &a->set->quota[type],
		    ADVFS_R32(type == USRQUOTA ? f->uid :
		    type == GRPQUOTA ? f->gid : f->project), 1,
		    ADVFS_R64(f->blks));
		err = advfs_v5_txn_err(t);
	}
	return err;
}

/* Add the next files. After the last one everything is counted. */
static int count_txn(struct v5_txn *t, void *arg)
{
	struct turn_on *a = arg;
	struct super_block *sb = advfs_v5_txn_sb(t);
	const uint32_t blk_size = V5_SB(sb)->blk_size;
	const uint32_t per = advfs5_per_blk(blk_size,
	    sizeof(advfs5_filenum_t));
	struct advfs5_blk_owner owner = { .magic = ADVFS5_BLK_FILES,
		.file = ADVFS5_DIRECTORY_FILE(a->set->num),
		.reuse = a->set->reuse };
	advfs5_fileset_t *f = txn_set(t, a->set);
	uint64_t file = a->next;
	uint32_t n = 0, i;
	int type;

	if (!f)
		return -EIO;
	advfs_v5_txn_keep_reserve(t);
	a->end = false;
	while (n < COUNT_FILES && !advfs_v5_txn_half_full(t)) {
		const advfs5_filenum_t *e;
		struct buffer_head *bh;
		int err = 0;

		owner.pos = advfs5_filenum_blk(blk_size, file, &i);
		if (owner.pos >= a->set->dir_blks) {
			a->end = true;
			break;
		}
		e = advfs_v5_txn_peek(t, &a->set->dir, &owner, &bh);
		if (!e)
			return -EIO;
		e = (const void *)e + sizeof(advfs5_blk_t);
		for (; i < per && n < COUNT_FILES && !err &&
		    !advfs_v5_txn_half_full(t); i++, file++, n++)
			err = count_file(t, a, file, &e[i]);
		brelse(bh);
		if (err)
			return err;
	}
	a->next = file;
	for (type = 0; a->end && type < V5_QUOTAS; type++)
		if (a->types & BIT(type))
			f->flags |= ADVFS_W32(quota_mark[type]);
	return 0;
}

static void count_done(void *arg)
{
	struct turn_on *a = arg;
	int type;

	for (type = 0; type < V5_QUOTAS; type++) {
		struct v5_quota *q = &a->set->quota[type];

		if (!(a->types & BIT(type)))
			continue;
		q->next = a->next;
		if (a->end)
			WRITE_ONCE(q->state, V5_QUOTA_ON);
	}
}

#define FLUSH_TRIES	4

/* The caller has s_umount, so that no other thread can write the data if there is no
 * room for this one, or for them */
static int run_step(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, struct turn_on *a)
{
	struct v5_sb *vs = V5_SB(sb);
	unsigned int tries = 0;
	bool again;
	int err;

	do {
		err = advfs_v5_run(sb, fn, done, a);
		again = err == -ENOSPC && tries++ < FLUSH_TRIES;
		if (again || READ_ONCE(vs->want_flush)) {
			WRITE_ONCE(vs->want_flush, false);
			advfs_v5_flush_data(sb);
			WRITE_ONCE(vs->count_flushes, vs->count_flushes + 1);
		}
	} while (again);
	return err;
}

/* Until there is nothing more to do */
static int run_steps(struct super_block *sb, advfs_v5_txn_fn fn,
    advfs_v5_done_fn done, struct turn_on *a)
{
	unsigned long flushed = jiffies;
	bool flush;
	int err;

	a->end = false;
	do {
		/* Writeback skips a superblock whose s_umount is taken, so whoever writes
		 * waits at the limit for dirty pages until somebody does it */
		flush = time_after(jiffies, flushed + HZ);
		if (flush)
			WRITE_ONCE(V5_SB(sb)->want_flush, true);
		err = run_step(sb, fn, done, a);
		if (flush)
			flushed = jiffies;
		if (!err && fatal_signal_pending(current))
			err = a->end ? 0 : -EINTR;
		cond_resched();
	} while (!err && !a->end);
	return err;
}

static int prepare(struct super_block *sb, struct turn_on *a, int type)
{
	struct v5_quota *q = &a->set->quota[type];
	int err = 0;

	a->q = q;
	a->type = type;
	if (!q->cell) {
		err = load_file(sb, a->set, type, &a->c);
		if (err == -ENOENT)
			err = run_step(sb, make_txn, make_done, a);
	}
	if (err)
		return err;
	q->next = 0;
	return run_steps(sb, clear_txn, clear_done, a);
}

static unsigned int types_of(unsigned int flags)
{
	return (flags & (FS_QUOTA_UDQ_ACCT | FS_QUOTA_UDQ_ENFD) ?
	    QTYPE_MASK_USR : 0) |
	    (flags & (FS_QUOTA_GDQ_ACCT | FS_QUOTA_GDQ_ENFD) ?
	    QTYPE_MASK_GRP : 0) |
	    (flags & (FS_QUOTA_PDQ_ACCT | FS_QUOTA_PDQ_ENFD) ?
	    QTYPE_MASK_PRJ : 0);
}

/* Use is only counted together with its limits */
static int v5_quota_enable(struct super_block *sb, unsigned int flags)
{
	struct v5_set *set = quota_set(sb, true);
	struct turn_on *a;
	int type, err = 0;

	if (IS_ERR(set))
		return PTR_ERR(set);
	if (sb_rdonly(sb) || set->read_only)
		return -EROFS;
	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	a->set = set;
	a->types = types_of(flags);
	for (type = 0; type < V5_QUOTAS; type++)
		if (set->quota[type].state == V5_QUOTA_ON)
			a->types &= ~BIT(type);
	WRITE_ONCE(V5_SB(sb)->counting, true);
	for (type = 0; type < V5_QUOTAS && !err; type++)
		if (a->types & BIT(type))
			err = prepare(sb, a, type);
	a->next = 0;
	if (!err && a->types)
		err = run_steps(sb, count_txn, count_done, a);
	WRITE_ONCE(V5_SB(sb)->counting, false);
	if (err) {
		/* The next time counts from the start */
		down_write(&V5_SB(sb)->txn_sem);
		for (type = 0; type < V5_QUOTAS; type++)
			if (a->types & BIT(type))
				WRITE_ONCE(set->quota[type].state,
				    V5_QUOTA_OFF);
		up_write(&V5_SB(sb)->txn_sem);
	}
	kfree(a);
	advfs_v5_quota_show(sb, set);
	return err ? err : advfs_log5_force(&V5_SB(sb)->log);
}

struct turn_off {
	struct v5_set	*set;
	unsigned int	types;
};

static int off_txn(struct v5_txn *t, void *arg)
{
	const struct turn_off *a = arg;
	advfs5_fileset_t *f = txn_set(t, a->set);
	int type;

	for (type = 0; f && type < V5_QUOTAS; type++)
		if (a->types & BIT(type))
			f->flags &= ~ADVFS_W32(quota_mark[type]);
	return 0;
}

static void off_done(void *arg)
{
	const struct turn_off *a = arg;
	int type;

	for (type = 0; type < V5_QUOTAS; type++)
		if (a->types & BIT(type))
			WRITE_ONCE(a->set->quota[type].state, V5_QUOTA_OFF);
}

static int v5_quota_disable(struct super_block *sb, unsigned int flags)
{
	struct turn_off a = { .set = quota_set(sb, true),
		.types = types_of(flags) };
	int err;

	if (IS_ERR(a.set))
		return PTR_ERR(a.set);
	if (sb_rdonly(sb) || a.set->read_only)
		return -EROFS;
	err = advfs_v5_run(sb, off_txn, off_done, &a);
	advfs_v5_quota_show(sb, a.set);
	return err ? err : advfs_log5_force(&V5_SB(sb)->log);
}

/* ------------------------------------------------------------------ */
/* Limits and use for programs                                        */
/* ------------------------------------------------------------------ */

static int v5_quota_sync(struct super_block *sb, int type)
{
	return V5_SB(sb)->slots ? advfs_log5_force(&V5_SB(sb)->log) : 0;
}

static int v5_get_state(struct super_block *sb, struct qc_state *state)
{
	struct v5_set *set = quota_set(sb, false);
	int type;

	if (IS_ERR(set))
		return PTR_ERR(set);
	memset(state, 0, sizeof(*state));
	for (type = 0; type < V5_QUOTAS; type++) {
		const struct v5_quota *q = &set->quota[type];
		struct qc_type_state *s = &state->s_state[type];

		if (READ_ONCE(q->state) != V5_QUOTA_ON)
			continue;
		s->flags = QCI_SYSFILE | QCI_ACCT_ENABLED |
		    QCI_LIMITS_ENFORCED;
		s->spc_timelimit = min_t(uint64_t, READ_ONCE(q->grace.blks),
		    U32_MAX);
		s->ino_timelimit = min_t(uint64_t, READ_ONCE(q->grace.files),
		    U32_MAX);
		s->ino = quota_file(type);
	}
	return 0;
}

struct set_limits {
	struct v5_quota		*q;
	uint32_t		id;
	const struct qc_dqblk	*d;
	const struct qc_info	*info;
	struct advfs5_quota_grace grace;
	uint32_t		blk_bits;
};

static int grace_txn(struct v5_txn *t, void *arg)
{
	struct set_limits *a = arg;
	advfs5_quota_t *e;

	advfs_v5_txn_keep_reserve(t);
	e = txn_entry(t, a->q, 0, true);
	if (!e)
		return -EIO;
	if (a->info->i_fieldmask & QC_SPC_TIMER)
		e->blks_until = ADVFS_W64(a->info->i_spc_timelimit);
	if (a->info->i_fieldmask & QC_INO_TIMER)
		e->files_until = ADVFS_W64(a->info->i_ino_timelimit);
	a->grace = advfs5_quota_get_grace(e);
	return 0;
}

static void grace_done(void *arg)
{
	struct set_limits *a = arg;

	WRITE_ONCE(a->q->grace.blks, a->grace.blks);
	WRITE_ONCE(a->q->grace.files, a->grace.files);
}

static int v5_set_info(struct super_block *sb, int type, struct qc_info *info)
{
	struct set_limits a = { .q = quota_on(sb, type), .info = info };

	if (IS_ERR(a.q))
		return PTR_ERR(a.q);
	if (info->i_fieldmask & ~(QC_SPC_TIMER | QC_INO_TIMER | QC_FLAGS) ||
	    (info->i_fieldmask & QC_FLAGS &&
	    info->i_flags & QCI_ROOT_SQUASH))
		return -EINVAL;
	return advfs_v5_run(sb, grace_txn, grace_done, &a);
}

static int limits_txn(struct v5_txn *t, void *arg)
{
	const struct set_limits *a = arg;
	const struct qc_dqblk *d = a->d;
	const uint32_t round = (1U << a->blk_bits) - 1;
	advfs5_quota_t *e;

	advfs_v5_txn_keep_reserve(t);
	e = txn_entry(t, a->q, a->id, true);
	if (!e)
		return -EIO;
	if (d->d_fieldmask & QC_SPC_HARD)
		e->blks_hard = ADVFS_W64((d->d_spc_hardlimit >> a->blk_bits) +
		    !!(d->d_spc_hardlimit & round));
	if (d->d_fieldmask & QC_SPC_SOFT)
		e->blks_soft = ADVFS_W64((d->d_spc_softlimit >> a->blk_bits) +
		    !!(d->d_spc_softlimit & round));
	if (d->d_fieldmask & QC_INO_HARD)
		e->files_hard = ADVFS_W64(d->d_ino_hardlimit);
	if (d->d_fieldmask & QC_INO_SOFT)
		e->files_soft = ADVFS_W64(d->d_ino_softlimit);
	/* Its times are the grace times, and nobody looks at its limits */
	if (!a->id)
		return 0;
	advfs5_quota_new_limits(e, ktime_get_real_seconds(), &a->q->grace);
	/* A time makes no sense without being over the limit */
	if (d->d_fieldmask & QC_SPC_TIMER && e->blks_until)
		e->blks_until = ADVFS_W64(max(d->d_spc_timer, 1LL));
	if (d->d_fieldmask & QC_INO_TIMER && e->files_until)
		e->files_until = ADVFS_W64(max(d->d_ino_timer, 1LL));
	return 0;
}

static int v5_set_dqblk(struct super_block *sb, struct kqid qid,
    struct qc_dqblk *d)
{
	struct set_limits a = { .q = quota_on(sb, qid.type), .d = d,
		.id = from_kqid(&init_user_ns, qid),
		.blk_bits = V5_SB(sb)->blk_bits };

	if (IS_ERR(a.q))
		return PTR_ERR(a.q);
	if (d->d_fieldmask & ~(QC_LIMIT_MASK | QC_SPC_TIMER | QC_INO_TIMER) ||
	    d->d_fieldmask & (QC_RT_SPC_HARD | QC_RT_SPC_SOFT))
		return -EINVAL;
	/* Grace times are set with v5_set_info() */
	if (!a.id && d->d_fieldmask & QC_TIMER_MASK)
		return -EINVAL;
	return advfs_v5_run(sb, limits_txn, NULL, &a);
}

static void fill_dqblk(struct super_block *sb, const advfs5_quota_t *e,
    uint32_t id, struct qc_dqblk *d)
{
	const uint32_t bits = V5_SB(sb)->blk_bits;

	memset(d, 0, sizeof(*d));
	d->d_space = ADVFS_R64(e->blks) << bits;
	d->d_ino_count = ADVFS_R64(e->files);
	d->d_spc_hardlimit = ADVFS_R64(e->blks_hard) << bits;
	d->d_spc_softlimit = ADVFS_R64(e->blks_soft) << bits;
	d->d_ino_hardlimit = ADVFS_R64(e->files_hard);
	d->d_ino_softlimit = ADVFS_R64(e->files_soft);
	if (id) {
		d->d_spc_timer = ADVFS_R64(e->blks_until);
		d->d_ino_timer = ADVFS_R64(e->files_until);
	}
}

static int v5_get_dqblk(struct super_block *sb, struct kqid qid,
    struct qc_dqblk *d)
{
	struct v5_quota *q = quota_on(sb, qid.type);
	uint32_t id = from_kqid(&init_user_ns, qid);
	advfs5_quota_t e;
	int err;

	if (IS_ERR(q))
		return PTR_ERR(q);
	err = read_entry(sb, q, id, &e);
	if (!err)
		fill_dqblk(sb, &e, id, d);
	return err;
}

/* The next id that uses something or has a limit */
static int v5_get_nextdqblk(struct super_block *sb, struct kqid *qid,
    struct qc_dqblk *d)
{
	struct v5_quota *q = quota_on(sb, qid->type);
	const uint32_t per = quota_per_blk(sb);
	uint64_t id = from_kqid(&init_user_ns, *qid);
	int err;

	if (IS_ERR(q))
		return PTR_ERR(q);
	while (id < U32_MAX) {	/* that is no id */
		struct advfs5_blk_owner owner;
		const advfs5_quota_t *e;
		struct advfs5_extent x;
		struct buffer_head *bh;
		uint32_t i;

		cond_resched();
		if (fatal_signal_pending(current))
			return -EINTR;
		owner = quota_owner(q, div_u64_rem(id, per, &i));
		err = advfs_v5_lookup(sb, &q->map, owner.pos, &x);
		if (err)
			return err;
		if (!x.vd) {
			if (x.off + x.len > U32_MAX / per)
				break;
			id = (x.off + x.len) * per;
			continue;
		}
		bh = advfs_v5_map_bread(sb, &q->map, &owner);
		if (IS_ERR(bh))
			return PTR_ERR(bh);
		e = (const void *)(bh->b_data + sizeof(advfs5_blk_t));
		lock_buffer(bh);
		for (; i < per && id < U32_MAX; i++, id++) {
			fill_dqblk(sb, &e[i], id, d);
			if (d->d_space || d->d_ino_count ||
			    d->d_spc_hardlimit || d->d_spc_softlimit ||
			    d->d_ino_hardlimit || d->d_ino_softlimit)
				break;
		}
		unlock_buffer(bh);
		brelse(bh);
		if (i < per && id < U32_MAX) {
			*qid = make_kqid(&init_user_ns, qid->type, id);
			return 0;
		}
	}
	return -ENOENT;
}

/* A folder of a project is as large as the limit of the project */
void advfs_v5_quota_statfs(struct inode *inode, struct kstatfs *buf)
{
	const struct v5_inode *vi = V5_I(inode);
	struct v5_quota *q = &vi->set->quota[PRJQUOTA];
	advfs5_quota_t e;
	uint64_t most, use;

	if (READ_ONCE(q->state) != V5_QUOTA_ON || !vi->project ||
	    !(vi->flags & ADVFS5_FL_PROJINHERIT) ||
	    read_entry(inode->i_sb, q, vi->project, &e))
		return;
	most = min_not_zero(ADVFS_R64(e.blks_soft), ADVFS_R64(e.blks_hard));
	use = ADVFS_R64(e.blks);
	if (most && most < buf->f_blocks) {
		buf->f_blocks = most;
		buf->f_bfree = min(buf->f_bfree, most - min(use, most));
		buf->f_bavail = min(buf->f_bavail, buf->f_bfree);
	}
	most = min_not_zero(ADVFS_R64(e.files_soft), ADVFS_R64(e.files_hard));
	use = ADVFS_R64(e.files);
	if (most && most < buf->f_files) {
		buf->f_files = most;
		buf->f_ffree = min(buf->f_ffree, most - min(use, most));
	}
}

const struct quotactl_ops advfs_v5_quotactl_ops = {
	.quota_enable	= v5_quota_enable,
	.quota_disable	= v5_quota_disable,
	.quota_sync	= v5_quota_sync,
	.set_info	= v5_set_info,
	.get_state	= v5_get_state,
	.get_dqblk	= v5_get_dqblk,
	.get_nextdqblk	= v5_get_nextdqblk,
	.set_dqblk	= v5_set_dqblk,
};
