#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# The test suites of PostgreSQL and MySQL, with everything they write on the filesystem
# that is tested. Started by scripts/machines/db.sh, which prepares the databases and the
# settings.
# kernel modules: xfs
set -u
ulimit -n 65536
FS=v4 WHAT=pg-regress ARGS=
. /images/settings
. /images/db-lib.sh
D=/mnt/db
[ "$FS" != xfs ] || modprobe xfs
make_fs /dev/vdb && mount_fs /dev/vdb $D || exit 1
echo 300 > /proc/sys/kernel/hung_task_timeout_secs
chmod 755 $D
mkdir $D/w && chown 2000:2000 $D/w
BASE=/data-srv/advfs-dev/databases
B=$BASE/build/postgresql-18.7
export PERL5LIB=$BASE/perl/usr/share/perl5:$BASE/perl/usr/lib/x86_64-linux-gnu/perl5/5.40
# Everything takes longer in a kernel with all checks
export PG_TEST_TIMEOUT_DEFAULT=1200 PGCTLTIMEOUT=1200 PGISOLATIONTIMEOUT=1200 MTR_START_TIMEOUT=1500
pg_tree() {
	mkdir -p $D/tree $BASE /opt/pg
	unpack pgbuild $D/tree && unpack pg $D/tree || return 1
	chown -R 2000:2000 $D/tree
	mount --bind $D/tree $BASE && mount --bind $D/tree/opt/pg /opt/pg
}
pg_server() { # with fsync, which the test instances of PostgreSQL switch off
	as_user /opt/pg/bin/initdb -D $D/w/pg -U fsgqa --no-locale -E UTF8 >/dev/null &&
	as_user tee -a $D/w/pg/postgresql.conf >/dev/null <<-CONF &&
	max_prepared_transactions = 10
	checkpoint_timeout = 30s
	max_wal_size = 256MB
	shared_buffers = 64MB
	CONF
	as_user /opt/pg/bin/pg_ctl -w -D $D/w/pg -l $D/w/log start >/dev/null
}
rc=0
start=$(date +%s)
case $WHAT in
pg-regress | pg-isolation)
	pg_tree && pg_server || exit 1
	dir=src/test/${WHAT#pg-} target=installcheck
	[ "$WHAT" != pg-regress ] || target=installcheck-parallel
	for i in $(seq "${ARGS:-1}"); do
		as_user make -s -C "$B/$dir" $target \
		    MAKELEVEL=1 2>&1 | sed 's/^/# /; s/WARNING:/warning:/' | tail -n 400
		[ "${PIPESTATUS[0]}" = 0 ] || { rc=1; cp -r "$B/$dir"/regression.* "$B/$dir/output_iso" /out/ 2>/dev/null; }
	done
	as_user /opt/pg/bin/pg_amcheck -a --install-missing --heapallindexed || rc=1
	as_user /opt/pg/bin/pg_ctl -w -D $D/w/pg stop -m fast || rc=1
	as_user /opt/pg/bin/pg_checksums --check -D $D/w/pg || rc=1
	cp $D/w/log /out/server.log ;;
pg-tap)
	pg_tree || exit 1
	# The test instances are copies of this one. That of the build has another user
	rm -r -f "$B/tmp_install/initdb-template"
	as_user /opt/pg/bin/initdb -A trust --no-sync --no-instructions --lc-messages=C --no-clean \
	    -D "$B/tmp_install/initdb-template" > /dev/null || exit 1
	for dir in $ARGS; do
		as_user make -s -C "$B/$dir" check NO_TEMP_INSTALL=1 PROVE_FLAGS="--timer -j ${JOBS:-2}" 2>&1 |
		    sed 's/WARNING:/warning:/' | tee "/out/${dir//\//-}.log" | tail -n 200
		[ "${PIPESTATUS[0]}" = 0 ] || { rc=1; mkdir -p "/out/$dir"
			cp -r "$B/$dir"/tmp_check/log "/out/$dir/"; }
	done ;;
mysql)
	unpack mysql $D/w && chown -R 2000:2000 $D/w || exit 1
	(cd $D/w/mysql/mysql-test && as_user PERL5LIB="$PERL5LIB" ./mtr --force --max-test-fail=0 --timer \
	    --parallel="${JOBS:-2}" --retry=1 --testcase-timeout=60 --suite-timeout=1000 \
	    --vardir=$D/w/var --port-base=13000 $ARGS) > /out/mtr.log 2>&1 || rc=1
	# It is a success for mysql-test-run if there was nothing to do
	grep -q '\[ pass \]' /out/mtr.log || rc=1
	grep -E '\[ (fail|retry-fail) \]' /out/mtr.log | sort -u | head -n 60
	tail -n 25 /out/mtr.log | sed 's/WARNING:/warning:/'
	[ $rc = 0 ] || tar -C $D/w/var -cf - log 2>/dev/null | zstd -q -T0 > /out/mtr-log.tar.zst ;;
esac
echo "== $WHAT on $FS: exit $rc after $(($(date +%s) - start)) s"
df -h $D | tail -n 1
umount /opt/pg $BASE 2>/dev/null
umount $D || { sleep 5; umount $D; } || rc=1
check_fs /dev/vdb || rc=1
exit $rc
