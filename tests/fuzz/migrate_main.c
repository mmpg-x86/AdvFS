/* SPDX-License-Identifier: GPL-2.0-only */
/* migrate_main.c -- advfs-migrate as a function, for fuzz_copy.c */

int migrate_main(int argc, char *argv[]);
void migrate_reset(void);

#define main migrate_main
#include "../../tools/advfs-migrate/main.c"
#undef main

void
migrate_reset(void)
{
	memset(&g, 0, sizeof(g));
	/* Not 1: the C library may still be in the middle of an old argument */
	optind = 0;
}
