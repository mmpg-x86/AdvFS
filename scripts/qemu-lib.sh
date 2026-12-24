# SPDX-License-Identifier: GPL-2.0-only
# shellcheck shell=bash
# qemu-lib.sh -- What qemu-smoke.sh and qemu-xfstests.sh share. Sourced.

# A session from before the user was added to the kvm group does not have it
# yet. Start the script again with the group in that case.
qemu_kvm_group() { # script and its arguments
	local cmd
	[ -z "${ADVFS_ACCEL:-}" ] && [ -c /dev/kvm ] && [ ! -w /dev/kvm ] || return 0
	[ -z "${ADVFS_SG:-}" ] && command -v sg >/dev/null || return 0
	id -nG "$(id -un)" | grep -qw kvm || return 0
	printf -v cmd '%q ' "$@"
	export ADVFS_SG=1
	exec sg kvm -c "$cmd"
}

# KVM if this user can open /dev/kvm, else software emulation, which is about
# ten times slower. ADVFS_ACCEL=kvm or tcg forces one of them.
qemu_accel() {
	local accel=${ADVFS_ACCEL:-}
	if [ -z "$accel" ]; then
		if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then accel=kvm; else accel=tcg; fi
	fi
	# shellcheck disable=SC2034 # used by the scripts that source this
	case "$accel" in
	kvm) QEMU_ACCEL=(-accel kvm -cpu host) ;;
	tcg) QEMU_ACCEL=(-accel "tcg,thread=multi" -cpu EPYC-v4) ;;
	*) echo "ADVFS_ACCEL must be kvm or tcg" >&2; return 2 ;;
	esac
	export QEMU_ACCEL_NAME=$accel
}

# A clean log means nothing from a kernel that does not check. Refuse one
# without the main debug options, and name the others that are missing.
qemu_check_config() { # build directory
	local config="$1/.config" o missing=() absent=()
	if [ ! -f "$config" ]; then
		echo "no $config, cannot tell which debug options the kernel has" >&2
		return 0
	fi
	for o in KASAN PROVE_LOCKING DEBUG_ATOMIC_SLEEP DEBUG_LIST UBSAN; do
		grep -q "^CONFIG_$o=y" "$config" || missing+=("$o")
	done
	for o in KASAN_VMALLOC PROVE_RCU DEBUG_KMEMLEAK DEBUG_VM DEBUG_OBJECTS \
	    DETECT_HUNG_TASK SOFTLOCKUP_DETECTOR FAILSLAB FAIL_MAKE_REQUEST; do
		grep -q "^CONFIG_$o=y" "$config" || absent+=("$o")
	done
	[ ${#absent[@]} = 0 ] || echo "kernel lacks: ${absent[*]}"
	if [ ${#missing[@]} -gt 0 ] && [ "${ADVFS_ANY_KERNEL:-0}" != 1 ]; then
		echo "not a debug kernel, missing: ${missing[*]} (ADVFS_ANY_KERNEL=1 to run anyway)" >&2
		return 1
	fi
}

# What the kernel says when it finds a bug. Not in here: messages of AdvFS.
export KERNEL_BUG_PAT='BUG:|WARNING:|KASAN:|UBSAN:|Oops:|Call Trace:|possible circular locking|inconsistent lock state|possible recursive locking|suspicious RCU usage|general protection|unable to handle|null-ptr-deref|kernel BUG at|blocked for more than|soft lockup|unreferenced object|Kernel panic'

# Put source lines into the stack traces of a log, next to the raw log
qemu_decode() { # log, build directory, module
	local src
	src=$(sed -n 's/^source *:= *//p;s/^include \(.*\)\/Makefile$/\1/p' "$2/Makefile" 2>/dev/null | head -n 1)
	[ -x "$src/scripts/decode_stacktrace.sh" ] && [ -f "$2/vmlinux" ] || return 0
	(cd "$2" && "$src/scripts/decode_stacktrace.sh" vmlinux "$2" "$(dirname "$3")") \
		< "$1" > "$1.decoded" 2>/dev/null || rm -f "$1.decoded"
}
export -f qemu_decode
