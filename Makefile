# SPDX-License-Identifier: GPL-2.0-only
# AdvFS — standalone development Makefile (GNU make)
# For NetBSD src tree integration: use Makefile.netbsd in each subdirectory
#
# Usage:
#   make all        -- build everything (default compiler)
#   make all-gcc    -- build with gcc + extended warnings
#   make all-clang  -- build with clang + extended warnings
#   make san-asan   -- clang + ASan + UBSan  (sanitizer build A)
#   make san-lsan   -- clang + LSan only     (sanitizer build B)
#   make test       -- run unit tests (no VM needed)
#   make fuzz       -- damage volumes at random and repair them (SEED= RUNS= IMAGE=)
#   make lint       -- check KNF style
#   make clean      -- remove build artifacts
#   make vm-build   -- copy to shared dir and build on NetBSD VM
#   make vm-test    -- run P0 xfstests on VM
#   make hooks      -- enable git hooks (sashiko review on every commit)
#   make sashiko    -- review HEAD (or REV=a..b) with sashiko

ROOT    := $(abspath .)
CC      ?= cc
# The code looks at blocks of a disk as structs, and that breaks strict aliasing
OPT     = -O2 -g -fno-strict-aliasing
CFLAGS  = $(OPT) -std=c99 -Wall -Wextra -Werror -pedantic -I$(ROOT)/include
SSH_VM  = ssh -p 2222 -i ~/.ssh/netbsd_vm -o StrictHostKeyChecking=no root@localhost
SHARED  = $(HOME)/research/advfs/shared

SUBDIRS = lib/advfs lib/userspace tools/mkfs tools/advfsdb tools/fsck tools/advfs-replay \
	tools/advfsimg-populate tools/advfs-vrestore tools/advfs-migrate
ifeq ($(shell uname -s),Linux)
SUBDIRS += tools/defrag tools/advfs-volume
endif

WARN_FLAGS = -std=c99 -Wall -Wextra -Werror -Wshadow \
	-Wstrict-prototypes -Wdouble-promotion \
	-Wformat=2 -Wundef
BASE_FLAGS = -I$(ROOT)/include -D_POSIX_C_SOURCE=200809L

# Build A: ASan + UBSan — catches OOB, UAF, signed overflow, misalignment
SAN_FLAGS_ASAN = -fsanitize=address,undefined -fno-sanitize-recover=all -g -O1

# Build B: LSan only — catches memory/fd leaks (incompatible with ASan)
SAN_FLAGS_LSAN = -fsanitize=leak -fno-sanitize-recover=all -g -O1

.PHONY: all all-gcc all-clang san-asan san-lsan test fuzz tru64 lint clean vm-build vm-test check-headers qa dashboard hooks sashiko

all:
	@for d in $(SUBDIRS); do $(MAKE) -C $$d CC=$(CC) CFLAGS="$(CFLAGS)" || exit 1; done

all-gcc:
	$(MAKE) CC=gcc CFLAGS="$(OPT) $(WARN_FLAGS) $(BASE_FLAGS)" all

all-clang:
	$(MAKE) CC=clang CFLAGS="$(OPT) $(WARN_FLAGS) $(BASE_FLAGS)" all

san-asan:
	$(MAKE) CC=clang CFLAGS="$(WARN_FLAGS) $(SAN_FLAGS_ASAN) $(BASE_FLAGS)" all

san-lsan:
	$(MAKE) CC=clang CFLAGS="$(WARN_FLAGS) $(SAN_FLAGS_LSAN) $(BASE_FLAGS)" all

test: check-headers all
	$(MAKE) -C tests/unit check

fuzz: all
	$(MAKE) -C tests/fuzz check
	$(MAKE) -C tests/fuzz check-old-long
	$(MAKE) -C tests/fuzz check-copy

# Images in the layout of Tru64 UNIX, needs python3
tru64:
	$(MAKE) -C tests/tru64-image check

check-headers:
	@echo "Checking headers compile standalone..."
	@printf '#include "advfs/ods.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/advfs_io.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/advfs_errno.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/ods_endian.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/advfs_units.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/ods5.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/ods_validate.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/ods_extent.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/ods_dir.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/ods_log.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@printf '#include "advfs/ods_tru64.h"\ntypedef int advfs_dummy_t;\n' | $(CC) $(CFLAGS) -x c -c - -o /dev/null
	@echo "Headers OK"

lint:
	@find . -name '*.c' -not -path '*/contrib/*' | xargs -I{} \
		indent -nbad -bap -nbc -bbo -bl -bli0 -bls -ncdb -nce -cp1 \
		       -di2 -ndj -nfc1 -nip -lp -pcs -psl -nsc -nsob -st {} | \
		diff - {} && echo "lint OK" || echo "lint FAILED"

clean:
	@for d in $(SUBDIRS) tests/unit tests/integration tests/tru64-image; do $(MAKE) -C $$d clean 2>/dev/null; done
	find . -name '*.o' -o -name '*.a' -delete

vm-build:
	@echo "Copying to shared dir..."
	rsync -a --exclude='.git' . $(SHARED)/fs_research/
	$(SSH_VM) "cd /mnt/shared/fs_research && make all"

vm-test:
	$(SSH_VM) "cd /mnt/shared/fs_research/tests/advfs-tests && make run-p0"

qa:
	@chmod +x scripts/qa.sh
	@bash scripts/qa.sh


dashboard:
	python3 scripts/scheduler.py

# Enable the git hooks: sashiko reviews every commit (docs/process/devflow.md)
hooks:
	git config core.hooksPath .githooks
	@echo "Hooks enabled: post-commit reviews with sashiko, pre-push requires clean reviews."

# Review commits with sashiko: make sashiko [REV=origin/main..HEAD]
REV ?= HEAD
sashiko:
	scripts/sashiko-review.sh $(REV)

help:
	@echo "Targets: all all-gcc all-clang san-asan san-lsan test fuzz lint clean vm-build vm-test check-headers qa hooks sashiko"
