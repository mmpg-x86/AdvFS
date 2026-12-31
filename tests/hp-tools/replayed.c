/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * replayed <volume> <copy>: a copy of the volume as our tools see it, with the
 * changes that are only in its log.  To compare it with what HP's recovery
 * makes of the volume.  The volume is only read.
 *
 * Exit status: 0 done, 4 the log cannot be used, 2 anything else.
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "advfs/advfs_errno.h"
#include "advfs_t64.h"

int
main(int argc, char **argv)
{
	static const uint8_t zero[ADVFS_BS_BLKSIZE];
	uint8_t buf[ADVFS_BS_BLKSIZE];
	const advfs_volume_t *v;
	advfs_dom_t dom;
	advfs_t64_t t;
	struct stat st;
	uint64_t off;
	int fd, rc = 2;

	if (argc != 3) {
		fprintf(stderr, "usage: replayed <volume> <copy>\n");
		return 2;
	}
	if (advfs_dom_open(&dom, &argv[1], 1, ADVFS_DOM_TRU64) != ADVFS_E_OK ||
	    !dom.tru64 || advfs_t64_open(&t, &dom, stdout, "", false) !=
	    ADVFS_E_OK)
		return 2;
	if (t.replay.why != NULL) {
		rc = 4;
		goto out;
	}
	printf("%u records, %u pages, %u unfinished\n", t.replay.records,
	    t.replay.pages, t.replay.unfinished);
	v = &dom.vol[0];
	fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (stat(argv[1], &st) != 0 || fd < 0 || ftruncate(fd, st.st_size) !=
	    0) {
		perror(argv[2]);
		goto out;
	}
	/* The size of the volume need not be one of whole pages */
	for (off = 0; off < (uint64_t)st.st_size; off += sizeof(buf)) {
		if (v->io.read(v->io.ctx, off, buf, sizeof(buf)) != 0)
			break;
		if (memcmp(buf, zero, sizeof(buf)) != 0 && pwrite(fd, buf,
		    sizeof(buf), (off_t)off) != sizeof(buf))
			break;
	}
	if (off == (uint64_t)st.st_size && close(fd) == 0)
		rc = 0;
	else
		perror(argv[2]);
out:
	advfs_t64_close(&t);
	advfs_dom_close(&dom);
	return rc;
}
