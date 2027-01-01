/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * recover <volume>...: HP's own recovery of a domain from its log.
 *
 * ftx_recovery.c, ftx_routines.c and ms_logger.c are those of the Tru64 UNIX
 * kernel.  Here is what they need around them: a reader for the maps of files,
 * and pages of the volumes in memory.  The volumes are written at the end, and
 * only if everything went well.
 *
 * Exit status: 0 done, 1 HP's code found the log or the domain damaged, 2 this
 * program cannot do it, 3 writing the volumes failed, so they can have a part
 * of the changes.
 */
#include <msfs/ms_public.h>
#include <msfs/ms_privates.h>
#include <msfs/ftx_privates.h>
#include <msfs/bs_ods.h>
#include <msfs/bs_domain.h>
#include <msfs/ms_logger.h>
#include <sys/mman.h>

struct page {
	int vdi;
	uint32T blk;
	char *addr;
	int log;
};

struct image {
	int fd;
	char *map;
	char *old;		/* before the replay */
	size_t blks;
	char *dirty;		/* a byte for each page of the volume */
};

static struct image images[BS_MAX_VDI];		/* by volume index - 1 */
static domainT dom;
static bfSetT root_set;
static const bfTagT root_tag = { -2, 0 };	/* staticRootTagDirTag */
static char **log_pages;
static int changed, bad;

/* What HP's code wants to have, without a meaning here */
long fake_uc = 1 << 20;
unsigned int AdvfsEnableAsserts = 1;
unsigned TrFlags;
int MountWriteDelay;
advfsLockStatsT *AdvfsLockStats;
char *SadFmt0 = "%s", *SadFmt1 = "%s", *SadFmt2 = "%s";
logRecAddrT logEndOfRecords = { 0xffffffff, 0xffffffff, 0 };
logRecAddrT logNilRecord;
bfMCIdT bsNilMCId;
bsUnpinModeT BS_DIRTY = { BS_CACHE_IT, BS_MOD_LAZY };
bsUnpinModeT BS_WRITETHRU = { BS_CACHE_IT, BS_MOD_SYNC };
bsUnpinModeT BS_CLEAN = { BS_CACHE_IT, BS_NOMOD };
bsUnpinModeT BS_LOG = { BS_CACHE_IT, BS_LOG_PAGE };

static void
cannot(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fputs("recover: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	exit(2);
}

/* Maps of files, from the pages in memory */

static bsMPgT *
meta_page(int vdi, uint32T page, int rsvd);

static bsMCT *
cell(int vdi, bfMCIdT id, int rsvd)
{
	bsMPgT *pg = meta_page(vdi, id.page, rsvd);

	return pg == NULL || id.cell >= BSPG_CELLS ? NULL :
	    &pg->bsMCA[id.cell];
}

static void *
find_rec(bsMCT *mc, int type, int size)
{
	bsMRT *r = (bsMRT *)mc->bsMR0;
	char *end = mc->bsMR0 + BSC_R_SZ;

	while ((char *)(r + 1) <= end && r->type != 0 &&
	    r->bCnt >= sizeof(*r) && (char *)r + r->bCnt <= end) {
		if (r->type == type)
			return r->bCnt < sizeof(*r) + size ? NULL : r + 1;
		r = NEXT_MREC(r);
	}
	return NULL;
}

/* How many extents of a record can count: xCnt of them, if there is room */
static int
xtnts_max(void *rec, void *xa, int cnt)
{
	bsMRT *r = (bsMRT *)rec - 1;
	int room = ((char *)r + r->bCnt - (char *)xa) / (int)sizeof(bsXtntT);

	return cnt < room ? cnt : room;
}

/* 1 if the page is in these extents, 0 if it is behind them, -1 for a hole */
static int
in_xtnts(bsXtntT *xa, int cnt, uint32T page, uint32T *blk)
{
	int i;

	for (i = 0; i + 1 < cnt; i++)
		if (page >= xa[i].bsPage && page < xa[i + 1].bsPage) {
			if (xa[i].vdBlk >= (uint32T)-2)
				return -1;
			*blk = xa[i].vdBlk +
			    (page - xa[i].bsPage) * ADVFS_PGSZ_IN_BLKS;
			return 1;
		}
	return 0;
}

/* The place of a page of the file with this primary mcell */
static int
find_page(int vdi, bfMCIdT id, int rsvd, uint32T page, int *pvdi,
    uint32T *blk)
{
	bsMCT *mc = cell(vdi, id, rsvd);
	bsXtntRT *x;
	uint32T next;
	int n, rc;

	if (mc == NULL ||
	    (x = find_rec(mc, BSR_XTNTS, sizeof(*x))) == NULL)
		return 0;
	if (x->type != BSXMT_APPEND)
		cannot("a striped file is in the way");
	*pvdi = vdi;
	if (rsvd || dom.dmnVersion >= FIRST_XTNT_IN_PRIM_MCELL_VERSION) {
		rc = in_xtnts(x->firstXtnt.bsXA, xtnts_max(x,
		    x->firstXtnt.bsXA, x->firstXtnt.xCnt), page, blk);
		if (rc != 0)
			return rc > 0;
	}
	next = x->chainVdIndex;
	id = x->chainMCId;
	for (n = 0; id.page != 0 || id.cell != 0; n++) {
		bsShadowXtntT *s;
		bsXtraXtntRT *t;

		if (n > 1000000)
			cannot("the map of a file is a circle");
		/* Old chains leave out the volume, if it is the same */
		if (next != 0)
			vdi = next;
		if ((mc = cell(vdi, id, rsvd)) == NULL)
			return 0;
		*pvdi = vdi;
		rc = 0;
		if ((s = find_rec(mc, BSR_SHADOW_XTNTS, 8)) != NULL)
			rc = in_xtnts(s->bsXA, xtnts_max(s, s->bsXA, s->xCnt),
			    page, blk);
		else if ((t = find_rec(mc, BSR_XTRA_XTNTS, 4)) != NULL)
			rc = in_xtnts(t->bsXA, xtnts_max(t, t->bsXA, t->xCnt),
			    page, blk);
		if (rc != 0)
			return rc > 0;
		next = mc->nextVdIndex;
		id = mc->nextMCId;
	}
	return 0;
}

static char *
page_addr(int vdi, uint32T blk)
{
	struct image *im;

	if (vdi < 1 || vdi > BS_MAX_VDI || (im = &images[vdi - 1])->map == NULL)
		return NULL;
	if (blk % ADVFS_PGSZ_IN_BLKS != 0 ||
	    (size_t)blk + ADVFS_PGSZ_IN_BLKS > im->blks)
		return NULL;
	return im->map + (size_t)blk * BS_BLKSIZE;
}

/* The same page as it was before the replay */
static char *
old_addr(int vdi, uint32T blk)
{
	char *now = page_addr(vdi, blk);

	return now ? images[vdi - 1].old + (now - images[vdi - 1].map) : NULL;
}

/*
 * A page of the BMT, or of the RBMT for reserved files. The kernel reads the
 * maps of the reserved files when it opens the domain, and no pass of the
 * recovery reads them again. So the maps are those from before the replay.
 */
static bsMPgT *
meta_page(int vdi, uint32T page, int rsvd)
{
	static int depth;
	bfMCIdT id;
	uint32T blk;
	int pvdi, ok;

	if (page == 0 && !rsvd && !RBMT_THERE(&dom))
		return (bsMPgT *)page_addr(vdi, MSFS_RESERVED_BLKS);
	if (page == 0 && rsvd)
		return (bsMPgT *)old_addr(vdi, MSFS_RESERVED_BLKS);
	id.page = 0;
	id.cell = RBMT_THERE(&dom) && !rsvd ? BFM_BMT : BFM_RBMT;
	if (++depth > 1000)
		cannot("the map of the BMT needs itself");
	ok = find_page(vdi, id, 1, page, &pvdi, &blk);
	depth--;
	if (!ok)
		return NULL;
	return (bsMPgT *)(rsvd ? old_addr(pvdi, blk) : page_addr(pvdi, blk));
}

static bfAccessT *
new_access(int vdi, bfMCIdT id, bfTagT tag, bfSetT *set)
{
	bfAccessT *a = calloc(1, sizeof(*a));

	a->dmnP = &dom;
	a->bfSetp = set;
	a->tag = tag;
	a->primVdIndex = vdi;
	a->primMCId = id;
	a->bfState = BSRA_VALID;
	a->dataSafety = BFD_FTX_AGENT;
	return a;
}

static bfAccessT *
rsvd_file(int vdi, int kind)
{
	bfMCIdT id;
	bfTagT tag;

	id.page = 0;
	id.cell = kind;
	tag.num = -(vdi * BFM_RSVD_TAGS + kind);
	tag.seq = 0;
	return new_access(vdi, id, tag, &root_set);
}

/* Look for a tag in a tag directory */
static bfAccessT *
open_tag(bfAccessT *dir, bfTagT tag, bfSetT *set)
{
	bsTDirPgT *pg;
	bsTMapT *m;
	bsMCT *mc;
	bsBfAttrT *attr;
	bfAccessT *a;
	uint32T blk;
	int vdi;

	if (!find_page(dir->primVdIndex, dir->primMCId,
	    (signed)dir->tag.num < 0, tag.num / BS_TD_TAGS_PG, &vdi, &blk) ||
	    (pg = (bsTDirPgT *)page_addr(vdi, blk)) == NULL)
		return NULL;
	m = &pg->tMapA[tag.num % BS_TD_TAGS_PG];
	if (m->tm_u.tm_s3.seqNo != tag.seq ||
	    (m->tm_u.tm_s3.seqNo & BS_TD_IN_USE) == 0)
		return NULL;
	vdi = m->tm_u.tm_s3.vdIndex;
	mc = cell(vdi, m->tm_u.tm_s3.bfMCId, 0);
	if (mc == NULL || !BS_BFTAG_EQL(mc->tag, tag) ||
	    (attr = find_rec(mc, BSR_ATTR, sizeof(*attr))) == NULL)
		return NULL;
	/* As in bs_map_bf(): a file that is being deleted is still changed */
	if (attr->state != BSRA_VALID && attr->state != BSRA_DELETING)
		return NULL;
	a = new_access(vdi, m->tm_u.tm_s3.bfMCId, tag, set);
	a->dataSafety = attr->cl.dataSafety;
	return a;
}

/* What HP's code calls */

statusT
bs_refpg(bfPageRefHT *h, void **addr, bfAccessT *a, unsigned long page,
    bfPageRefHintT hint)
{
	struct page *p = calloc(1, sizeof(*p));

	if (!find_page(a->primVdIndex, a->primMCId, (signed)a->tag.num < 0,
	    page, &p->vdi, &p->blk)) {
		free(p);
		return E_PAGE_NOT_MAPPED;
	}
	p->addr = page_addr(p->vdi, p->blk);
	if (p->addr == NULL) {
		free(p);
		return EIO;
	}
	/* The logger takes the LSNs out of a page; the volume keeps them */
	if (a == dom.logAccessp) {
		if (page >= dom.ftxLogPgs)
			cannot("the log has no page %lu", page);
		if (log_pages[page] == NULL) {
			log_pages[page] = malloc(ADVFS_PGSZ);
			memcpy(log_pages[page], p->addr, ADVFS_PGSZ);
		}
		p->addr = log_pages[page];
		p->log = 1;
	}
	*h = (bfPageRefHT)p;
	*addr = p->addr;
	return EOK;
}

statusT
bs_derefpg(bfPageRefHT h, bfPageCacheHintT hint)
{
	free((void *)h);
	return EOK;
}

statusT
bs_pinpg_int(bfPageRefHT *h, void **addr, bfAccessT *a, unsigned long page,
    bfPageRefHintT hint, int flag)
{
	return bs_refpg(h, addr, a, page, hint);
}

statusT
bs_unpinpg(bfPageRefHT h, logRecAddrT la, bsUnpinModeT mode)
{
	struct page *p = (struct page *)h;

	if (p->log)
		cannot("HP's code writes to the log");
	if (mode.rlsMode != BS_NOMOD)
		images[p->vdi - 1].dirty[p->blk / ADVFS_PGSZ_IN_BLKS] = 1;
	free(p);
	return EOK;
}

statusT
rbf_bfs_open(bfSetT **setp, bfSetIdT id, uint32T options, ftxHT ftx)
{
	bfSetT *s;

	/* The tag directories of the filesets are files of this one */
	if (BS_BFTAG_EQL(id.dirTag, root_tag)) {
		root_set.dirBfAp = dom.bfSetDirAccp;
		*setp = &root_set;
		return EOK;
	}
	s = calloc(1, sizeof(*s));
	s->dmnP = &dom;
	s->bfSetId = id;
	s->dirBfAp = open_tag(dom.bfSetDirAccp, id.dirTag, &root_set);
	if (s->dirBfAp == NULL) {
		free(s);
		return E_NO_SUCH_BF_SET;
	}
	*setp = s;
	return EOK;
}

void
bs_bfs_close(bfSetT *s, ftxHT ftx, uint32T options)
{
	if (s == &root_set)
		return;
	free(s->dirBfAp);
	free(s);
}

statusT
bs_access(bfAccessT **a, bfTagT tag, bfSetT *s, ftxHT ftx, uint32T options,
    struct mount *mp, struct vnode **vp)
{
	*a = open_tag(s->dirBfAp, tag, s);
	return *a == NULL ? ENO_SUCH_TAG : EOK;
}

statusT
bs_close(bfAccessT *a, int options)
{
	if (a != dom.logAccessp)
		free(a);
	return EOK;
}

statusT
bfm_open_ms(bfAccessT **a, domainT *d, int vdi, bfdBfMetaT kind)
{
	*a = dom.logAccessp;
	return EOK;
}

vdT *
vd_htop_if_valid(vdIndexT vdi, domainT *d, int bump, int zombie)
{
	return vdi < 1 || vdi > BS_MAX_VDI ? NULL : d->vdpTbl[vdi - 1];
}

statusT
bs_domain_access(domainT **d, bfDomainIdT id, int check)
{
	*d = &dom;
	return EOK;
}

void bs_domain_close(domainT *d) { }
void bs_bfdmn_flush(domainT *d) { }
int bs_bfdmn_flush_sync(domainT *d) { return 0; }

void
domain_panic(domainT *d, char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("domain panic: ");
	vprintf(fmt, ap);
	printf("\n");
	d->dmn_panic = 1;
	bad = 1;
}

void
advfs_sad(char *file, int line, char *fmt, char *msg, long a, long b, long c)
{
	printf("system panic: %s:%d: %s %ld %ld\n", file, line, msg, a, b);
	exit(1);
}

char *
_ms_malloc(unsigned size, int line, char *file, int flag, int rad)
{
	return calloc(1, size);
}

void _ms_free(void *p, int line, char *file) { free(p); }

/*
 * A transaction that was not finished has to be undone, or its rest has to be
 * done.  That is the work of the rest of the kernel, which is not here.
 */
void
__wrap_ftx_fail_2(ftxHT h, unsigned pass)
{
	struct ftx *f = dom.ftxTbld.tablep[h.hndl - 1].ftxp;

	cannot("transaction %#x is not finished, it has to be undone from "
	    "level %d", f->lrh.ftxId, f->currLvl);
}

statusT
__wrap_log_donerec_nunpin(ftxStateT *f, domainT *d, lrDescT *l)
{
	cannot("HP's code writes to the log");
}

static void
work_of_agent(ftxHT h, int size, void *rec)
{
	struct ftx *f = dom.ftxTbld.tablep[h.hndl - 1].ftxp;

	cannot("transaction %#x is not finished, it needs an agent",
	    f->lrh.ftxId);
}

static void
open_volume(const char *path)
{
	struct image im;
	struct stat st;
	bsMPgT *pg;
	bsMCT *mc;
	bsVdAttrT *vd = NULL;
	bsDmnAttrT *da = NULL;
	bsDmnMAttrT *ma = NULL;
	vdT *v;
	int i;

	im.fd = open(path, O_RDWR);
	if (im.fd < 0 || fstat(im.fd, &st) != 0)
		cannot("%s: %s", path, strerror(errno));
	im.blks = st.st_size / BS_BLKSIZE;
	if (im.blks < 100)
		cannot("%s is too small", path);
	im.map = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE,
	    im.fd, 0);
	if (im.map == MAP_FAILED)
		cannot("%s: %s", path, strerror(errno));
	/* Changes only get into the file at the end */
	im.old = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, im.fd, 0);
	if (im.old == MAP_FAILED)
		cannot("%s: %s", path, strerror(errno));
	im.dirty = calloc(im.blks / ADVFS_PGSZ_IN_BLKS + 1, 1);
	pg = (bsMPgT *)(im.map + MSFS_RESERVED_BLKS * BS_BLKSIZE);
	if (pg->megaVersion != 3 && pg->megaVersion != 4)
		cannot("%s has version %d", path, pg->megaVersion);
	if (dom.dmnVersion != 0 && dom.dmnVersion != pg->megaVersion)
		cannot("the volumes have different versions");
	dom.dmnVersion = pg->megaVersion;
	/* All cells of the file of the BMT or RBMT in this page */
	for (i = 0; i < BSPG_CELLS; i++) {
		mc = &pg->bsMCA[i];
		if ((signed)mc->tag.num >= 0)
			continue;
		if (vd == NULL)
			vd = find_rec(mc, BSR_VD_ATTR, sizeof(*vd));
		if (da == NULL)
			da = find_rec(mc, BSR_DMN_ATTR, sizeof(*da));
		if (ma == NULL)
			ma = find_rec(mc, BSR_DMN_MATTR, sizeof(*ma));
	}
	if (vd == NULL || da == NULL || vd->vdIndex < 1 ||
	    vd->vdIndex > BS_MAX_VDI || images[vd->vdIndex - 1].map != NULL)
		cannot("%s has no good volume attributes", path);
	if (dom.vdCnt > 0 && !BS_UID_EQL(dom.domainId, da->bfDomainId))
		cannot("%s is of another domain", path);
	dom.domainId = da->bfDomainId;
	images[vd->vdIndex - 1] = im;
	/* The newest one counts, if the log was moved to another volume */
	if (ma != NULL && (root_set.dirTag.num == 0 ||
	    ma->seqNum > dom.mountCnt)) {
		dom.mountCnt = ma->seqNum;
		dom.ftxLogTag = ma->ftxLogTag;
		dom.ftxLogPgs = ma->ftxLogPgs;
		root_set.dirTag = ma->bfSetDirTag;
	}
	v = calloc(1, sizeof(*v));
	v->vdMagic = VDMAGIC;
	v->vdIndex = vd->vdIndex;
	v->dmnP = &dom;
	v->rbmtp = rsvd_file(vd->vdIndex, BFM_RBMT);
	v->bmtp = rsvd_file(vd->vdIndex,
	    RBMT_THERE(&dom) ? BFM_BMT : BFM_BMT_V3);
	v->sbmp = rsvd_file(vd->vdIndex, BFM_SBM);
	dom.vdpTbl[vd->vdIndex - 1] = v;
	dom.vdCnt++;
}

static void
write_failed(void)
{
	fprintf(stderr, "recover: writing failed: %s\n", strerror(errno));
	exit(3);
}

int
main(int argc, char **argv)
{
	logRecAddrT next;
	bfAccessT *log;
	statusT sts;
	size_t p;
	int i;

	if (argc < 2)
		cannot("usage: recover <volume>...");
	setbuf(stdout, NULL);
	dom.dmnMagic = DMNMAGIC;
	strcpy(dom.domainName, "domain");
	dom.bfSetHead.bfsQfwd = dom.bfSetHead.bfsQbck = &dom.bfSetHead;
	root_set.dmnP = &dom;
	for (i = 1; i < argc; i++)
		open_volume(argv[i]);
	if (root_set.dirTag.num == 0 || dom.ftxLogPgs == 0 ||
	    dom.ftxLogPgs > 65536)
		cannot("no volume says where the log is");
	if (vd_htop_if_valid(BS_BFTAG_VDI(dom.ftxLogTag), &dom, 0, 0) == NULL ||
	    vd_htop_if_valid(BS_BFTAG_VDI(root_set.dirTag), &dom, 0, 0) == NULL)
		cannot("a volume is missing");
	log_pages = calloc(dom.ftxLogPgs, sizeof(*log_pages));
	dom.bfSetDirAccp = rsvd_file(BS_BFTAG_VDI(root_set.dirTag),
	    BFM_BFSDIR);
	dom.logAccessp = rsvd_file(BS_BFTAG_VDI(dom.ftxLogTag), BFM_FTXLOG);
	dom.logAccessp->nextPage = dom.ftxLogPgs;

	/* As bs_domain.c has it */
	dom.ftxTbld.rrSlots = FTX_DEF_RR_SLOTS;
	dom.ftxTbld.nextNewSlot = FTX_DEF_RR_SLOTS;
	dom.ftxTbld.tablep = calloc(FTX_MAX_FTXH, sizeof(ftxSlotT));
	for (i = 0; i < FTX_MAX_FTXH; i++)
		dom.ftxTbld.tablep[i].state = i < FTX_DEF_RR_SLOTS ?
		    FTX_SLOT_AVAIL : FTX_SLOT_UNUSED;
	ftx_init_recovery_logaddr(&dom);
	for (i = 1; i < FTX_MAX_AGENTS; i++)
		ftx_register_agent_n2(i, work_of_agent, work_of_agent,
		    work_of_agent, work_of_agent);

	sts = lgr_open(&dom.ftxLogP, &next, &log, dom.ftxLogTag, &root_set, 0);
	if (sts != EOK) {
		printf("the log cannot be opened: %d\n", sts);
		return 1;
	}
	dom.ftxTbld.nextNewSlot = 0;
	sts = ftx_bfdmn_recovery(&dom);
	if (sts != EOK || bad) {
		printf("recovery failed: %d\n", sts);
		return 1;
	}
	for (i = 0; i < BS_MAX_VDI; i++)
		for (p = 0; images[i].map != NULL &&
		    p < images[i].blks / ADVFS_PGSZ_IN_BLKS; p++)
			if (images[i].dirty[p]) {
				if (pwrite(images[i].fd, images[i].map +
				    p * ADVFS_PGSZ, ADVFS_PGSZ,
				    p * ADVFS_PGSZ) != ADVFS_PGSZ)
					write_failed();
				changed++;
			}
	for (i = 0; i < BS_MAX_VDI; i++)
		if (images[i].map != NULL && fsync(images[i].fd) != 0)
			write_failed();
	printf("recovered: %d pages\n", changed);
	return 0;
}
