#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# db.sh -- PostgreSQL and MySQL on a filesystem, in a VM. On image files, needs no drive.
#
#   db.sh [-t seconds] [-o results] [-s seed] [-S size] <what> <v4|v5|t64|ext4|xfs> <bzImage> <advfs.ko> <tools> [arguments]
#
# what is one of
#   cuts-pg, cuts-mysql     load and power cuts until the time is over; arguments of dbcuts.py
#   cuts-size               power cuts after a new file was written without a sync
#   pg-regress, pg-isolation  arguments: how often
#   pg-tap                  arguments: folders of PostgreSQL that have such tests
#   mysql                   arguments of mysql-test-run, such as --suite=innodb
#
# The databases are in $ADVFS_DATA_DIR/databases: src, build (PostgreSQL), pgroot (its
# installed files), mysql, perl (modules that the tests need). They are packed once.
set -euo pipefail
cd "$(dirname "$0")/../.."
DATA=${ADVFS_DATA_DIR:-/data-srv/advfs-dev}
DB=$DATA/databases LIMIT=1800 OUT= SEED=$RANDOM SIZE=24G
while getopts t:o:s:S: o; do
	case $o in
	t) LIMIT=$OPTARG ;;
	o) OUT=$OPTARG ;;
	s) SEED=$OPTARG ;;
	S) SIZE=$OPTARG ;;
	*) exit 2 ;;
	esac
done
shift $((OPTIND - 1))
[ $# -ge 5 ] || { sed -n '3,17s/^# \{0,1\}//p' "$0" >&2; exit 2; }
WHAT=$1 FS=$2 KERNEL=$3 KO=$4 TOOLS=$5
shift 5
OUT=${OUT:-$DATA/results/databases/$(date +%m%d-%H%M%S)-$FS-$WHAT}

pack() { # name, folder, what
	[ ! -f "$DB/packed/$1.tar.zst" ] || return 0
	mkdir -p "$DB/packed"
	tar -C "$2" --exclude='*.a' --exclude=mysqld-debug --exclude=lib/plugin/debug --exclude='suite/*ndb*' --exclude=suite/group_replication -cf - $3 |
	    zstd -q -T8 -3 -o "$DB/packed/$1.new" -f
	mv "$DB/packed/$1.new" "$DB/packed/$1.tar.zst"
}
exec 8> "$DB/packed.lock"
flock 8
pack pg "$DB/pgroot" .
pack pgbuild "$DB" "build perl"
pack mysql "$DB" mysql
flock -u 8

mkdir -p "$DATA/tmp"
IMG=$(mktemp -d "$DATA/tmp/db-images.XXXXXX")
trap 'rm -r -f "${IMG:?}"' EXIT
ln "$DB"/packed/*.tar.zst "$IMG/"
cp tests/machines/{dbcuts.py,db-lib.sh} tests/tru64-image/check.py "$IMG/"
gcc -shared -fPIC -O2 -Wall -x c -o "$IMG/dblwr-sync.so" - <<'C'
/* dblwr-sync.so -- LD_PRELOAD for mysqld: a write to the doublewrite files is on the disk
 *
 * With innodb_flush_method=O_DIRECT MySQL 8.4 never calls fsync() for its doublewrite files.
 * A direct write is not durable without it: a disk can have a volatile write cache, and the
 * size of a new file may not be stored yet. See dbcuts.py.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static ssize_t done(int fd, ssize_t ret)
{
	char link[40], path[4096];
	ssize_t n;

	if (ret <= 0)
		return ret;
	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	n = readlink(link, path, sizeof(path) - 1);
	if (n < 6 || memcmp(path + n - 6, ".dblwr", 6))
		return ret;
	return fdatasync(fd) ? -1 : ret;
}

#define WRITE(name)							\
ssize_t name(int fd, const void *buf, size_t len, off_t pos)		\
{									\
	static ssize_t (*real)(int, const void *, size_t, off_t);	\
									\
	if (!real)							\
		real = dlsym(RTLD_NEXT, #name);				\
	return done(fd, real(fd, buf, len, pos));			\
}
WRITE(pwrite)
WRITE(pwrite64)
C
[ ! -x "$DATA/xfsprogs/repair/xfs_repair" ] || cp "$DATA/xfsprogs/repair/xfs_repair" "$IMG/"
# With a write cache that is really lost. common.sh builds it
[ ! -f "${NULL_BLK:-}" ] || cp "$NULL_BLK" "$IMG/null_blk.ko"
printf '%s=%q\n' FS "$FS" WHAT "$WHAT" SEED "$SEED" ARGS "$*" JOBS "${JOBS:-3}" > "$IMG/settings"
case $WHAT in
cuts-*) [ -f "$IMG/null_blk.ko" ] || { echo "NULL_BLK has to be the corrected null_blk.ko" >&2; exit 2; }
	test=tests/vm/db-cuts.sh ;;
*) test=tests/vm/db-suites.sh ;;
esac
export ADVFS_TEST_IMAGES=$IMG ADVFS_TOOLS_DIR=$TOOLS XFSTESTS_DIR=${XFSTESTS_DIR:-$DATA/xfstests-uring}
export QEMU_CPUS=${QEMU_CPUS:-4} QEMU_MEM=${QEMU_MEM:-8000}
nice scripts/qemu-xfstests.sh -j 1 -t "$LIMIT" -s "$SIZE" -o "$OUT" "$KERNEL" "$KO" $test
