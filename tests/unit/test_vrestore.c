/* $NetBSD$ */
/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * test_vrestore -- what advfs-vrestore makes of backups, good and bad ones.
 *
 * There is no vdump here, so this writes its format in all its versions.
 */
#include <sys/stat.h>
#include <sys/wait.h>

#include <ftw.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HDR	256U
#define MAX	(8U << 20)
#define ID	0x3a5b7c9dU
#define TIME	986274245	/* 2001-04-03 */

enum { FILLER = 2, END = 1, DIR_HDR = 3, DIR_ATTR = 5, FILE_ATTR = 7,
	FILE_DATA = 9, HARD_LINK, DEV_ATTR, SYM_LINK, SUMMARY, PROPLIST };

static char dir[] = "/tmp/test_vrestore.XXXXXX";
static char out[16384];
static int nfail;
static const char *what = "";

#define CHECK(x) do {							\
	if (!(x)) {							\
		printf("FAIL: line %d (%s): %s\n%s\n", __LINE__, what,	\
		    #x, out);						\
		nfail++;						\
	}								\
} while (0)

/* Run a command of the shell in dir.  Its output goes to out. */
static int
sh(const char *cmd)
{
	char line[1024], rest[4096];
	size_t n;
	FILE *fp;
	int st;

	snprintf(line, sizeof(line), "cd %s && { %s; } 2>&1", dir, cmd);
	fp = popen(line, "r");
	if (fp == NULL)
		return -1;
	n = fread(out, 1, sizeof(out) - 1U, fp);
	out[n] = '\0';
	while (fread(rest, 1, sizeof(rest), fp) > 0)
		;
	st = pclose(fp);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int
vr(const char *args)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "%s %s", VRESTORE_PATH, args);
	return sh(cmd);
}

/* ---- Write a backup ---------------------------------------------------- */

static struct {
	const char	*version;
	uint32_t	 bs, xor;
	bool		 lzw, old;	/* old: the small struct stat */
	bool		 props, big_prop;

	uint8_t		*buf;		/* all blocks */
	uint32_t	 n;		/* finished ones, with spare ones */
	uint32_t	 num;		/* number of the last block */
	uint32_t	 grp;		/* blocks since the last spare one */
	uint32_t	 used;		/* in the block after them */
} w;

static void
put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void
put32(uint8_t *p, uint32_t v)
{
	put16(p, v);
	put16(p + 2, v >> 16);
}

static uint32_t
crc16(const uint8_t *p, size_t len)
{
	uint32_t crc = 0, k;

	while (len-- > 0) {
		crc ^= *p++;
		for (k = 0; k < 8U; k++)
			crc = crc & 1U ? crc >> 1 ^ 0xa001U : crc >> 1;
	}
	return crc;
}

static uint8_t *
block(uint32_t i)
{
	return w.buf + (size_t)i * w.bs;
}

static uint32_t
rec_hdr(void)
{
	return strcmp(w.version, "5.1") == 0 ? 24U : 16U;
}

static void
spare_block(void)
{
	uint8_t *x = block(w.n);
	uint32_t i, k;

	if (w.xor == 0 || w.grp == 0)
		return;
	memset(x, 0, w.bs);
	for (i = 0; i < w.grp; i++) {
		for (k = 0; k < w.bs; k++)
			x[k] ^= block(w.n - 1U - i)[k];
	}
	x[4] |= 2;
	w.n++;
	w.grp = 0;
}

static void
end_block(void)
{
	uint8_t *b = block(w.n);

	if (w.used == 0)
		return;
	/* There is always place for this */
	put32(b + w.used, FILLER);
	put32(b + w.used + 8, w.bs - w.used - rec_hdr());
	put32(b, w.bs);
	put32(b + 4, w.lzw ? 1U : 0U);
	put32(b + 8, 1);
	put16(b + 12, 1);
	put16(b + 14, ++w.num);
	put16(b + 20, w.xor);
	put16(b + 22, w.xor > 0 ? w.grp + 1U : 0U);
	put32(b + 24, ID);
	strcpy((char *)b + 28, w.version);
	put32(b + 60, TIME);
	put16(b + 16, crc16(b, HDR));
	if (w.xor > 0)
		put16(b + 18, crc16(b, w.bs));
	w.n++;
	w.used = 0;
	if (++w.grp == w.xor)
		spare_block();
	if ((size_t)(w.n + 3U) * w.bs > MAX)
		abort();
}

static void
rec(uint32_t type, uint32_t flags, uint32_t off, const uint8_t *data,
    uint32_t len)
{
	uint8_t *p;

	if (w.used > 0 && w.bs - w.used < 2U * rec_hdr() + len)
		end_block();
	p = block(w.n);
	if (w.used == 0) {
		memset(p, 0, w.bs);
		w.used = HDR;
	}
	p += w.used;
	put32(p, type);
	put32(p + 4, off);
	if (rec_hdr() == 24U) {
		put32(p + 8, len);
		put16(p + 12, flags);
	} else {
		put16(p + 8, len);
		put16(p + 10, flags);
	}
	if (len > 0)
		memcpy(p + rec_hdr(), data, len);
	w.used += rec_hdr() + len;
}

/* lzw.c of vdump, without its hash table */
static uint32_t
compress(const uint8_t *in, uint32_t len, uint8_t *to)
{
	static uint32_t child[65536], next[65536];
	static uint8_t byte[65536];
	uint32_t n = 0, i = 0, code, c, last = 259;

#define CODE(x) do { put16(to + n, (x)); n += 2U; } while (0)
	CODE(258U);
	memset(child, 0, sizeof(child));
	if (len == 0)
		return n;
	code = in[i++];
	for (; i < len; i++) {
		for (c = child[code]; c != 0 && byte[c] != in[i]; c = next[c])
			;
		if (c != 0) {
			code = c;
			continue;
		}
		CODE(code);
		if (last < 65536U) {
			byte[last] = in[i];
			next[last] = child[code];
			child[code] = last++;
		} else if (i % 3U == 0) {
			/* Start again, sooner or later */
			CODE(256U);
			memset(child, 0, sizeof(child));
			last = 259;
		}
		code = in[i];
	}
	CODE(code);
#undef CODE
	return n;
}

/* Data or attributes, in as many records as it takes */
static void
stream(uint32_t type, const uint8_t *data, uint32_t len, uint32_t off)
{
	static uint8_t z[4U << 20];
	const bool span = !w.lzw || type == PROPLIST;
	bool first = true, more;
	uint32_t n;

	if (w.lzw) {
		len = compress(data, len, z);
		data = z;
	}
	while (len > 0) {
		if (w.used > 0 && w.bs - w.used <= 2U * rec_hdr())
			end_block();
		n = w.bs - (w.used > 0 ? w.used : HDR) - 2U * rec_hdr();
		if (n > len)
			n = len;
		more = n < len;
		rec(type, more && span ? 2U : first ? 0U : 1U,
		    first ? off : 0U, data, n);
		data += n;
		len -= n;
		first = false;
	}
}

static uint32_t
stat_rec(uint8_t *p, uint32_t ino, uint32_t mode, uint32_t size)
{
	memset(p, 0, 160);
	put32(p + 8, mode);
	put16(p + 12, 1);
	put32(p + 16, getuid());
	put32(p + 20, getgid());
	put32(p + 32, size);
	put32(p + 44, 5);
	put32(p + 52, 250000);
	if (w.old) {
		put32(p + 4, ino);
		put32(p + 40, TIME + 1);
		put32(p + 48, TIME + ino);
		return 80;
	}
	put32(p + 112, ino);
	put32(p + 120, TIME + 1);
	put32(p + 128, TIME + ino);
	return 160;
}

static void
item(uint32_t type, uint32_t ino, uint32_t mode, uint32_t size,
    uint32_t parent, const char *name)
{
	uint8_t p[1024];
	const uint32_t n = (uint32_t)strlen(name) + 1U;
	uint32_t s = stat_rec(p, ino, mode, size);

	put32(p + s, parent);
	put32(p + s + 4, n);
	memcpy(p + s + 8, name, n);
	rec(type, 0, 0, p, s + 8U + n);
}

static void
symlink_item(uint32_t ino, uint32_t parent, const char *name,
    const char *target)
{
	uint8_t p[2048];
	const uint32_t n = (uint32_t)strlen(name) + 1U;
	const uint32_t t = (uint32_t)strlen(target) + 1U;
	uint32_t s = stat_rec(p + 16, ino, S_IFLNK | 0777U, t - 1U);

	put32(p, ino);
	put32(p + 4, parent);
	put32(p + 8, n);
	put32(p + 12, t);
	memcpy(p + 16 + s, name, n);
	memcpy(p + 16 + s + n, target, t);
	rec(SYM_LINK, 0, 0, p, 16U + s + n + t);
}

static void
link_item(uint32_t ino, uint32_t parent, const char *name, uint32_t parent2,
    const char *name2)
{
	uint8_t p[1024];
	const uint32_t n = (uint32_t)strlen(name) + 1U;
	const uint32_t m = (uint32_t)strlen(name2) + 1U;
	uint32_t s = stat_rec(p + 16, ino, S_IFREG | 0640U, 0);

	put32(p, ino);
	put32(p + 4, parent);
	put32(p + 8, n);
	put32(p + 16 + s, parent2);
	put32(p + 20 + s, m);
	memcpy(p + 24 + s, name, n);
	memcpy(p + 24 + s + n, name2, m);
	rec(HARD_LINK, 0, 0, p, 24U + s + n + m);
}

/* One entry of a property list */
static uint32_t
prop(uint8_t *p, const char *name, const uint8_t *val, uint32_t len)
{
	const uint32_t n = (uint32_t)strlen(name) + 1U;
	const uint32_t r = (n + 7U) & ~7U, size = 16U + r + ((len + 7U) & ~7U);

	memset(p, 0, size);
	put32(p, size);
	put32(p + 8, n);
	put32(p + 12, len);
	memcpy(p + 16, name, n);
	if (len > 0)
		memcpy(p + 16 + r, val, len);
	return size;
}

static void
begin(const char *version, uint32_t bs, uint32_t xor, bool lzw, bool old)
{
	uint8_t p[64];

	w.version = version;
	w.bs = bs;
	w.xor = xor;
	w.lzw = lzw;
	w.old = old;
	w.n = w.num = w.grp = w.used = 0;
	memset(p, 0, sizeof(p));
	put32(p, 1);
	strcpy((char *)p + 16, "/usr/users");
	rec(SUMMARY, 0, 0, p, 27);
}

static void
end(void)
{
	rec(END, 0, 0, NULL, 0);
	end_block();
	spare_block();
}

/* Blocks from..to-1 to a file in dir */
static void
save(const char *name, uint32_t from, uint32_t to)
{
	char path[64];
	FILE *fp;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fp = fopen(path, "w");
	CHECK(fp != NULL && fwrite(block(from), w.bs, to - from, fp) ==
	    to - from);
	if (fp != NULL)
		fclose(fp);
}

/* ---- The files --------------------------------------------------------- */

#define SYNC_BLKS	120U
#define BIG	700000U
#define RND	150000U
#define PART	5000U
#define HOLE	200000U
#define SPARSE	300000U

static uint8_t big[BIG], rnd[RND];

/* The files of the backup, as they have to be */
static void
make_tree(void)
{
	uint32_t i, x = 1;
	char path[64];
	FILE *fp;

	for (i = 0; i < BIG; i++) {
		if (i % 7U == 0)
			x = x * 1103515245U + 12345U;
		big[i] = (uint8_t)("ACGT"[x >> 16 & 3U] + (i % 7U == 3U));
	}
	for (i = 0; i < RND; i++) {
		x = x * 1103515245U + 12345U;
		rnd[i] = (uint8_t)(x >> 16);
	}
	CHECK(sh("mkdir -p src/a/b src/empty && echo hello > src/text && "
	    ": > src/a/b/zero && ln src/text src/a/b/hard && "
	    "ln -s a/big src/link && : > src/sparse && "
	    "chmod 640 src/text && chmod 750 src/a") == 0);
	snprintf(path, sizeof(path), "%s/src/a/big", dir);
	fp = fopen(path, "w");
	CHECK(fp != NULL && fwrite(big, BIG, 1, fp) == 1 && fclose(fp) == 0);
	snprintf(path, sizeof(path), "%s/src/a/rnd", dir);
	fp = fopen(path, "w");
	CHECK(fp != NULL && fwrite(rnd, RND, 1, fp) == 1 && fclose(fp) == 0);
	snprintf(path, sizeof(path), "%s/src/sparse", dir);
	fp = fopen(path, "w");
	CHECK(fp != NULL && fwrite(big, PART, 1, fp) == 1 &&
	    fseek(fp, HOLE, SEEK_SET) == 0 &&
	    fwrite(rnd, PART, 1, fp) == 1 &&
	    ftruncate(fileno(fp), SPARSE) == 0 && fclose(fp) == 0);
}

static void
backup(void)
{
	static uint8_t p[40000];
	uint32_t n;

	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(DIR_HDR, 3, S_IFDIR | 0750U, 512, 2, "a");
	item(DIR_HDR, 4, S_IFDIR | 0755U, 512, 3, "b");
	item(DIR_HDR, 5, S_IFDIR | 0755U, 512, 2, "empty");
	item(DIR_ATTR, 2, S_IFDIR | 0755U, 512, 2, ".");
	if (w.props) {
		n = prop(p, "top", (const uint8_t *)"t", 1);
		stream(PROPLIST, p, n, 0);
	}
	item(FILE_ATTR, 10, S_IFREG | 0640U, 6, 2, "text");
	if (w.props) {
		n = prop(p, "comment", (const uint8_t *)"for text", 8);
		n += prop(p + n, "empty", NULL, 0);
		stream(PROPLIST, p, n, 0);
	}
	stream(FILE_DATA, (const uint8_t *)"hello\n", 6, 0);
	symlink_item(15, 2, "link", "a/big");
	if (w.props) {
		n = prop(p, "of link", NULL, 0);
		stream(PROPLIST, p, n, 0);
	}
	item(FILE_ATTR, 13, S_IFREG | 0644U, SPARSE, 2, "sparse");
	stream(FILE_DATA, big, PART, 0);
	stream(FILE_DATA, rnd, PART, HOLE);
	item(DEV_ATTR, 16, S_IFIFO | 0644U, 0, 2, "pipe");
	item(DIR_ATTR, 3, S_IFDIR | 0750U, 512, 2, "a");
	if (w.props) {
		n = prop(p, "dir", (const uint8_t *)"\0\1\2", 3);
		stream(PROPLIST, p, n, 0);
	}
	item(FILE_ATTR, 11, S_IFREG | 0644U, BIG, 3, "big");
	if (w.big_prop) {
		n = prop(p, "one", big, 9000);
		n += prop(p + n, "two", rnd, 20000);
		stream(PROPLIST, p, n, 0);
	}
	stream(FILE_DATA, big, BIG, 0);
	item(FILE_ATTR, 14, S_IFREG | 0644U, RND, 3, "rnd");
	stream(FILE_DATA, rnd, RND, 0);
	item(DIR_ATTR, 4, S_IFDIR | 0755U, 512, 3, "b");
	item(FILE_ATTR, 12, S_IFREG | 0644U, 0, 4, "zero");
	link_item(10, 2, "text", 4, "hard");
	item(DIR_ATTR, 5, S_IFDIR | 0755U, 512, 2, "empty");
}

static int
extract(const char *files)
{
	char cmd[256];

	(void)sh("chmod -R u+rwx dst; rm -rf dst");
	snprintf(cmd, sizeof(cmd), "-x -C dst %s", files);
	return vr(cmd);
}

/* All files are there and as they were */
static void
same(void)
{
	struct stat st, st2;
	char path[64];

	CHECK(sh("diff -r --no-dereference src dst") == 0);
	CHECK(sh("test dst/text -ef dst/a/b/hard && test -d dst/empty") == 0);
	snprintf(path, sizeof(path), "%s/dst/a", dir);
	CHECK(stat(path, &st) == 0 && st.st_mtime == TIME + 3 &&
	    st.st_mtim.tv_nsec == 250000000 && (st.st_mode & 07777U) == 0750);
	snprintf(path, sizeof(path), "%s/dst/link", dir);
	CHECK(lstat(path, &st2) == 0 && st2.st_mtime == TIME + 15);
	snprintf(path, sizeof(path), "%s/dst/text", dir);
	CHECK(stat(path, &st) == 0 && st.st_mtime == TIME + 10 &&
	    st.st_nlink == 2 && (st.st_mode & 07777U) == 0640);
}

static int nsetid;

static int
count_setid(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)path;
	(void)type;
	(void)ftw;
	if (S_ISREG(st->st_mode) && (st->st_mode & 06000U))
		nsetid++;
	return 0;
}

/* ---- The tests --------------------------------------------------------- */

static void
test_good(bool xattrs)
{
	static const struct {
		const char	*version;
		uint32_t	 bs, xor;
		bool		 lzw, old;
	} t[] = {
		{ "5.1", 65536, 0, false, false },
		{ "5.1", 65536, 8, true, false },
		{ "5.1", 2048, 0, false, false },
		{ "5.1", 2048, 3, true, false },
		{ "5.0", 8192, 4, false, false },
		{ "5.0", 10240, 0, true, false },
		{ "4.0", 8192, 0, false, true },
		{ "4.0", 61440, 32, true, true },
		{ "5.1", 1048576, 2, true, false },
	};
	char name[64];
	uint32_t i;

	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		snprintf(name, sizeof(name), "version %s, %u, %u%s",
		    t[i].version, t[i].bs, t[i].xor, t[i].lzw ? ", lzw" : "");
		what = name;
		w.props = xattrs;
		begin(t[i].version, t[i].bs, t[i].xor, t[i].lzw, t[i].old);
		backup();
		end();
		save("v", 0, w.n);
		CHECK(vr("-I v") == 0);
		CHECK(strstr(out, "/usr/users") != NULL);
		CHECK(strstr(out, "860006 bytes") != NULL);
		CHECK(vr("-t v") == 0);
		CHECK(strstr(out, "\na/b/hard\n") != NULL);
		CHECK(vr("-t -v v") == 0);
		CHECK(strstr(out, "link -> a/big\n") != NULL);
		CHECK(extract("v") == 0);
		CHECK(strstr(out, "1 devices or pipes were left out") != NULL);
		same();
		if (xattrs) {
			CHECK(sh("getfattr -d -m - dst/text") == 0);
			CHECK(strstr(out, "user.tru64.comment=\"for text\"\n")
			    != NULL);
			CHECK(strstr(out, "user.tru64.empty") != NULL);
			CHECK(strstr(out, "of link") == NULL);
			CHECK(sh("getfattr -e hex -d -m - dst/a") == 0);
			CHECK(strstr(out, "user.tru64.dir=0x000102\n") !=
			    NULL);
			CHECK(sh("getfattr -d -m - dst") == 0);
			CHECK(strstr(out, "user.tru64.top=") != NULL);
			/* A directory of the caller stays as it was */
			CHECK(sh("chmod -R u+rwx dst; rm -rf dst; "
			    "mkdir dst") == 0);
			CHECK(vr("-x -C dst v") == 0);
			CHECK(sh("getfattr -d -m - dst") == 0);
			CHECK(strstr(out, "user.tru64") == NULL);
		}
		/* On two tapes, and from a pipe */
		save("v1", 0, w.n / 2U);
		save("v2", w.n / 2U, w.n);
		CHECK(extract("v1 v2") == 0);
		same();
		CHECK(sh("chmod -R u+rwx dst; rm -rf dst; { head -c 5000 v; "
		    "sleep 0.05; tail -c +5001 v; } | " VRESTORE_PATH
		    " -x -C dst -") == 0);
		same();
		CHECK(vr("-t v src/text") == 1);
		CHECK(strstr(out, "behind the end") != NULL);

		/* Attributes in many records */
		w.big_prop = true;
		begin(t[i].version, t[i].bs, t[i].xor, t[i].lzw, t[i].old);
		backup();
		end();
		w.big_prop = false;
		save("v", 0, w.n);
		CHECK(vr("-t v") == 0);
	}
	w.props = false;

	what = "choice";
	CHECK(extract("-i /a/b/ -i ./link v") == 1);
	CHECK(strstr(out, "was not copied") != NULL);
	CHECK(sh("test $(find dst | wc -l) = 5 && test -L dst/link && "
	    "test -f dst/a/b/zero") == 0);
	CHECK(extract("-i nothing v") == 1);
	CHECK(strstr(out, "nothing: not in the backup") != NULL);
	/* Nothing is written to a directory that has files */
	CHECK(vr("-x -C src v") == 2);
	CHECK(vr("-x v") == 2 && vr("-t") == 2 && vr("v") == 2);
	CHECK(vr("-t missing") == 2 && vr("-t src/a/rnd") == 2);
}

static void
wreck(uint32_t i)
{
	uint32_t k;

	for (k = 0; k < w.bs; k++)
		block(i)[k] ^= 0x5a;
}

static void
test_damaged(void)
{
	uint32_t i, k, lzw;
	uint8_t *keep;
	size_t size;

	keep = malloc(MAX);
	if (keep == NULL)
		abort();
	for (lzw = 0; lzw < 2U; lzw++) {
		what = lzw ? "a block of each group, lzw" :
		    "a block of each group";
		begin("5.1", 8192, 4, lzw, false);
		backup();
		end();
		size = (size_t)w.n * w.bs;
		memcpy(keep, w.buf, size);
		/* The spare ones too, and the first one of the backup */
		for (k = 0; k < 5U; k++) {
			memcpy(w.buf, keep, size);
			for (i = k; i < w.n; i += 5U)
				wreck(i);
			save("v", 0, w.n);
			CHECK(extract("v") == 0);
			same();
		}
		what = "two blocks of a group";
		memcpy(w.buf, keep, size);
		wreck(6);
		wreck(8);
		save("v", 0, w.n);
		CHECK(extract("v") == 1);
		CHECK(sh("cmp src/text dst/text && cmp src/a/rnd dst/a/rnd")
		    == 0);

		begin("5.1", 8192, 0, lzw, false);
		backup();
		end();
		size = (size_t)w.n * w.bs;
		memcpy(keep, w.buf, size);
		/* The second half is in a/big, or a/rnd */
		for (k = 0; k < 3U; k++) {
			what = k == 0 ? "a damaged block" : k == 1U ?
			    "a missing block" : "a piece of a block";
			memcpy(w.buf, keep, size);
			i = lzw ? 5U : 40U;
			if (k == 0)
				wreck(i);
			else
				memmove(block(i) + (k == 2U ? 3072U : 0U),
				    block(i + 1U), size - (i + 1U) *
				    (size_t)w.bs);
			save("v", 0, w.n - (k > 0 ? 1U : 0U) +
			    (k == 2U ? 1U : 0U));
			CHECK(vr("-t v") == 1);
			CHECK(extract("v") == 1);
			CHECK(sh("cmp src/text dst/text && "
			    "cmp src/sparse dst/sparse && "
			    "test dst/text -ef dst/a/b/hard && "
			    "! cmp -s src/a/big dst/a/big") == 0);
			/* Without compression the rest has its place */
			CHECK(sh("cmp src/a/rnd dst/a/rnd") == 0);
			if (lzw == 0)
				CHECK(sh("tail -c 300000 src/a/big > t1; "
				    "tail -c 300000 dst/a/big | cmp - t1")
				    == 0);
			CHECK(sh("cmp -n 20000 src/a/big dst/a/big") == 0);
		}
		what = "the end is missing";
		memcpy(w.buf, keep, size);
		save("v", 0, w.n / 2U);
		CHECK(extract("v") == 1);
		CHECK(strstr(out, "end of the backup is missing") != NULL);
		CHECK(sh("cmp src/text dst/text && test -d dst/empty") == 0);
		what = "the start is missing";
		save("v", 2, w.n);
		CHECK(extract("v") == 1);
		CHECK(sh("test -d dst/lost+found") == 0);
	}
	free(keep);
}

/* Add to the numbers of all blocks from one on */
static void
renumber(uint32_t from, uint32_t add)
{
	uint8_t *b;

	for (; from < w.n; from++) {
		b = block(from);
		put16(b + 14, (uint32_t)(b[14] | b[15] << 8) + add);
		put16(b + 16, 0);
		put16(b + 16, crc16(b, HDR));
	}
}

/* Take a block out */
static void
drop(uint32_t i)
{
	w.n--;
	memmove(block(i), block(i + 1U), (size_t)(w.n - i) * w.bs);
}

/* What differs in the copy of a/big is zeros; it can also be shorter */
#define ONLY_HOLES "test -s dst/a/big && test -z \"$(cmp -l src/a/big " \
	"dst/a/big 2>/dev/null | awk '$3 != 0' | head -n 1)\""

/* Spare blocks that do not belong to what was read before, or are the last */
static void
test_groups(void)
{
	uint32_t i, last;

	what = "the end of a group and the start of the next one are missing";
	begin("5.1", 8192, 8, false, false);
	backup();
	end();
	for (i = 0; i < 10U; i++)
		drop(4U * 9U + 3U);
	save("v", 0, w.n);
	CHECK(extract("v") == 1);
	CHECK(sh("cmp -s src/a/big dst/a/big") == 1);
	CHECK(sh(ONLY_HOLES) == 0);

	what = "zeros behind a short group with a damaged block";
	begin("5.1", 8192, 4, false, false);
	backup();
	end();
	last = w.n - w.n % 5U;
	CHECK(w.n % 5U >= 2U);
	for (i = last; i + 1U < w.n; i++) {
		begin("5.1", 8192, 4, false, false);
		backup();
		end();
		wreck(i);
		memset(block(w.n), 0, 3U * (size_t)w.bs);
		save("v", 0, w.n + 3U);
		CHECK(extract("v") == 1);	/* there is more */
		CHECK(strstr(out, "1 damaged blocks were restored") != NULL);
		same();
	}
}

/* What is missing is never taken for what is there */
static void
test_gaps(void)
{
	static const uint32_t adds[] = { 0x8000U, 40000U, 0x10000U - 5U,
	    0x10000U - 2U };
	uint32_t i, lzw;
	uint8_t *b;

	for (i = 0; i < 4U; i++) {
		what = "a gap of more than half of the numbers";
		begin("5.1", 8192, 0, false, false);
		backup();
		end();
		drop(40);
		renumber(40, adds[i]);
		save("v", 0, w.n);
		CHECK(extract("v") == 1);
		CHECK(strstr(out, "At least ") != NULL);
		CHECK(strstr(out, "a/big: only ") != NULL);
		CHECK(sh("cmp src/text dst/text && cmp src/a/rnd dst/a/rnd && "
		    "test dst/text -ef dst/a/b/hard") == 0);
	}

	what = "blocks that are there twice";
	begin("5.1", 8192, 0, false, false);
	backup();
	end();
	memmove(block(40), block(37), (size_t)(w.n - 37U) * w.bs);
	w.n += 3U;
	save("v", 0, w.n);
	CHECK(extract("v") == 1);
	CHECK(strstr(out, "there again") != NULL);
	CHECK(strstr(out, "missing") == NULL);
	same();

	for (lzw = 0; lzw < 2U; lzw++) {
		what = "a hole of unknown size";
		begin("5.1", 2048, 0, lzw, false);
		item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
		item(FILE_ATTR, 10, S_IFREG | 0644U, 9000, 2, "file");
		stream(FILE_DATA, big, 1000, 0);
		rec(99, 0, 0, NULL, 0);
		end_block();
		stream(FILE_DATA, rnd, 1000, 8000);
		end();
		save("v", 0, w.n);
		CHECK(extract("v") == 1);
		CHECK(strstr(out, "file: 7000 bytes inside of it are lost") !=
		    NULL);
	}

	what = "data at a wrong place";
	begin("5.1", 2048, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(FILE_ATTR, 10, S_IFREG | 0644U, 6000, 2, "file");
	rec(FILE_DATA, 2, 0, big, 1000);
	end_block();
	/* This one gets lost, and it is not full */
	rec(FILE_DATA, 3, 0, big + 1000, 1000);
	end_block();
	rec(FILE_DATA, 1, 0, big + 2000, 1000);
	end_block();
	rec(FILE_DATA, 0, 5000, big + 5000, 1000);
	end();
	drop(1);
	save("v", 0, w.n);
	CHECK(extract("v") == 1);
	CHECK(strstr(out, "file: only ") != NULL);

	what = "a place that cannot be read";
	for (i = 0; i < 3U; i++) {
		begin("5.1", 8192, i == 1U ? 4U : 0U, false, false);
		backup();
		end();
		save("v", 0, w.n);
		(void)sh("chmod -R u+rwx dst; rm -rf dst");
		CHECK(sh(i < 2U ? "LD_PRELOAD=" PRELOAD_PATH " EIO_FROM=331776 "
		    "EIO_TO=335872 " VRESTORE_PATH " -x -C dst v" :
		    "LD_PRELOAD=" PRELOAD_PATH " EIO_FROM=331776 "
		    "EIO_TO=400000 " VRESTORE_PATH " -x -C dst v") == 1);
		b = (uint8_t *)strstr(out, "going on behind it");
		CHECK(b != NULL && strstr((char *)b + 1, "going on") == NULL);
		if (i == 1U)
			same();
		CHECK(sh("cmp src/text dst/text && cmp src/a/rnd dst/a/rnd && "
		    "test dst/text -ef dst/a/b/hard") == 0);
		CHECK(sh("cmp -s src/a/big dst/a/big") == (i == 1U ? 0 : 1));
	}
	/* Two errors in a row leave out as much as a block has, but the end of
	 * the next one is not that of this one */
	begin("5.1", 12288, 0, false, false);
	backup();
	end();
	save("v", 0, w.n);
	(void)sh("chmod -R u+rwx dst; rm -rf dst");
	CHECK(sh("LD_PRELOAD=" PRELOAD_PATH " EIO_FROM=372736 "
	    "EIO_TO=380928 " VRESTORE_PATH " -x -C dst v") == 1);
	CHECK(sh("cmp -s src/a/big dst/a/big") == 1);
	CHECK(sh(ONLY_HOLES) == 0);

	/* The rest of the tape is gone, too: this must end */
	CHECK(sh("rm -rf dst; LD_PRELOAD=" PRELOAD_PATH " EIO_FROM=331776 "
	    "EIO_TO=99999999999999 " VRESTORE_PATH " -x -C dst v") == 1);
	CHECK(strstr(out, "too many errors") != NULL);
	CHECK(sh("cmp src/text dst/text") == 0);
}

/* A backup that somebody made up: nothing gets out of dst */
static void
test_hostile(void)
{
	char target[64];
	uint32_t i;

	what = "hostile";
	CHECK(sh("mkdir out && echo safe > out/file") == 0);
	snprintf(target, sizeof(target), "%s/out", dir);
	begin("5.1", 8192, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(DIR_HDR, 3, S_IFDIR | 0755U, 512, 2, "..");
	item(DIR_HDR, 4, S_IFDIR | 0755U, 512, 2, "../out");
	item(DIR_HDR, 5, S_IFDIR | 0755U, 512, 6, "loop1");
	item(DIR_HDR, 6, S_IFDIR | 0755U, 512, 5, "loop2");
	item(DIR_HDR, 7, S_IFDIR | 0755U, 512, 7, "self");
	item(DIR_HDR, 8, S_IFDIR | 0755U, 512, 99, "orphan");
	for (i = 100; i < 1100U; i++)
		item(DIR_HDR, i, S_IFDIR | 0755U, 512, i == 100U ? 2U :
		    i - 1U, "deep");
	symlink_item(20, 2, "esc", target);
	/* Comes too late: the link has the name */
	item(DIR_HDR, 9, S_IFDIR | 0755U, 512, 2, "esc");
	item(DIR_ATTR, 9, S_IFDIR | 0755U, 512, 2, "esc");
	for (i = 3; i < 10U; i++) {
		item(FILE_ATTR, 20U + i, S_IFREG | 04755U, 4, i, "file");
		stream(FILE_DATA, (const uint8_t *)"bad\n", 4, 0);
	}
	item(FILE_ATTR, 40, S_IFREG | 0644U, 4, 2, "../out/file");
	stream(FILE_DATA, (const uint8_t *)"bad\n", 4, 0);
	item(FILE_ATTR, 41, S_IFREG | 0644U, 4, 2, "esc");
	stream(FILE_DATA, (const uint8_t *)"bad\n", 4, 0);
	item(FILE_ATTR, 42, S_IFREG | 0644U, 4, 2, "a\033]0;x\007");
	stream(FILE_DATA, (const uint8_t *)"bad\n", 4, 0x7ffffff0U);
	item(FILE_ATTR, 43, S_IFREG | 0644U, 4, 5000, "lonely");
	stream(FILE_DATA, (const uint8_t *)"bad\n", 4, 0);
	link_item(20, 2, "esc", 2, "esc2");
	link_item(77, 2, "none", 2, "none2");
	end();
	save("v", 0, w.n);
	CHECK(vr("-t -v v") == 1);
	CHECK(strchr(out, '\033') == NULL);
	CHECK(extract("v") == 1);
	CHECK(strchr(out, '\033') == NULL);
	CHECK(strstr(out, "Set-id bits of 7 files") != NULL);
	CHECK(strstr(out, "lonely: its directory is not in the backup, look "
	    "for #43 in lost+found\n") != NULL);
	CHECK(sh("test \"$(cat out/file)\" = safe && test $(ls -A out | "
	    "wc -l) = 1 && test -L dst/esc") == 0);
	snprintf(target, sizeof(target), "%s/dst", dir);
	CHECK(nftw(target, count_setid, 20, FTW_PHYS) == 0 && nsetid == 0);
	CHECK(sh("cat dst/lost+found*/#43") == 0 &&
	    strcmp(out, "bad\n") == 0);
	/* What has no place is still copied */
	CHECK(sh("test $(find dst -type f -size 4c | wc -l) -ge 8") == 0);
}

/* Records that do not fit together: all of it is copied and reported */
static void
test_wrong(void)
{
	char path[64];
	struct stat st;
	uint32_t i;

	what = "a file with the mode of a directory";
	begin("5.1", 8192, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(FILE_ATTR, 10, S_IFDIR | 02755U, 4, 2, "file");
	stream(FILE_DATA, (const uint8_t *)"abc\n", 4, 0);
	end();
	save("v", 0, w.n);
	CHECK(extract("v") == 1);
	CHECK(strstr(out, "Set-id bits of 1 files") != NULL);
	snprintf(path, sizeof(path), "%s/dst/file", dir);
	CHECK(stat(path, &st) == 0 && st.st_mode == (S_IFREG | 0755U));

	what = "more data than the size";
	begin("5.1", 8192, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(FILE_ATTR, 10, S_IFREG | 0644U, 100, 2, "file");
	stream(FILE_DATA, big, 200, 0);
	end();
	save("v", 0, w.n);
	CHECK(vr("-t v") == 1);
	CHECK(extract("v") == 1);
	CHECK(strstr(out, "file: it has 200 bytes") != NULL);
	CHECK(sh("cmp -n 200 src/a/big dst/file") == 0);

	what = "a file that is too large";
	begin("5.1", 8192, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(FILE_ATTR, 10, S_IFREG | 0644U, 200000, 2, "file");
	stream(FILE_DATA, big, 200000, 0);
	item(FILE_ATTR, 11, S_IFREG | 0644U, 200, 2, "small");
	stream(FILE_DATA, big, 200, 0);
	end();
	save("v", 0, w.n);
	CHECK(sh("chmod -R u+rwx dst; rm -r dst; ulimit -f 100; "
	    VRESTORE_PATH " -x -C dst v") == 1);
	CHECK(strstr(out, "file: not complete: ") != NULL);
	CHECK(strstr(out, "\n1 files copied, 1 problems\n") != NULL);
	CHECK(sh("cmp -n 200 src/a/big dst/small") == 0);

	/* Each of them could be the next block, and none is */
	what = "a header in each sector";
	begin("5.1", 65536, 8, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	end();
	for (i = 1; i < SYNC_BLKS * 65536U / 512U; i++) {
		uint8_t *b = w.buf + i * 512U;

		memcpy(b, w.buf, HDR);
		put16(b + 14, 1U + i);
		put16(b + 16, 0);
		put16(b + 16, crc16(b, HDR));
	}
	save("v", 0, SYNC_BLKS);
	CHECK(sh("timeout 20 " VRESTORE_PATH " -t v") == 1);

	what = "a directory without a place";
	begin("5.1", 8192, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(DIR_HDR, 3, S_IFDIR | 0755U, 512, 99, "orphan");
	end();
	save("v", 0, w.n);
	CHECK(vr("-t v") == 1);
	CHECK(strstr(out, "orphan: its directory is not in the backup, look "
	    "for #3 in lost+found\n") != NULL);
	CHECK(extract("v") == 1 && sh("test -d dst/lost+found/#3") == 0);

	what = "a directory that has only its header, and too late";
	begin("5.1", 8192, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(FILE_ATTR, 10, S_IFREG | 0644U, 0, 2, "file");
	item(DIR_HDR, 3, S_IFDIR | 0755U, 512, 2, "late");
	end();
	save("v", 0, w.n);
	(void)extract("v");
	CHECK(sh("test -d dst/late") == 0);

	what = "a directory that has only its header";
	begin("5.1", 8192, 0, false, false);
	item(DIR_HDR, 2, S_IFDIR | 0755U, 512, 2, ".");
	item(DIR_HDR, 3, S_IFDIR | 0755U, 512, 2, "empty");
	end();
	save("v", 0, w.n);
	CHECK(vr("-t -i empty v") == 0);
	CHECK(strncmp(out, "empty\n", 6) == 0);
	CHECK(extract("v") == 0 && sh("test -d dst/empty") == 0);
}

/* Bytes changed at random: an end without a signal, and nothing outside */
static void
test_random(uint32_t runs, uint32_t x)
{
	uint32_t i, k, n;
	size_t size, at;
	int rc;

	for (i = 0; i < runs; i++) {
		what = "random";
		w.props = true;
		w.big_prop = i % 3U == 0;
		begin(i & 1U ? "5.1" : "5.0", i & 2U ? 4096U : 16384U,
		    i & 4U ? 0U : 3U, i & 8U, false);
		backup();
		end();
		w.props = w.big_prop = false;
		size = (size_t)w.n * w.bs;
		n = 1U + i % 40U;
		for (k = 0; k < n; k++) {
			x = x * 1103515245U + 12345U;
			at = (((size_t)x << 8) ^ (x >> 12)) % size;
			/* Many hits in front of blocks and records */
			if (k & 1U)
				at -= at % w.bs, at += HDR + (x >> 9) % 300U;
			w.buf[at] = (uint8_t)(x >> 16);
		}
		save("v", 0, w.n);
		rc = extract("v");
		CHECK(rc == 0 || rc == 1);
		CHECK(strstr(out, "Sanitizer") == NULL &&
		    strstr(out, "runtime error") == NULL);
		CHECK(sh("test \"$(ls -A)\" = \"$(cat names)\"") == 0);
	}
}

int
main(int argc, char **argv)
{
	bool xattrs;

	if (mkdtemp(dir) == NULL) {
		perror(dir);
		return 1;
	}
	w.buf = malloc(MAX);
	if (w.buf == NULL)
		return 1;
	make_tree();
	xattrs = sh("setfattr -n user.x -v y src && setfattr -x user.x src")
	    == 0;
	if (!xattrs)
		printf("NOTE: no extended attributes in %s, so they are not "
		    "tested\n", dir);
	test_good(xattrs);
	test_damaged();
	test_groups();
	test_gaps();
	test_wrong();
	test_hostile();
	CHECK(sh("mkdir -p dst; : > names; ls -A > names") == 0);
	test_random(argc > 1 ? (uint32_t)atoi(argv[1]) : 40U,
	    argc > 2 ? (uint32_t)atoi(argv[2]) : 1U);
	(void)sh("chmod -R u+rwx dst; cd / && rm -r \"$OLDPWD\"");
	free(w.buf);
	printf("%s\n", nfail == 0 ? "PASS" : "FAIL");
	return nfail != 0;
}
