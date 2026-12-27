# SPDX-License-Identifier: GPL-2.0-only
# HP's own fixfdmn as a judge for volumes in the layout of Tru64, see README.md
CC      ?= cc
URL      = https://sourceforge.net/projects/advfs/files/AdvFS%20Tru64%20src/initial%20release/advfs_tru64_src_v1.tar.gz/download
SHA256   = a7d6bbee493e63492ffc69b1881bbb8939a02de4008f7a2344ca9be81902ee1b
ARCHIVE ?= advfs_tru64_src_v1.tar.gz
SRC      = src/advfs_tru64_src_v1
FIX      = $(SRC)/sbin/advfs/fixfdmn
# It is code of the year 2000: no prototypes, and variables in several files
CFLAGS   = -std=gnu89 -O1 -g -w -Werror=implicit-function-declaration \
           -fcommon -fno-strict-aliasing -I. -Ibuild/inc -Ibuild \
           -I$(SRC)/kernel/msfs
# Headers of Tru64 that are not in the archive.  tru64.h has what is needed.
NO_HDRS  = evm/evm.h kern/e_dyn_hash.h kern/lock.h kern/sched_prim.h \
           pthread_osf.h safe_open.h sys/fs_types.h sys/kernel.h sys/malloc.h \
           sys/mode.h sys/proplist.h sys/syslimits.h sys/vnode.h tis.h
IMAGES  ?= ../tru64-image/images

.PHONY: all get check judge

all: fixfdmn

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

# The generated volumes
check: fixfdmn
	$(MAKE) -C ../tru64-image images/done
	./check.sh $(IMAGES)

# make judge VOLUMES="1.img 2.img": all volumes of one domain
judge: fixfdmn
	./judge.sh $(VOLUMES)
