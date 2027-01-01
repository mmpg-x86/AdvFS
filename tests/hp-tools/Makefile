# SPDX-License-Identifier: GPL-2.0-only
# HP's own fixfdmn as a judge for volumes in the layout of Tru64, and the
# recovery of its kernel, see README.md
CC      ?= cc
URL      = https://sourceforge.net/projects/advfs/files/AdvFS%20Tru64%20src/initial%20release/advfs_tru64_src_v1.tar.gz/download
SHA256   = a7d6bbee493e63492ffc69b1881bbb8939a02de4008f7a2344ca9be81902ee1b
ARCHIVE ?= advfs_tru64_src_v1.tar.gz
SRC      = src/advfs_tru64_src_v1
FIX      = $(SRC)/sbin/advfs/fixfdmn
KERN     = $(SRC)/kernel/msfs/bs
# It is code of the year 2000: no prototypes, and variables in several files
CFLAGS   = -std=gnu89 -O1 -g -w -Werror=implicit-function-declaration \
           -fcommon -fno-strict-aliasing -I. -Ibuild/inc -Ibuild \
           -I$(SRC)/kernel/msfs
# Headers of Tru64 that are not in the archive.  tru64.h has what is needed.
NO_HDRS  = evm/evm.h kern/e_dyn_hash.h kern/lock.h kern/sched_prim.h \
           pthread_osf.h safe_open.h sys/fs_types.h sys/kernel.h sys/malloc.h \
           sys/mode.h sys/proplist.h sys/syslimits.h sys/vnode.h tis.h \
           kern/event.h kern/rad.h kern/thread.h sys/clu.h sys/lock_probe.h \
           sys/radset.h vm/vm_numa.h vm/vm_page.h vm/vm_ubc.h
IMAGES  ?= ../tru64-image/images

.PHONY: all get check judge

all: fixfdmn recover replayed

# The only step that needs the network
get:
	test -f $(ARCHIVE) || curl -fL -o $(ARCHIVE) '$(URL)'
	echo '$(SHA256)  $(ARCHIVE)' | sha256sum -c

$(ARCHIVE):
	@echo "first: make -C tests/hp-tools get, loads 2 MB of HP's source" >&2
	@false

src/done: $(ARCHIVE)
	echo '$(SHA256)  $(ARCHIVE)' | sha256sum -c
	mkdir -p src
	tar -xzf $(ARCHIVE) -C src --no-same-owner
	touch $@

# A set of signals is no number here, errno is a macro, and div_t is no struct
build/done: src/done messages.py Makefile
	mkdir -p $(addprefix build/inc/,$(sort $(dir $(NO_HDRS))))
	touch $(addprefix build/inc/,$(NO_HDRS))
	python3 messages.py $(FIX)/fixfdmn.msg >build/fixfdmn_msg.h
	for f in $(FIX)/*.[ch]; do sed \
	    -e 's/\([A-Za-z]*\)\.sa_mask[ 	]*= 0;/sigemptyset(\&\1.sa_mask);/' \
	    -e 's/^\([ 	]*\)extern errno;/\1/' -e 's/struct div_t/div_t/' \
	    $$f >build/$${f##*/} || exit 1; done
	touch $@

fixfdmn: build/done tru64.c tru64.h
	$(CC) $(CFLAGS) -c -o build/tru64.o tru64.c
	$(CC) $(CFLAGS) -include tru64.h -o $@ build/*.c build/tru64.o -lpthread

# Three files of the kernel, as they are.  --wrap catches what they cannot do
# without the others.
recover: build/done recover.c kernel.c kernel.h tru64.h
	mkdir -p build/recover
	for f in $(KERN)/ftx_recovery.c $(KERN)/ftx_routines.c \
	    $(KERN)/ms_logger.c recover.c; do \
	    $(CC) $(CFLAGS) -D_KERNEL -DKERNEL -include kernel.h -c \
	    -o build/recover/$$(basename $$f .c).o $$f || exit 1; done
	$(CC) -g -w -c -o build/recover/kernel.o kernel.c
	$(CC) -Wl,--wrap=ftx_fail_2,--wrap=log_donerec_nunpin -o $@ \
	    build/recover/*.o

# What our own tools make of a log
LIBU     = ../../lib/userspace
LIBS     = $(wildcard ../../lib/advfs/*.c) \
           $(filter-out %/advfs_vdump.c,$(wildcard $(LIBU)/*.c))
replayed: replayed.c $(LIBS) \
    $(wildcard $(LIBU)/include/*.h ../../include/advfs/*.h)
	$(CC) -std=c99 -Wall -Wextra -Werror -O1 -g \
	    -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	    -I../../include -I../../lib/advfs/include -I$(LIBU)/include \
	    -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64 \
	    -o $@ $(filter %.c,$^)

# What writes the log for the kernel module, for test-log-writer.py
build/log-writer.so: ../../lib/advfs/advfs_t64_log.c build/done \
    ../../lib/advfs/include/advfs_t64_log.h ../../include/advfs/ods_tru64.h
	$(CC) -std=c99 -Wall -Wextra -O1 -g -shared -fPIC -I../../include \
	    -I../../lib/advfs/include -o $@ $<

# The generated volumes
check: fixfdmn recover replayed build/log-writer.so
	$(MAKE) -C ../tru64-image images/done advfsdb_san mkfs_san \
	    fsck_san
	./check.sh $(IMAGES) ../tru64-image/advfsdb_san ../tru64-image/mkfs_san
	python3 test-recover.py
	python3 test-repaired-log.py
	python3 test-log-writer.py
	python3 test-damage.py ../tru64-image/fsck_san $(IMAGES)

# make judge VOLUMES="1.img 2.img": all volumes of one domain
judge: fixfdmn
	./judge.sh $(VOLUMES)
