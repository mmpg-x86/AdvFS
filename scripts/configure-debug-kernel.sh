#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# configure-debug-kernel.sh -- Configure a kernel that checks what AdvFS does:
# memory errors (KASAN), locking (lockdep), leaks (kmemleak), undefined
# behaviour (UBSAN), object lifetimes, and injected errors. Boots in QEMU and
# on bare metal. KCSAN cannot be combined with KASAN and is not in here.
set -euo pipefail

if (( $# < 4 )); then
	printf 'usage: %s SOURCE_TREE OUTPUT_DIR BASE_CONFIG LOCALVERSION [MAKE_ARGS...]\n' "$0" >&2
	exit 2
fi

source_tree=$(realpath "$1")
output_dir=$(realpath -m "$2")
base_config=$(realpath "$3")
localversion="$4"
shift 4
extra_make_args=("$@")

mkdir -p "$output_dir"
cp "$base_config" "$output_dir/.config"

config="$source_tree/scripts/config"
cfg=(--file "$output_dir/.config")

"$config" "${cfg[@]}" \
	--set-str LOCALVERSION "$localversion" \
	--disable LOCALVERSION_AUTO \
	--disable X86_NATIVE_CPU \
	--enable GENERIC_CPU \
	--disable MAXSMP \
	--set-val NR_CPUS 256 \
	--enable PROCESSOR_SELECT \
	--enable CPU_SUP_AMD \
	--enable CPU_SUP_INTEL \
	--enable HYPERVISOR_GUEST \
	--enable PARAVIRT \
	--enable VIRTIO \
	--enable VIRTIO_PCI \
	--enable VIRTIO_BLK \
	--enable VIRTIO_CONSOLE \
	--enable VIRTIO_NET \
	--enable NET_9P \
	--enable NET_9P_VIRTIO \
	--enable 9P_FS \
	--enable SERIAL_8250 \
	--enable SERIAL_8250_CONSOLE \
	--enable DEVTMPFS \
	--enable DEVTMPFS_MOUNT \
	--enable TMPFS \
	--enable EXT4_FS \
	--enable BLK_DEV_LOOP \
	--enable BLK_DEV_ZONED \
	--module BLK_DEV_ZONED_LOOP \
	--enable BLK_DEV_MD \
	--enable MD \
	--enable BLK_DEV_DM \
	--enable DM_LOG_WRITES \
	--module DM_FLAKEY \
	--module DM_DELAY \
	--module DM_SNAPSHOT \
	--enable PROVE_RCU \
	--enable BLK_DEV_NVME \
	--enable FS_IOMAP \
	--enable DEBUG_KERNEL \
	--disable DEBUG_INFO_NONE \
	--enable DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT \
	--disable DEBUG_INFO_BTF \
	--disable DEBUG_INFO_BTF_MODULES \
	--enable FRAME_POINTER \
	--enable KASAN \
	--enable KASAN_GENERIC \
	--enable KASAN_INLINE \
	--enable KASAN_VMALLOC \
	--enable DEBUG_KMEMLEAK \
	--set-val DEBUG_KMEMLEAK_MEM_POOL_SIZE 64000 \
	--disable DEBUG_KMEMLEAK_DEFAULT_OFF \
	--enable DEBUG_VM \
	--enable DEBUG_VM_PGFLAGS \
	--enable DEBUG_OBJECTS \
	--enable DEBUG_OBJECTS_FREE \
	--enable DEBUG_OBJECTS_WORK \
	--enable DEBUG_OBJECTS_RCU_HEAD \
	--enable DEBUG_OBJECTS_TIMERS \
	--enable FAULT_INJECTION \
	--enable FAULT_INJECTION_DEBUG_FS \
	--enable FAILSLAB \
	--enable FAIL_PAGE_ALLOC \
	--enable FAIL_MAKE_REQUEST \
	--enable DEBUG_FS \
	--enable DETECT_HUNG_TASK \
	--enable SOFTLOCKUP_DETECTOR \
	--enable WQ_WATCHDOG \
	--enable MAGIC_SYSRQ \
	--enable SECURITY_SELINUX \
	--enable SECURITY_SELINUX_DEVELOP \
	--enable IKCONFIG \
	--enable IKCONFIG_PROC \
	--enable FTRACE \
	--enable FUNCTION_TRACER \
	--enable UBSAN \
	--enable UBSAN_BOUNDS \
	--enable UBSAN_SHIFT \
	--enable PROVE_LOCKING \
	--enable LOCKDEP \
	--enable DEBUG_LOCKDEP \
	--enable DEBUG_LOCK_ALLOC \
	--enable DEBUG_ATOMIC_SLEEP \
	--enable DEBUG_MUTEXES \
	--enable DEBUG_SPINLOCK \
	--enable DEBUG_RWSEMS \
	--enable DEBUG_LIST \
	--enable SLUB_DEBUG \
	--enable KALLSYMS \
	--enable KALLSYMS_ALL \
	--disable MODULE_SIG \
	--disable MODULE_SIG_FORCE

make -s -C "$source_tree" O="$output_dir" "${extra_make_args[@]}" olddefconfig

release=$(make -s -C "$source_tree" O="$output_dir" "${extra_make_args[@]}" kernelrelease)
printf 'configured %s in %s\n' "$release" "$output_dir"
