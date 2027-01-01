#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# xfs.sh -- Test machine 1: xfstests and our own tests, over and over.
#
# A round has version 4 on main and version 5, each with all of generic/auto under KASAN,
# lockdep and kmemleak, then the tests of tests/vm, which include those for Tru64 volumes,
# and one other combination that changes from round to round. A test that fails for the
# first time runs three more times, to tell whether it always fails.
MACHINE=xfs
. "$(dirname "$0")/common.sh"
SERIAL=${SERIAL:-S666NE0T340002} JOBS=${JOBS:-12}
G=mainline-advfs-gcc-debug

again() { # the arguments of run, without the tests
	local res secs t flag i first=$RUN
	[ "$BAD" -gt 0 ] && [ "$BAD" -le 20 ] || return 0
	local -a args=("$@") tests=()
	args[0]+=-again
	while read -r res secs t flag; do
		# The slowest tests would take hours again
		[ "$res" = pass ] || [ "$res" = notrun ] || [ "$res" = timeout ] || {
			[ -f "$CT/state/seen/${args[0]}-${t//\//-}" ] || tests+=("$t"); }
	done < "$first/summary.txt"
	[ ${#tests[@]} -gt 0 ] || return 0
	mkdir -p "$CT/state/seen"
	for i in 1 2 3; do run "${args[@]}" -- "${tests[@]}"; done
	for t in "${tests[@]}"; do touch "$CT/state/seen/${args[0]}-${t//\//-}"; done
}

tru64() { # label, tree, module, kernel, tools: volumes with the layout of Tru64
	# Only copies are used. The real ones must not leave this computer, nor must their
	# contents, so do not copy the results of these.
	ADVFS_TEST_IMAGES=$DATA/images/tru64 run "$@" -j 1 -t 3600 -d "$P" -- \
	    tests/vm/tru64-images.sh
	tru64_write "$1-write" "${@:2}"
}

toolcheck() { # the tools against the module: this one starts its own guests
	local ko out
	ko=$(module main $G) || return
	# The script wants this name, and tools that are in its own tree
	ko=${ko%.ko}/advfs-linux/module/advfs.ko
	# make of a tool does not see that the library is that of another commit
	for out in lib/advfs lib/userspace; do make -s -C "$T/main/$out" clean; done > /dev/null || return
	for out in mkfs fsck advfs-replay advfsdb advfsimg-populate; do
		make -s -C "$T/main/tools/$out" clean && make -s -C "$T/main/tools/$out"
	done > /dev/null || return
	out=$CT/runs/$MACHINE/$(date +%m%d-%H%M%S)-tools-vs-kernel
	now "tools-vs-kernel: $(git -C "$T/main" rev-parse --short HEAD) on $G"
	mkdir -p "$out"
	if (cd "$T/main" && ADVFS_LOG_DIR=$out tests/vm/tools-vs-kernel.sh "$(K $G)" "$ko" 1800) > "$out/run.log" 2>&1; then
		note=pass
		find "$out" -name '*.img' -delete
	else
		note=FAIL
		bug tools-vs-kernel "tools-vs-kernel.sh: $(grep -am 1 -E 'FAIL|differ|ERROR|missing' "$out/run.log" || tail -n 1 "$out/run.log")" \
		    "$out" "cd $T/main; tests/vm/tools-vs-kernel.sh $(K $G) $ko 1800"
	fi
	echo "$(date '+%F %T') tools-vs-kernel $(git -C "$T/main" rev-parse --short HEAD) $G: $note" >> "$CT/state/$MACHINE.history"
}

posix() { # label, tree, module, kernel, tools: pjdfstest and LTP, see tests/machines/compare.py
	[ -d "$DATA/suites/ltp" ] || return 0
	cp "$HARNESS/tests/machines/compare.py" "$DATA/suites/"
	# LTP mounts its own volumes with mount(2), without the option that version 5 needs to be
	# written. So this adds it.
	gcc -shared -fPIC -O2 -x c -o "$DATA/suites/mount-v5.so" - <<-'C' || return
	#define _GNU_SOURCE
	#include <dlfcn.h>
	#include <errno.h>
	#include <stdio.h>
	#include <string.h>
	#include <sys/mount.h>
	#include <unistd.h>
	/* mount02 wants to see what the kernel says about a pointer to nowhere */
	static int bad(const char *s)
	{
		return s && access(s, F_OK) && errno == EFAULT;
	}
	int mount(const char *dev, const char *dir, const char *type, unsigned long flags, const void *data)
	{
		int (*real)(const char *, const char *, const char *, unsigned long, const void *) =
		    dlsym(RTLD_NEXT, "mount");
		const char *old = data;
		char o[4096];

		if (!type || bad(type) || bad(old) || strcmp(type, "advfs") || (old && strstr(old, "experimental")))
			return real(dev, dir, type, flags, data);
		snprintf(o, sizeof(o), "experimental%s%s", old && *old ? "," : "", old ? old : "");
		return real(dev, dir, type, flags, o);
	}
	C
	# The tree for version 5 does not have them
	[ "$2" = ct ] || cp "$HARNESS"/tests/vm/posix-*.sh "$T/$2/tests/vm/"
	ADVFS_TEST_IMAGES=$DATA/suites run "$@" -j 3 -t 14400 -s 4G -d "$P" -- tests/vm/posix-{pjdfstest,ltp-syscalls,ltp-fs}.sh
}

full() { # label, tree, module, kernel, tools, options...
	local -a tests=(-g auto)
	if [ -z "${ADVFS_FORMAT:-}" ] && [[ " $* " != *" -O "* ]]; then
		mapfile -t tests < <(awk '/^[0-9]/ { for (i = 2; i <= NF; i++) if ($i == "auto") { print "generic/" $1; break } }' \
		    "$XFSTESTS_DIR/tests/generic/group.list" | grep -vxF "$(printf '%s\n' "${SLOW[@]}")")
		QEMU_CPUS=4 run "$1-slow" "$2" "$3" "$FAST" "$5" -j 2 -t 7200 -d "$P" -- "${SLOW[@]}"
	fi
	run "$@" -- "${tests[@]}"
	again "$@"
	# These need disks larger than the 1 GB of all others
	local -a big=("$@")
	big[0]+=-16g
	run "${big[@]}" -s 16G -j 6 -- "${BIG[@]}"
	again "${big[@]}" -s 16G -j 6
}

own() { # label, tree, module, kernel, tools: tests/vm of this tree
	local -a list
	# Those that take hours are for the other machines
	mapfile -t list < <(cd "$T/$2" && printf '%s\n' tests/vm/*.sh |
	    grep -vE "$NOT_OWN" | grep -E "${OWN:-.}")
	run "$@" -j "$JOBS" -t 7200 -d "$P" -- "${list[@]}"
	again "$@" -j 4 -t 3600 -d "$P"
}

# Only tests/vm/v5-*.sh make volumes of version 5. The others make volumes of version 4,
# with this module too, so they count on their own.
own5() { # module, kernel, tools
	OWN='/v5-' NOT_OWN="$NOT_OWN|/v5-small-machine" own v5-own v5 "$@"
	QEMU_MEM=1024 run v5-own-10g v5 "$@" -j 1 -t 7200 -s 10G -d "$P" -- tests/vm/v5-small-machine.sh
	OWN='/([^v]|v[^5])[^/]*$' own v5-module-v4-volumes v5 "$@"
}

main() {
	while :; do
		reload
		P=$(drive "$SERIAL" 3) || { sleep 300; continue; }
		update
		n=$(counter xfs-round)
		D=(-j "$JOBS" -t 4500 -d "$P")
		full v4-kasan main main $G main "${D[@]}"
		own v4-own main main $G main
		tru64 tru64 main main $G main
		posix v4-posix ct main $G main
		"$HARNESS/scripts/machines/oldnew.sh" main
		"$HARNESS/scripts/machines/programs.sh" main
		toolcheck
		export ADVFS_FORMAT="-x v5 -b 4k"
		full v5-4k-kasan xfs5 v5 $G v5tools "${D[@]}"
		posix v5-posix xfs5 v5 $G v5tools
		unset ADVFS_FORMAT
		"$HARNESS/scripts/machines/oldnew.sh" v5
		"$HARNESS/scripts/machines/programs.sh" v5
		own5 v5 $G v5tools
		case $((n % 6)) in
		0) full v4-linux-6.18 main main 6.18.44-advfs-gcc-debug main "${D[@]}" ;;
		1) ADVFS_FORMAT="-x v5 -b 16k" full v5-16k-kasan xfs5 v5 $G v5tools "${D[@]}" ;;
		2) full v4-overlay main main $G main -O "${D[@]}" ;;
		3) ADVFS_FORMAT="-x v5 -b 64k" QEMU_MEM=8192 full v5-64k-kasan xfs5 v5 $G v5tools \
		    -j 5 -t 7200 -d "$P" ;;
		4) full v4-clang main main mainline-advfs-llvm-debug main "${D[@]}" ;;
		5) full v4-kcsan main main mainline-advfs-gcc-kcsan main "${D[@]}" ;;
		esac
		[ "${ONCE:-0}" = 0 ] || break
	done
}
main "$@"; exit
