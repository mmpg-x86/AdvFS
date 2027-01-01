# SPDX-License-Identifier: GPL-2.0-only
#
# Writer for file domains in the original Tru64 on-disk layout.
#
# The layouts and algorithms here come from the HP sources in
# advfs-bsd/legacy-msfs/dist, never from our own reader, so that a
# mistake in one of the two shows when they are compared.  A comment names
# the source file; NOTES.md lists what the sources leave open, and the
# few values that they do not have.  The structures are not those of
# include/advfs/ods.h.
"""Build AdvFS domains as Tru64 UNIX wrote them (versions 3 and 4)."""

import hashlib
import mmap
import os
import stat
import struct

BLK = 512
PG = 8192
PGBLKS = 16
CELLS = 28				# BSPG_CELLS
MCELL = 292				# sizeof(bsMCT)
MR0 = 24				# offset of bsMR0 in an mcell
R_SZ = 268				# BSC_R_SZ
TERM = 0xffffffff			# XTNT_TERM, also a hole
PERM = 0xfffffffe			# PERM_HOLE_START
NIL32 = 0xffffffff

# bs_ods.h and bs_public.h: record types
R_XTNTS, R_ATTR, R_VD_ATTR, R_DMN_ATTR, R_XTRA, R_SHADOW, R_FREE = \
    range(1, 8)
R_BFS_ATTR = 8
R_DEL_LIST = 14
R_DMN_MATTR = 15
R_INHERIT = 16
R_RSVD17 = 17
R_QUOTA = 18
R_PL_HEAD = 19
R_PL_DATA = 20
R_TRANS = 21
R_SS_ATTR = 22
R_FREEZE = 23
R_DIR_INDEX = 249
R_INDEX = 250
R_FS_TIME = 251
R_FS_DATA = 254
R_FS_STAT = 255

# reserved files
M_RBMT, M_SBM, M_BFSDIR, M_LOG, M_BMT, M_MISC, M_RBMT_EXT = range(7)
RSVD_TAGS = 6
SET_ROOT = (NIL32 - 1, 0)		# staticRootTagDirTag, {-2, 0}

VD_VIRGIN, VD_MOUNTED, VD_DISMOUNTED = range(3)
FTX_AGENT = 2				# BFD_FTX_AGENT
NO_NWR = 1				# BFD_NO_NWR
SC_DEFAULT = 1				# defServiceClass

DIRBLK = 512
IDX_MAX = 510				# IDX_MAX_ELEMENTS
SET_GID, QUOTA_GID = 1, 20		# what mkfset of Tru64 5.1B takes


def rup(x, n):
    return (x + n - 1) // n * n


def rsvd_tag(vd, kind):
    """BS_BFTAG_RSVD_INIT"""
    return ((-(vd * RSVD_TAGS + kind)) & NIL32, 0)


def mcid(page, cell):
    return page << 5 | cell


def client_attr(safety=0, req=0, opt=0):
    """bsBfClAttrT, 60 bytes"""
    return struct.pack('<3Ii4i2i2I3i', safety, req, opt, *([0] * 12))


def records(data, kind):
    """Offset of each mcell of a file with such a record, and of that"""
    for page in range(2 * PG, len(data), PG):
        for off in range(page + 16, page + 16 + CELLS * MCELL, MCELL):
            tag, settag = struct.unpack_from('<I4xI', data, off + 8)
            o = off + 24
            while tag != 0 and settag != 0 and o + 4 <= off + MCELL:
                size, k = struct.unpack_from('<HB', data, o)
                if k == 0 or size < 4 or o + size > off + MCELL:
                    break
                if k == kind:
                    yield off, o + 4
                o += (size + 3) & ~3


class Volume:
    def __init__(self, dom, idx, path, nblks):
        self.dom = dom
        self.idx = idx
        self.nblks = nblks
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644)
        os.ftruncate(self.fd, nblks * BLK)
        self.mm = mmap.mmap(self.fd, nblks * BLK)
        self.used = bytearray(nblks // dom.cluster)
        self.cursor = 0
        self.bmt = []			# disk block of each BMT page
        self.bmt_xt = []		# extents behind the first pages

    # -- blocks -------------------------------------------------------

    def mark(self, blk, n, val=1):
        c = self.dom.cluster
        assert blk % c == 0
        for i in range(blk // c, rup(blk + n, c) // c):
            assert self.used[i] != val, (self.idx, blk, n)
            self.used[i] = val

    def is_free(self, blk, n):
        c = self.dom.cluster
        a, b = blk // c, rup(blk + n, c) // c
        return b <= len(self.used) and not any(self.used[a:b])

    def alloc(self, pages, near=None):
        """One run of blocks for pages file pages."""
        c, n = self.dom.cluster, pages * PGBLKS
        blk = self.cursor if near is None else rup(near, PGBLKS)
        start = blk
        while not self.is_free(blk, n):
            blk += c
            if blk + n > self.nblks:
                assert start, 'volume full'
                blk = start = 0
        self.mark(blk, n)
        if near is None:
            self.cursor = blk + n
        return blk

    # -- mcells -------------------------------------------------------

    def bmt_off(self, page):
        return self.bmt[page] * BLK

    def cell_off(self, mc):
        return self.bmt_off(mc >> 5) + 16 + (mc & 31) * MCELL

    def init_bmt_page(self, off, page, cells=CELLS):
        """bmt_init_page()"""
        m = self.mm
        m[off:off + PG] = bytes(PG)
        struct.pack_into('<4I', m, off, mcid(page, 0), 0, cells,
                         page | self.dom.version << 27)
        for i in range(cells):
            nxt = mcid(page, i + 1) if i < cells - 1 else 0
            struct.pack_into('<I', m, off + 16 + i * MCELL, nxt)
            struct.pack_into('<HBB', m, off + 16 + i * MCELL + MR0, 4, 0, 0)

    def set_page_versions(self, version, pages=None):
        for page in range(len(self.bmt)) if pages is None else pages:
            struct.pack_into('<I', self.mm, self.bmt_off(page) + 12,
                             page | version << 27)

    def set_next_free_pg(self, page, val):
        struct.pack_into('<I', self.mm, self.bmt_off(page) + 4, val)

    def free_head_off(self):
        """The bsMcellFreeListT record, first in cell 0 of its page."""
        return self.cell_off(mcid(0 if self.dom.version >= 4 else 1, 0)) \
            + MR0 + 4

    def alloc_mcell(self, tag, settag, seg=0):
        """alloc_mcell() and init_mcell()"""
        m = self.mm
        end = NIL32 if self.dom.version >= 4 else 0
        ho = self.free_head_off()
        page, = struct.unpack_from('<I', m, ho)
        if page == end:
            self.bmt_extend()
            page, = struct.unpack_from('<I', m, ho)
        off = self.bmt_off(page)
        mc, nextpg, nfree = struct.unpack_from('<3I', m, off)
        assert nfree and mc >> 5 == page
        co = self.cell_off(mc)
        nxt, = struct.unpack_from('<I', m, co)
        nfree -= 1
        if not nfree:
            assert not nxt
            struct.pack_into('<I', m, ho, nextpg)
            nextpg = end
        struct.pack_into('<3I', m, off, nxt, nextpg, nfree)
        m[co:co + MCELL] = (b'\x5a' if self.dom.leftovers else
                            b'\0') * MCELL
        struct.pack_into('<IHH4I', m, co, 0, 0, seg, *tag, *settag)
        struct.pack_into('<HBB', m, co + MR0, 4, 0, 0)
        return Mcell(self, mc)

    def bmt_extend(self):
        """bmt_extend()"""
        n = self.dom.bmt_xtnt_pgs
        first = len(self.bmt)
        self.add_bmt_pages(self.alloc(n), n)
        struct.pack_into('<I', self.mm, self.free_head_off(), first)

    def add_bmt_pages(self, blk, n):
        first = len(self.bmt)
        end = NIL32 if self.dom.version >= 4 else 0
        self.bmt_xt.append((first, n, blk))
        self.bmt += [blk + i * PGBLKS for i in range(n)]
        for p in range(first, first + n):
            self.init_bmt_page(self.bmt_off(p), p)
            self.set_next_free_pg(p, p + 1 if p < first + n - 1 else end)


class Mcell:
    """One mcell in place.  off: where it is, for a reserved cell."""

    def __init__(self, vol, mc, off=None):
        self.vol = vol
        self.mc = mc
        self.off = vol.cell_off(mc) if off is None else off

    def setup(self, tag, settag, seg=0):
        m = self.vol.mm
        m[self.off:self.off + MCELL] = bytes(MCELL)
        struct.pack_into('<IHH4I', m, self.off, 0, 0, seg, *tag, *settag)
        struct.pack_into('<HBB', m, self.off + MR0, 4, 0, 0)
        return self

    def next(self):
        mc, vd = struct.unpack_from('<IH', self.vol.mm, self.off)
        return Mcell(self.vol.dom.vols[vd - 1], mc) if vd else None

    def set_next(self, other):
        struct.pack_into('<IH', self.vol.mm, self.off,
                         other.mc if other else 0,
                         other.vol.idx if other else 0)

    def seg(self):
        return struct.unpack_from('<H', self.vol.mm, self.off + 6)[0]

    def records(self):
        """(type, offset of the data, length of the data)"""
        o = self.off + MR0
        while True:
            cnt, typ = struct.unpack_from('<HB', self.vol.mm, o)
            if not typ:
                return
            yield typ, o + 4, cnt - 4
            o += rup(cnt, 4)

    def room(self):
        end = self.off + MR0
        for _, o, n in self.records():
            end = o + rup(n, 4)
        return self.off + MR0 + R_SZ - end - 8, end

    def add(self, typ, data):
        """bmtr_assign(); None if the record does not fit"""
        free, o = self.room()
        if free < len(data):
            return None
        m = self.vol.mm
        struct.pack_into('<HBB', m, o, len(data) + 4, typ, 0)
        m[o + 4:o + 4 + len(data)] = data
        struct.pack_into('<HBB', m, o + rup(len(data) + 4, 4), 4, 0, 0)
        return o + 4

    def find(self, typ):
        for t, o, n in self.records():
            if t == typ:
                return o, n
        return None


def xtnts_rec(xa, count=1, chain=(0, 0), extra=0, kind=(0, 0, 0)):
    """bsXtntRT with room for extra more descriptors behind it.  kind: 2 for a
    striped file, rsvd1, and the pages in a row on a stripe"""
    r = struct.pack('<7I', kind[0], chain[0], chain[1], kind[1], 0, PGBLKS,
                    kind[2])
    r += bytes(8)			# delLink
    r += bytes(20)			# delRst
    if xa is None:			# version 3: not used
        return r + b'\xff' * 20
    r += struct.pack('<HH', count, len(xa))
    for p, b in xa:
        r += struct.pack('<2I', p, b)
    return r.ljust(76 + extra, b'\0')


class Bitfile:
    """A file with a tag: primary mcell, records and storage."""

    def __init__(self, fset, tag, vol, safety=0, req=SC_DEFAULT):
        self.fset = fset
        self.dom = fset.dom
        self.tag = tag
        self.vol = vol
        self.map = {}			# page -> (volume, block)
        self.perm = set()		# permanent holes of a clone
        self.npages = 0
        self.clone_cnt = fset.clone_cnt
        self.clone_id = 0
        self.max_clone_pgs = 0
        self.orig = None
        self.left = ()			# what cut() has taken from it
        self.stripes = None		# their number, and pages in a row
        self.stripe = None		# the only one of them that this has
        self.first = 0			# first page that the map is for
        self.safety, self.req = safety, req
        self.prim = vol.alloc_mcell(tag, fset.tag)
        self.init_prim()

    def init_prim(self):
        """new_mcell() in bs_create.c"""
        self.attr_off = self.prim.add(R_ATTR, self.attr())
        v4 = self.dom.version >= 4
        self.xt_off = self.prim.add(
            R_XTNTS, xtnts_rec([(0, TERM)] if v4 else None))

    def attr(self):
        return struct.pack('<6I2h', 3, PGBLKS, self.dom.next_ftx(),
                           self.clone_id, self.clone_cnt,
                           self.max_clone_pgs, 0, 0) + \
            client_attr(self.safety, self.req)

    # -- records ------------------------------------------------------

    def chain(self):
        c = self.prim
        while c:
            yield c
            c = c.next()

    def find_rec(self, typ):
        for c in self.chain():
            r = c.find(typ)
            if r:
                return c, r[0], r[1]
        return None

    def insert_mcell(self, after, vol=None):
        """bmt_alloc_link_mcell()"""
        new = (vol or after.vol).alloc_mcell(self.tag, self.fset.tag,
                                             after.seg() + 1)
        new.set_next(after.next())
        after.set_next(new)
        return new

    def put_rec(self, typ, data):
        """bmtr_put_rec(): replace a record or add it"""
        self.cow_meta()
        r = self.find_rec(typ)
        if r:
            assert r[2] == len(data)
            r[0].vol.mm[r[1]:r[1] + r[2]] = data
            return
        for c in self.chain():
            if c.add(typ, data) is not None:
                return
        c = self.insert_mcell(self.prim)
        assert c.add(typ, data) is not None

    # -- storage ------------------------------------------------------

    def add_stg(self, page, n, vol=None):
        """Storage for n pages, one run of blocks."""
        self.cow_meta()
        vol = vol or self.vol
        blk = vol.alloc(n)
        for i in range(n):
            assert page + i not in self.map
            off = (blk + i * PGBLKS) * BLK
            vol.mm[off:off + PG] = bytes(PG)
            self.map[page + i] = (vol, blk + i * PGBLKS)
        self.npages = max(self.npages, page + n)

    def pg(self, page):
        """(mmap, offset) of a page that has storage"""
        vol, blk = self.map[page]
        return vol.mm, blk * BLK

    def pin(self, page):
        """The same for a page that is about to change."""
        self.cow_meta()
        self.cow_page(page)
        return self.pg(page)

    def write(self, page, data):
        m, o = self.pin(page)
        m[o:o + len(data)] = data

    def read(self, page):
        if page in self.map:
            m, o = self.pg(page)
            return m[o:o + PG]
        if self.orig and page not in self.perm and \
                page < self.max_clone_pgs:
            for left in self.orig.left:
                if left.first <= page < left.npages:
                    return left.read(page)
            return self.orig.read(page)
        return bytes(PG)

    # -- clones -------------------------------------------------------

    def cow_meta(self):
        """clone() in bs_bitfile_sets.c: the clone gets its own mcells"""
        cs = self.fset.clone
        if not cs or self.clone_cnt == self.fset.clone_cnt:
            return
        assert self.tag in cs.shared
        self.clone_cnt = self.fset.clone_cnt
        c = Bitfile.__new__(Bitfile)
        c.fset, c.dom, c.tag, c.vol = cs, self.dom, self.tag, self.vol
        c.map, c.perm, c.npages = {}, set(), 0
        c.clone_id, c.clone_cnt = cs.clone_id, cs.clone_cnt
        c.max_clone_pgs = self.npages
        c.orig = self
        c.left = ()
        c.stripes, c.stripe, c.first = self.stripes, None, 0
        c.safety, c.req = self.safety, self.req
        c.prim = self.vol.alloc_mcell(self.tag, cs.tag)
        c.init_prim()
        dst = c.prim
        for i, src in enumerate(self.chain()):
            if i:
                dst = c.insert_mcell(dst, src.vol)
            for t, o, n in src.records():
                if t not in (R_ATTR, R_XTNTS):
                    assert dst.add(t, src.vol.mm[o:o + n]) is not None
        cs.files[self.tag] = c
        cs.shared.discard(self.tag)
        cs.tagdir.set_map(self.tag, c.prim)
        struct.pack_into('<I', self.prim.vol.mm, self.attr_off + 16,
                         self.clone_cnt)

    def cow_page(self, page):
        """bs_cow_pg() for one page"""
        cs = self.fset.clone
        c = cs.files.get(self.tag) if cs else None
        if not c or page >= c.max_clone_pgs or page in c.map or \
                page in c.perm:
            return
        if page in self.map and page not in self.fresh():
            data = self.read(page)
        elif self.dom.version >= 4:
            c.perm.add(page)
            c.npages = max(c.npages, page + 1)
            return
        else:
            data = bytes(PG)
        c.add_stg(page, 1)
        m, o = c.pg(page)
        m[o:o + PG] = data

    def cut(self, page):
        """A crash in a truncate: the blocks from page on are in the list of
        their volume, with the tags of the clone's file (create_xtnt_map_hdr()
        in bs_stg.c).  The next mount gives the clone what it does not have."""
        self.cow_meta()
        left = Bitfile.__new__(Bitfile)
        left.__dict__.update(self.__dict__)
        left.fset = self.fset.clone or self.fset
        left.map = {p: b for p, b in self.map.items() if p >= page}
        left.first = page
        left.perm = set()
        left.clone_id = 1 if self.fset.clone else 0
        left.clone_cnt = left.max_clone_pgs = 0
        # A striped file leaves a part for each stripe
        for left.stripe in range(self.stripes[0]) if self.stripes else (None,):
            self.cut_part(left)
        for p in left.map:
            del self.map[p]
        self.left += left,
        self.npages = page

    def cut_part(self, left):
        """One chain of mcells with what was cut off"""
        left.prim = self.vol.alloc_mcell(self.tag, left.fset.tag)
        left.init_prim()
        # odm_create_xtnt_rec() sets only two fields, the state and cloneId
        m, at = left.prim.vol.mm, left.attr_off
        n = left.prim.find(R_ATTR)[1]
        m[at + 4:at + 12] = b'\x5a' * 8
        m[at + 16:at + n] = b'\x5a' * (n - 16)
        left.sync()
        vol = left.prim.vol
        v4 = self.dom.version >= 4
        head = Mcell(vol, mcid(0 if v4 else 1, 0)).find(R_DEL_LIST)[0]
        old, = struct.unpack_from('<I', vol.mm, head)
        struct.pack_into('<I', vol.mm, left.xt_off + 28, old)
        if old:
            at = Mcell(vol, old).find(R_XTNTS)[0]
            struct.pack_into('<I', vol.mm, at + 32, left.prim.mc)
        struct.pack_into('<I', vol.mm, head, left.prim.mc)

    def regrow(self, page, data):
        """New pages while what was cut off is still in the list.  The clone
        does not get the old ones from here."""
        self.add_stg(page, rup(len(data), PG) // PG)
        m, o = self.pg(page)
        m[o:o + len(data)] = data

    def fresh(self):
        """Pages that got their storage after the clone was made."""
        return self.fset.fresh.setdefault(self.tag, set())

    def fill_hole(self, page, n, vol=None):
        """Storage for a hole that a clone may still see."""
        self.cow_meta()
        self.fresh().update(range(page, page + n))
        for p in range(page, page + n):
            self.cow_page(p)
        self.add_stg(page, n, vol)

    # -- extent maps on disk -------------------------------------------

    def on_stripe(self, i):
        """What one stripe has, with the page numbers that it has there"""
        n, seg = self.stripes
        part = Bitfile.__new__(Bitfile)

        def places(pages):
            return {(p // seg // n) * seg + p % seg: p for p in pages
                    if p // seg % n == i}
        part.map = {q: self.map[p] for q, p in places(self.map).items()}
        part.perm = set(places(self.perm))
        part.npages = max([*part.map, *part.perm], default=-1) + 1
        part.first = min(places(range(self.first, self.npages)), default=0) \
            if self.stripe is not None else 0
        return part

    def runs(self):
        """Descriptors: (page, volume or None, block)"""
        out = []
        p = self.first
        while p < self.npages:
            if p in self.map:
                vol, blk = self.map[p]
                q = p + 1
                while self.map.get(q) == (vol, blk + (q - p) * PGBLKS):
                    q += 1
                out.append((p, vol, blk))
            elif p in self.perm:
                q = p + 1
                while q in self.perm:
                    q += 1
                out.append((p, None, PERM))
            else:
                q = p + 1
                while q < self.npages and q not in self.map and \
                        q not in self.perm:
                    q += 1
                out.append((p, None, TERM))
            p = q
        return out

    def sync(self):
        """Write the extent map; the last thing done with a file."""
        v4 = self.dom.version >= 4
        if self.stripes:
            which = range(self.stripes[0]) if self.stripe is None else \
                (self.stripe,)
            cells = []
            for i in which:
                part = self.on_stripe(i)
                new, _, _ = self.map_cells(part.runs(), part.npages, False)
                if cells:
                    cells[-1].set_next(new[0])
                cells += new
            self.put_xtnts(None, 1, cells, (
                2, self.stripe + 1
                if self.stripe is not None and self.clone_id else 0,
                self.stripes[1]))
            return
        if not v4 and not self.npages:
            return
        cells, first, count = self.map_cells(self.runs(), self.npages, v4)
        self.put_xtnts(first, count, cells)

    def put_xtnts(self, first, count, cells, kind=(0, 0, 0)):
        ch = (cells[0].vol.idx, cells[0].mc) if cells else (0, 0)
        rec = xtnts_rec(first, count, ch, kind=kind)
        self.prim.vol.mm[self.xt_off:self.xt_off + 76] = rec

    def map_cells(self, runs, npages, v4):
        """The mcells with these descriptors.  v4: the first one is in the
        primary mcell."""
        # one sub extent map per mcell
        subs = []
        first = None
        cur, vol, cap = [], self.vol, 1 if v4 else 30
        for page, v, blk in runs:
            if not cur and not v4 and not subs:
                vol = v or vol
            if len(cur) == cap or (v and v is not vol):
                # A hole goes with what is after it, and only the primary
                # mcell can be without extents
                hole = [cur.pop()] if cur and cur[-1][1] in (TERM, PERM) else []
                if cur or (v4 and not subs):
                    subs.append((vol, cur, hole[0][0] if hole else page))
                    cap = 31
                cur, vol = hole, v or vol
            cur.append((page, blk))
        subs.append((vol, cur, npages))
        cells = []
        for i, (vol, xa, end) in enumerate(subs):
            xa = xa + [(end, TERM)]
            if i == 0 and v4:
                first = xa
                continue
            c = vol.alloc_mcell(self.tag, self.fset.tag)
            d = b''.join(struct.pack('<2I', *x) for x in xa)
            if i == 0:
                h = struct.pack('<4H', vol.idx, len(subs), PGBLKS, len(xa))
                assert c.add(R_SHADOW, h + d.ljust(31 * 8, b'\0'))
            else:
                h = struct.pack('<2H', PGBLKS, len(xa))
                assert c.add(R_XTRA, h + d.ljust(32 * 8, b'\0'))
            if cells:
                cells[-1].set_next(c)
            cells.append(c)
        return cells, first, len(subs)


class TagDir:
    """bs_tagdir.c"""
    PER = 1022

    def __init__(self, dom, page):
        self.dom = dom
        self.page = page		# page number -> (mmap, offset)
        self.unmapped = None		# grows the file, set by the owner

    def init_page(self, n, free_list=0):
        m, o = self.page(n)
        m[o:o + PG] = bytes(PG)
        struct.pack_into('<2I4H', m, o, n, free_list, 1 if n else 2, 0, 0, 0)
        for i in range(self.PER):
            struct.pack_into('<2I', m, o + 16 + i * 8, 1,
                             i + 2 if i < self.PER - 1 else 0)
        m, o = self.page(0)
        struct.pack_into('<2I', m, o + 16, n + 1, n + 1)

    def alloc(self):
        """The next tag; nothing changes before insert()."""
        m0, o0 = self.page(0)
        head, uninit = struct.unpack_from('<2I', m0, o0 + 16)
        if not head:
            self.unmapped(uninit)
            self.init_page(uninit, 0)
            head = uninit + 1
        m, o = self.page(head - 1)
        slot = struct.unpack_from('<H', m, o + 8)[0] - 1
        seq, = struct.unpack_from('<H', m, o + 16 + slot * 8)
        return ((head - 1) * self.PER + slot, seq | 0x8000)

    def insert(self, tag, cell):
        m, o = self.page(tag[0] // self.PER)
        e = o + 16 + tag[0] % self.PER * 8
        nxt, = struct.unpack_from('<I', m, e + 4)
        struct.pack_into('<2HI', m, e, tag[1], cell.vol.idx, cell.mc)
        nused, = struct.unpack_from('<H', m, o + 10)
        struct.pack_into('<2H', m, o + 8, nxt, nused + 1)
        if not nxt:
            m0, o0 = self.page(0)
            m0[o0 + 16:o0 + 20] = m[o + 4:o + 8]

    def set_map(self, tag, cell):
        m, o = self.page(tag[0] // self.PER)
        struct.pack_into('<2HI', m, o + 16 + tag[0] % self.PER * 8,
                         tag[1], cell.vol.idx, cell.mc)

    def release(self, tag):
        """tagdir_remove_tag(): the file still has a user"""
        m, o = self.page(tag[0] // self.PER)
        struct.pack_into('<H', m, o + 16 + tag[0] % self.PER * 8,
                         tag[1] & 0x7fff)

    def remove(self, tag):
        """tagdir_tag_to_freelist()"""
        pg = tag[0] // self.PER
        m, o = self.page(pg)
        e = o + 16 + tag[0] % self.PER * 8
        head, nused = struct.unpack_from('<2H', m, o + 8)
        struct.pack_into('<2HI', m, e, (tag[1] & 0x7fff) + 1, 0, head)
        struct.pack_into('<2H', m, o + 8, tag[0] % self.PER + 1, nused - 1)
        if not head:
            m0, o0 = self.page(0)
            m[o + 4:o + 8] = m0[o0 + 16:o0 + 20]
            struct.pack_into('<I', m0, o0 + 16, pg + 1)


class Domain:
    def __init__(self, paths, nblks, version=4, prealloc=1, log_pages=512,
                 frag_version=1, no_frags=False,
                 id_=(0x3ad3c1f0, 0x000a5f3c), mount=(0x3ad4e2b0, 0x4c1d8),
                 now=0x3ad3c200, bmt_xtnt_pgs=128, old_log=False):
        self.version = version
        self.frag_version = frag_version
        self.no_frags = no_frags
        # New mcells have something of the file that had them before, as Tru64
        # does not clear them
        self.leftovers = False
        self.old_log = old_log          # volume 2 had the log before
        self.cluster = 16 if version >= 4 else 2
        self.id = id_
        self.mount = mount
        self.now = now
        self.log_pages = log_pages
        self.bmt_xtnt_pgs = bmt_xtnt_pgs
        self.ftx = 0
        self.sets = []
        self.vols = []
        for i, p in enumerate(paths):
            n = nblks[i] if isinstance(nblks, (list, tuple)) else nblks
            self.vols.append(Volume(self, i + 1, p, n))
        for v in self.vols:
            (self.init_v4 if version >= 4 else self.init_v3)(v, prealloc)
        v = self.vols[0]
        self.tagdir = TagDir(
            self, lambda n: (v.mm, self.tagdir_blk * BLK))
        self.tagdir.init_page(0)
        self.init_log(v)

    def next_ftx(self):
        self.ftx += 1
        return self.ftx

    def tick(self):
        self.now += 1
        return self.now, self.now * 791900123 % 1000000000

    # -- bs_init.c ----------------------------------------------------

    def rsvd_cell(self, vol, cell):
        off = vol.meta_blk * BLK + 16 + cell * MCELL
        return Mcell(vol, mcid(0, cell), off)

    def rsvd_file(self, vol, kind, xa, safety=FTX_AGENT, extra=0,
                  cell=None):
        c = self.rsvd_cell(vol, kind if cell is None else cell)
        c.setup(rsvd_tag(vol.idx, kind), SET_ROOT)
        assert c.add(R_ATTR, struct.pack('<6I2h', 3, PGBLKS, 0, 0, 0, 0, 0,
                                         0) + client_attr(safety))
        # Volumes of Tru64 5.1B have 0 for the file of the superblock
        o = c.add(R_XTNTS, xtnts_rec(xa, kind != M_MISC, extra=extra))
        if kind == M_RBMT and vol.idx == 1:
            # bsSSDmnAttrT where the log is: ss_init_dmnInfo() in vfast.c
            assert c.add(R_SS_ATTR, struct.pack(
                '<I6H6I4H2I', 0, 0, 0, 0, 0, 1, 1, *([0] * 6), 1000, 24, 30,
                0, 0, 0))
        return c, o

    def domain_recs(self, vol, ext):
        """VD_ATTR, DMN_ATTR and, where the log is, the mutable part"""
        vol.vd_attr_off = ext.add(
            R_VD_ATTR, struct.pack('<3I2H5I', *self.mount, VD_DISMOUNTED,
                                   vol.idx, 0, vol.nblks, self.cluster,
                                   PGBLKS, self.bmt_xtnt_pgs, SC_DEFAULT))
        assert vol.vd_attr_off
        assert ext.add(R_DMN_ATTR, struct.pack('<5I', *self.id, 256,
                                               *SET_ROOT))
        if vol.idx == 1 or self.old_log:
            # The older one is from before the removal of a volume
            old = vol.idx > 1
            assert ext.add(R_DMN_MATTR, struct.pack(
                '<6I2H5I', 1 - old, 0, 0, 0, 0, 0o744, len(self.vols) + old, 0,
                *rsvd_tag(1, M_BFSDIR), *rsvd_tag(1, M_LOG),
                self.log_pages))
        if vol.idx == 1:
            assert ext.add(R_TRANS, struct.pack('<4I', NIL32, 0, 0, 0))
            assert ext.add(R_FREEZE, bytes(28))

    def fake_super(self, vol):
        struct.pack_into('<I', vol.mm, 16 * BLK + 1372, 0x11081953)

    def init_v4(self, vol, prealloc):
        first = vol.idx == 1
        prealloc = max(prealloc, 1)
        tag_blks = 16 if first else 0
        sbm = max(rup(vol.nblks // 100 * 40, 16), 96 + tag_blks)
        sbm_pgs = rup(vol.nblks // 16, 65472) // 65472
        pre = sbm + sbm_pgs * PGBLKS
        vol.mark(0, 96 + tag_blks)
        vol.mark(sbm, sbm_pgs * PGBLKS)
        vol.mark(pre, prealloc * PGBLKS)
        vol.cursor = pre + prealloc * PGBLKS
        vol.sbm, vol.sbm_pgs = sbm, sbm_pgs
        self.fake_super(vol)
        vol.meta_blk = 32
        # the RBMT
        vol.init_bmt_page(32 * BLK, 0, CELLS - 1)
        rbmt, _ = self.rsvd_file(vol, M_RBMT, [(0, 32), (1, TERM)])
        ext = self.rsvd_cell(vol, M_RBMT_EXT)
        ext.setup(rsvd_tag(vol.idx, M_RBMT), SET_ROOT, 1)
        struct.pack_into('<IH', vol.mm, rbmt.off, M_RBMT_EXT, vol.idx)
        self.domain_recs(vol, ext)
        self.rsvd_cell(vol, CELLS - 1).setup(rsvd_tag(vol.idx, M_RBMT),
                                             SET_ROOT, 2)
        self.rsvd_file(vol, M_SBM, [(0, sbm), (sbm_pgs, TERM)])
        self.rsvd_file(vol, M_BFSDIR,
                       [(0, 96), (1, TERM)] if first else [(0, TERM)])
        self.tagdir_blk = 96
        _, vol.log_xt = self.rsvd_file(vol, M_LOG, [(0, TERM)], NO_NWR)
        _, vol.bmt_xt_off = self.rsvd_file(vol, M_BMT, [(0, 48), (1, TERM)])
        self.rsvd_file(vol, M_MISC, [(0, 0), (2, 64), (4, TERM)], extra=80)
        vol.pre_cell = self.rsvd_cell(vol, 7)
        vol.pre_cell.setup(rsvd_tag(vol.idx, M_BMT), SET_ROOT, 1)
        struct.pack_into('<3I', vol.mm, 32 * BLK, 8, 0, CELLS - 1 - 8)
        # the BMT
        vol.bmt = [48]
        vol.init_bmt_page(48 * BLK, 0)
        self.free_list_cell(vol, 0)
        vol.add_bmt_pages(pre, prealloc)
        vol.set_next_free_pg(0, 1)

    def init_v3(self, vol, prealloc):
        first = vol.idx == 1
        prealloc = max(prealloc, 1)
        tag_blks = 16 if first else 0
        sbm = 96 + tag_blks
        sbm_pgs = rup(vol.nblks // 2, 65472) // 65472
        pre = sbm + sbm_pgs * PGBLKS
        vol.mark(0, pre + prealloc * PGBLKS)
        vol.cursor = pre + prealloc * PGBLKS
        vol.sbm, vol.sbm_pgs = sbm, sbm_pgs
        self.fake_super(vol)
        vol.meta_blk = 32
        vol.init_bmt_page(32 * BLK, 0)
        bmt, vol.bmt_xt_off = self.rsvd_file(vol, M_RBMT,
                                             [(0, 32), (2, TERM)])
        ext = self.rsvd_cell(vol, 4)
        ext.setup(rsvd_tag(vol.idx, 0), SET_ROOT, 1)
        struct.pack_into('<IH', vol.mm, bmt.off, 4, vol.idx)
        self.domain_recs(vol, ext)
        self.rsvd_file(vol, M_SBM, [(0, sbm), (sbm_pgs, TERM)])
        self.rsvd_file(vol, M_BFSDIR,
                       [(0, 96), (1, TERM)] if first else [(0, TERM)])
        self.tagdir_blk = 96
        _, vol.log_xt = self.rsvd_file(vol, M_LOG, [(0, TERM)], NO_NWR)
        self.rsvd_file(vol, M_MISC, [(0, 0), (2, 64), (4, TERM)], extra=80)
        vol.pre_cell = self.rsvd_cell(vol, 6)
        vol.pre_cell.setup(rsvd_tag(vol.idx, 0), SET_ROOT, 2)
        struct.pack_into('<3I', vol.mm, 32 * BLK, 7, 0, CELLS - 7)
        vol.bmt = [32, 48]
        vol.init_bmt_page(48 * BLK, 1)
        self.free_list_cell(vol, 1)
        vol.add_bmt_pages(pre, prealloc)
        vol.set_next_free_pg(1, 2)

    def free_list_cell(self, vol, page):
        """bmt_init_mcell_free_list(), del_init_mcell_list()"""
        off = vol.bmt_off(page)
        struct.pack_into('<3I', vol.mm, off, mcid(page, 1), 0, CELLS - 1)
        c = Mcell(vol, mcid(page, 0))
        struct.pack_into('<I', vol.mm, c.off, 0)
        c.add(R_FREE, struct.pack('<I', page))
        c.add(R_DEL_LIST, bytes(8))

    # -- log: ms_logger.c, ftx_privates.h ------------------------------

    def init_log(self, vol):
        """lgr_open() of a new log, then log_init()"""
        n = self.log_pages
        self.log_blk = vol.alloc(n, vol.nblks // 2)
        rec = xtnts_rec([(0, self.log_blk), (n, TERM)])
        vol.mm[vol.log_xt:vol.log_xt + 76] = rec
        for p in range(n):
            pg = struct.pack('<4I2H2hHHI', 0, M_LOG, *self.id, 0, 0, 0, 0,
                             0, 0, 0)
            pg += struct.pack('<I', p + 1)
            pg = pg.ljust(PG - 72, b'\0')
            pg += bytes(60) + struct.pack('<3I', M_LOG, *self.id)
            o = (self.log_blk + p * PGBLKS) * BLK
            vol.mm[o:o + PG] = pg
        self.log_recs = []

    def log_done(self, redo=(), level=0, rpass=2, agent=99, undo=b'',
                 ftx=None):
        """Queue a transaction record; redo: (set, tag, page, [(off, b)])"""
        ftx = ftx or self.next_ftx()
        self.log_recs.append((redo, level, rpass, agent, ftx, undo))
        return ftx

    def write_log(self, first_active=None, start_page=0, start_lsn=2):
        """Write the queued records in safe format, as lgr_writev_ftx()."""
        vol = self.vols[0]
        recs, page, off, lsn = [], start_page, 0, start_lsn
        for redo, level, rpass, agent, ftx, undo in self.log_recs:
            body = undo.ljust(rup(len(undo), 4), b'\0')
            for st, tag, pgno, xts in redo:
                body += struct.pack('<6I', *st, *tag, pgno, len(xts))
                body += b''.join(struct.pack('<2I', o, len(b))
                                 for o, b in xts)
                for o, b in xts:
                    assert o % 4 == 0
                    body += b.ljust(rup(len(b), 4), b'\0')
            words = 12 + 11 + len(body) // 4
            assert words <= 2022
            if off + words > 2022:
                page, off = page + 1, 0
            recs.append([page, off, lsn, words, body, level, rpass, agent,
                         ftx, len(undo)])
            off += words
            lsn += 2
        if first_active is None:
            first_active = len(recs) - 1	# clean: only itself
        end = struct.pack('<2HI', 0xffff, 0xffff, 0)

        def addr(i):
            page, off, lsn = recs[i][:3]
            return struct.pack('<2HI', page % self.log_pages, off, lsn)

        assert page - recs[first_active][0] < self.log_pages
        pages = {}
        for i, r in enumerate(recs):
            pages.setdefault(r[0], []).append(i)
        for p, idx in pages.items():
            data = bytearray(2022 * 4)
            for i in idx:
                _, o, ls, words, body, level, rpass, agent, ftx, undo = recs[i]
                # The record of the same transaction before this one
                same = [k for k in range(i) if recs[k][8] == ftx]
                nxt = addr(i + 1) if i != idx[-1] else end
                redo_pt = first_active if i >= first_active else i
                h = nxt + (addr(i - 1) if i else end)
                h += (addr(same[-1]) if same else end) + addr(i)
                h += struct.pack('<4I', words, words - 12, ls, 0)
                h += struct.pack('<IbBh3I', 1, level, rpass, 0, ftx,
                                 *self.id)
                h += addr(redo_pt)
                h += struct.pack('<4I', agent, undo, 0, 0)
                data[o * 4:o * 4 + words * 4] = h + body
            lsn = recs[idx[0]][2]
            pg = bytearray(struct.pack('<4I2H2h', lsn, M_LOG, *self.id, 1,
                                       0, recs[idx[-1]][1], -1))
            pg += addr(min(first_active, idx[0]))
            pg += data + bytes(60) + struct.pack('<3I', M_LOG, *self.id)
            assert len(pg) == PG
            for b in range(1, 16):
                pg[PG - 72 + (b - 1) * 4:PG - 72 + b * 4] = \
                    pg[b * BLK:b * BLK + 4]
                struct.pack_into('<I', pg, b * BLK, lsn)
            # A full log goes on at its first page
            o = (self.log_blk + p % self.log_pages * PGBLKS) * BLK
            vol.mm[o:o + PG] = pg

    # -- the end ------------------------------------------------------

    def set_vd_state(self, state):
        for v in self.vols:
            struct.pack_into('<I', v.mm, v.vd_attr_off + 8, state)

    def write_bmt_map(self, vol):
        """The extents behind the first BMT page(s)."""
        if not vol.bmt_xt:
            return
        xs = []
        for p, n, b in vol.bmt_xt:
            if xs and xs[-1][2] + xs[-1][1] * PGBLKS == b:
                xs[-1][1] += n
            else:
                xs.append([p, n, b])
        assert len(xs) < 32
        xa = [(p, b) for p, _, b in xs] + [(len(vol.bmt), TERM)]
        d = b''.join(struct.pack('<2I', *x) for x in xa)
        c = vol.pre_cell
        c.add(R_XTRA, struct.pack('<2H', PGBLKS, len(xa)) +
              d.ljust(256, b'\0'))
        first = 1 if self.version >= 4 else 2
        blk = 48 if self.version >= 4 else 32
        rec = xtnts_rec([(0, blk), (first, TERM)], 2, (vol.idx, c.mc))
        vol.mm[vol.bmt_xt_off:vol.bmt_xt_off + 76] = rec

    def write_sbm(self, vol):
        bits = len(vol.used)
        for p in range(vol.sbm_pgs):
            part = vol.used[p * 65472:(p + 1) * 65472]
            words = [0] * 2046
            for i, u in enumerate(part):
                if u:
                    words[i >> 5] |= 1 << (i & 31)
            x = 0
            for w in words:
                x ^= w
            o = (vol.sbm + p * PGBLKS) * BLK
            vol.mm[o:o + PG] = struct.pack('<2I2046I', 0, x, *words)
        assert bits <= vol.sbm_pgs * 65472

    def finish(self, state=VD_DISMOUNTED, log=True):
        for s in self.sets:
            s.sync()
        self.set_vd_state(state)
        if log:
            for _ in range(5):
                self.log_done()
            self.write_log()
        for v in self.vols:
            self.write_bmt_map(v)
            self.write_sbm(v)

    def close(self):
        for v in self.vols:
            v.mm.flush()
            v.mm.close()
            os.close(v.fd)


class RootSet:
    """The set that the tag directories of the file sets are files of."""

    def __init__(self, dom):
        self.dom = dom
        self.tag = SET_ROOT
        self.clone = None
        self.clone_cnt = 0
        self.fresh = {}


class Node:
    """What a listing says about a file."""

    def __init__(self, bf, mode, uid, gid, parent):
        self.bf = bf
        self.tag = bf.tag
        self.mode = mode
        self.uid, self.gid = uid, gid
        self.rdev = 0
        self.size = 0
        self.nlink = 1
        self.atime = self.mtime = self.ctime = (0, 0)
        self.parent = parent
        self.frag = (0, 0)
        self.frag_page = 0
        self.target = None
        self.xattr = {}
        self.kids = {}
        self.index = None
        self.hidden = False

    def copy(self):
        n = Node.__new__(Node)
        n.__dict__.update(self.__dict__)
        n.kids = {}
        n.xattr = dict(self.xattr)
        return n

    def pack(self):
        """struct fs_stat, 88 bytes"""
        return struct.pack(
            '<2I4Iq6iI2I2I3I', *self.tag, self.mode, self.uid, self.gid,
            self.rdev, self.size, *self.atime, *self.mtime, *self.ctime, 0,
            *self.parent, *self.frag, self.nlink, self.frag_page, 0)


class FileSet:
    def __init__(self, dom, name, vol=None, clone_of=None):
        self.dom = dom
        self.name = name
        self.root_set = RootSet(dom)
        self.clone = None
        self.clone_cnt = 0
        self.clone_id = 0
        self.orig = clone_of
        self.num_clones = 0
        self.next_clone = (0, 0)
        self.fresh = {}
        self.files = {}
        self.shared = set()
        self.frag_grps = [[NIL32, NIL32] for _ in range(8)]
        self.frag_version = dom.frag_version
        self.text = False
        self.free_frag_grps = 0
        self.context = [0] * 8
        self.frag_tag = (0, 0)
        self.place = None
        self.vol = vol or dom.vols[0]
        # bfs_create()
        self.tag = dom.tagdir.alloc()
        self.dirbf = Bitfile(self.root_set, self.tag, self.vol, FTX_AGENT)
        dom.tagdir.insert(self.tag, self.dirbf.prim)
        self.put_attr()
        # QSTS_DEFAULT, less what a mount without quota turns off
        q = 4 | 8 | 0x80 | 0x100
        if dom.version >= 4:
            q |= 0x400
        self.dirbf.put_rec(R_QUOTA, struct.pack(
            '<15I', *([0] * 10), q, 0, 0, 0, 0))
        self.dirbf.put_rec(R_RSVD17, struct.pack('<8i', 4, 5, 0, 5, 50, 100,
                                                 0, 0))
        self.tagdir = TagDir(dom, self.dirbf.pg)
        self.tagdir.unmapped = self.grow_tagdir
        dom.sets.append(self)
        if clone_of:
            return
        # rbf_bfs_create() and fs_create_file_set()
        self.grow_tagdir(0)
        self.tagdir.init_page(0)
        self.fragbf = self.create_bf(FTX_AGENT)
        self.frag_tag = self.fragbf.tag
        self.put_attr()
        root = self.create_bf(FTX_AGENT)
        root.put_rec(R_INHERIT, client_attr(0, SC_DEFAULT))
        self.root = self.new_node(root, stat.S_IFDIR | 0o755, 0, 0,
                                  root.tag, False)
        # The time of a mount
        root.put_rec(R_FS_TIME, struct.pack('<I', dom.mount[0]))
        self.init_dir(self.root, self.root)
        self.root.nlink = 3
        tags = self.create_bf(FTX_AGENT)
        t = self.new_node(tags, stat.S_IFDIR | 0o700, 0, 0, root.tag, False)
        self.init_dir(t, self.root)
        t.nlink = 2
        self.link(self.root, '.tags', t)
        ctx = [*root.tag, *t.tag]
        for name in ('quota.user', 'quota.group'):
            bf = self.create_bf(FTX_AGENT)
            n = self.new_node(bf, stat.S_IFREG | 0o640, 0, QUOTA_GID,
                              root.tag)
            bf.add_stg(0, 1)
            n.size = PG
            self.put_stat(n)
            self.link(self.root, name, n)
            ctx += bf.tag
        self.context = ctx
        for n in (self.root, t):
            self.put_stat(n)
        self.put_attr()

    # -- the set ------------------------------------------------------

    def grow_tagdir(self, page):
        if page >= self.dirbf.npages:
            self.dirbf.add_stg(page, 8)		# BS_TD_XPND_PGS

    def put_attr(self):
        """bsBfSetAttrT, 216 bytes"""
        d = struct.pack('<4I', *self.dom.id, *self.tag)
        d += struct.pack('<2I', *self.frag_tag)
        d += struct.pack('<2I', *self.next_clone)
        d += struct.pack('<2I', *(self.orig.tag if self.orig else (0, 0)))
        d += bytes(8)
        # BFS_ODS_VALID, BFS_OD_NOFRAG
        d += struct.pack('<2H9I', 1, 2 if self.dom.no_frags else 0,
                         self.clone_id, self.clone_cnt,
                         self.num_clones, 0x4000 + self.tag[0],
                         self.free_frag_grps, 0, 0, SET_GID, 0o744)
        d += self.name.encode().ljust(32, b'\0')
        d += struct.pack('<8I', *self.context)
        for g in self.frag_grps:
            d += struct.pack('<2I', *g)
        self.dirbf.put_rec(R_BFS_ATTR, d)

    def pick_vol(self):
        return self.place or self.vol

    def create_bf(self, safety=0, vol=None):
        tag = self.tagdir.alloc()
        bf = Bitfile(self, tag, vol or self.pick_vol(), safety)
        self.tagdir.insert(tag, bf.prim)
        self.files[tag] = bf
        return bf

    # -- nodes --------------------------------------------------------

    def new_node(self, bf, mode, uid, gid, parent, inherit=True):
        n = Node(bf, mode, uid, gid, parent)
        n.atime = n.mtime = n.ctime = self.dom.tick()
        bf.put_rec(R_FS_STAT, n.pack())
        if inherit and stat.S_ISDIR(mode):
            bf.put_rec(R_INHERIT, client_attr(0, SC_DEFAULT))
        return n

    def put_stat(self, n):
        n.bf.put_rec(R_FS_STAT, n.pack())

    def lookup(self, path):
        n = self.root
        for c in path.split('/'):
            if c:
                n = n.kids[c]
        return n

    def split(self, path):
        d, _, name = path.rpartition('/')
        return self.lookup(d), name

    def make(self, path, mode, uid=0, gid=0, vol=None):
        d, name = self.split(path)
        isdir = stat.S_ISDIR(mode)
        bf = self.create_bf(FTX_AGENT if isdir else 0, vol)
        n = self.new_node(bf, mode, uid, gid, d.tag)
        self.link(d, name, n)
        return n

    def mkdir(self, path, mode=0o755, uid=0, gid=0, vol=None):
        d, _ = self.split(path)
        n = self.make(path, stat.S_IFDIR | mode, uid, gid, vol)
        self.init_dir(n, d)
        n.nlink = 2
        d.nlink += 1
        self.put_stat(n)
        self.put_stat(d)
        return n

    def mknod(self, path, mode, major=0, minor=0, uid=0, gid=0):
        n = self.make(path, mode, uid, gid)
        # 12 bits major, 20 bits minor (NOTES.md)
        n.rdev = major << 20 | minor
        self.put_stat(n)
        return n

    def symlink(self, path, target, uid=0, gid=0):
        n = self.make(path, stat.S_IFLNK | 0o777, uid, gid)
        t = target.encode()
        n.target = target
        n.size = len(t)
        if len(t) <= R_SZ - 8:			# bmtr_max_rec_size()
            n.bf.put_rec(R_FS_DATA, t)
        else:
            n.bf.add_stg(0, rup(len(t), PG) // PG)
            n.bf.write(0, t)
        self.put_stat(n)
        return n

    def hardlink(self, path, node):
        d, name = self.split(path)
        self.link(d, name, node)
        node.nlink += 1
        node.ctime = self.dom.tick()
        self.put_stat(node)

    # -- file data ----------------------------------------------------

    def file(self, path, size, mode=0o644, uid=0, gid=0, holes=(),
             vol=None, chunk=None, frag=True, vols=None):
        """A file with made up content; holes: ranges of pages."""
        n = self.make(path, stat.S_IFREG | mode, uid, gid, vol)
        if self.text:			# for images that get small with xz
            data = b''.join(b'%s %d\n' % (path.encode(), i)
                            for i in range(size // (len(path) + 3) + 1))[:size]
        else:
            data = hashlib.shake_128(path.encode()).digest(size)
        skip = {p for a, b in holes for p in range(a, b)}
        self.fill(n, data, skip, chunk, frag, vols)
        return n

    def fill(self, n, data, skip=(), chunk=None, frag=True, vols=None):
        size = len(data)
        pages = rup(size, PG) // PG
        tail = size % PG
        # fs_create_frag()
        fragged = frag and size and tail and tail <= 7 * 1024 and \
            not skip and (PG - tail) * 100 // size >= 5
        if fragged:
            pages -= 1
        p = i = 0
        while p < pages:
            if p in skip:
                p += 1
                continue
            q = p
            while q < pages and q not in skip and \
                    (not chunk or q - p < chunk):
                q += 1
            n.bf.add_stg(p, q - p, vols[i % len(vols)] if vols else None)
            i += 1
            for k in range(p, q):
                n.bf.write(k, data[k * PG:(k + 1) * PG])
            p = q
        if fragged:
            typ = rup(tail, 1024) // 1024
            f = self.frag_alloc(typ)
            n.frag, n.frag_page = (f, typ), pages
            self.frag_write(f, data[pages * PG:])
        n.size = size
        n.mtime = n.ctime = self.dom.tick()
        self.put_stat(n)

    def frag_write(self, f, data):
        o = f * 1024
        while data:
            m, po = self.fragbf.pin(o // PG)
            k = min(len(data), PG - o % PG)
            m[po + o % PG:po + o % PG + k] = data[:k]
            data, o = data[k:], o + k

    def content_md5(self, n):
        # The sparse fixture has an 8 GiB hole. Hash one page at a time.
        digest = hashlib.md5()
        end = n.frag_page * PG if n.frag[1] else n.size
        for offset in range(0, end, PG):
            digest.update(n.bf.read(offset // PG)[:end - offset])
        if n.frag[1]:
            fb = self.files.get(self.frag_tag) or self.orig.fragbf
            o, k = n.frag[0] * 1024, n.size - n.frag_page * PG
            a = b''.join(fb.read(p)
                         for p in range(o // PG, (o + k - 1) // PG + 1))
            digest.update(a[o % PG:o % PG + k])
        return digest.hexdigest()

    # -- frags: bs_bitfile_sets.c --------------------------------------

    def frag_header(self, pg, typ, nxt):
        """frag_group_init(), or a group without a type"""
        m, o = self.fragbf.pin(pg)
        m[o:o + 1024] = bytes(1024)
        if self.frag_version == 0:
            return self.frag_header_v0(pg, typ, nxt)
        lst = [0] * 128
        cnt = 0
        if typ:
            cnt = 127 // typ
            slot = 1
            if self.dom.version >= 4:
                slot = {2: 2, 6: 2, 4: 4}.get(typ, 1)
            lst[0] = slot
            for _ in range(cnt - 1):
                lst[slot] = slot + typ
                slot += typ
            lst[slot] = 0xffff
        else:
            lst[0] = 0xffff
        struct.pack_into('<5Ii6I', m, o, NIL32, NIL32, nxt, pg, typ, cnt,
                         *self.dom.id, *self.tag, 1, pg * 8 + 1
                         if typ else 0)
        struct.pack_into('<128H', m, o + 48, *lst)

    # Before AdvFS V3 the free frags of a group were linked through headers in
    # the frags. HP's code still has the branches for "version == 0", but not
    # the ones that made such a group: that is taken from what they expect.

    def frag_link_v0(self, f, typ, nxt):
        """The header of a free frag, fragHdrT"""
        m, o = self.fragbf.pin(f // 8)
        struct.pack_into('<3I', m, o + f % 8 * 1024, nxt, f, typ)

    def frag_header_v0(self, pg, typ, nxt):
        cnt = 127 // typ if typ else 0
        ids = [pg * 8 + 1 + i * typ for i in range(cnt)]
        m, o = self.fragbf.pin(pg)
        struct.pack_into('<5Ii4I', m, o, ids[0] if ids else NIL32,
                         ids[-1] if ids else NIL32, nxt, pg, typ, cnt,
                         *self.dom.id, *self.tag)
        for f, n in zip(ids, ids[1:] + [NIL32]):
            self.frag_link_v0(f, typ, n)

    def frag_is_v0(self, pg):
        m, o = self.fragbf.pg(pg)
        return struct.unpack_from('<I', m, o + 40)[0] == 0

    def frag_alloc(self, typ):
        g = self.frag_grps
        if g[typ][0] == NIL32:
            if g[0][0] == NIL32:
                first = self.fragbf.npages
                self.fragbf.fresh().update(range(first, first + 48))
                self.fragbf.add_stg(first, 48)
                for pg in (first + 32, first + 16, first):
                    self.frag_header(pg, 0, g[0][0])
                    g[0][0] = pg
                    if g[0][1] == NIL32:
                        g[0][1] = pg
                    self.free_frag_grps += 1
            pg = g[0][0]
            m, o = self.fragbf.pg(pg)
            g[0][0], = struct.unpack_from('<I', m, o + 8)
            if g[0][0] == NIL32:
                g[0][1] = NIL32
            self.frag_header(pg, typ, NIL32)
            g[typ] = [pg, pg]
            self.free_frag_grps -= 1
        pg = g[typ][0]
        m, o = self.fragbf.pin(pg)
        if self.frag_is_v0(pg):
            f, = struct.unpack_from('<I', m, o)
            slot = f - pg * 8
            mf, of = self.fragbf.pin(f // 8)
            nxt, me, t = struct.unpack_from('<3I', mf, of + f % 8 * 1024)
            assert (me, t) == (f, typ)
            struct.pack_into('<I', mf, of + f % 8 * 1024, NIL32)
            struct.pack_into('<I', m, o, nxt)
            if nxt == NIL32:
                struct.pack_into('<I', m, o + 4, NIL32)
        else:
            slot, = struct.unpack_from('<H', m, o + 48)
            m[o + 48:o + 50] = m[o + 48 + slot * 2:o + 50 + slot * 2]
        left = struct.unpack_from('<i', m, o + 20)[0] - 1
        struct.pack_into('<i', m, o + 20, left)
        if not left:
            g[typ][0], = struct.unpack_from('<I', m, o + 8)
            if g[typ][0] == NIL32:
                g[typ][1] = NIL32
            struct.pack_into('<I', m, o + 8, NIL32)
        self.put_attr()
        return pg * 8 + slot

    def frag_free(self, f, typ):
        """bs_frag_dealloc()"""
        g = self.frag_grps
        pg = f // 128 * 16
        slot = f % 128
        m, o = self.fragbf.pin(pg)
        if self.frag_is_v0(pg):
            last, = struct.unpack_from('<I', m, o + 4)
            if last != NIL32:
                ml, ol = self.fragbf.pin(last // 8)
                struct.pack_into('<I', ml, ol + last % 8 * 1024, f)
            else:
                struct.pack_into('<I', m, o, f)
            self.frag_link_v0(f, typ, NIL32)
            struct.pack_into('<I', m, o + 4, f)
        else:
            m[o + 48 + slot * 2:o + 50 + slot * 2] = m[o + 48:o + 50]
            struct.pack_into('<H', m, o + 48, slot)
        cnt = struct.unpack_from('<i', m, o + 20)[0] + 1
        struct.pack_into('<i', m, o + 20, cnt)
        if cnt == 1:
            if g[typ][1] != NIL32:
                ml, ol = self.fragbf.pin(g[typ][1])
                struct.pack_into('<I', ml, ol + 8, pg)
            else:
                g[typ][0] = pg
            g[typ][1] = pg
        self.put_attr()

    # -- directories: fs_dir_init.c, fs_dir_lookup.c --------------------

    def dir_page(self, d, page):
        m, o = d.bf.pin(page)
        m[o:o + PG] = bytes(PG)
        for s in range(0, PG, DIRBLK):
            struct.pack_into('<I2H', m, o + s, 0, DIRBLK, 0)
        struct.pack_into('<3I', m, o + PG - 12, PG - DIRBLK, 0, 1)

    def init_dir(self, d, parent):
        d.bf.add_stg(0, 1)
        self.dir_page(d, 0)
        d.size = PG
        d.hint = 0
        self.dir_insert(d, b'.', d.tag)
        self.dir_insert(d, b'..', parent.tag)
        self.put_stat(d)

    @staticmethod
    def entries(m, o):
        """(offset in the page, tag number, size, name length)"""
        last, = struct.unpack_from('<I', m, o + PG - 12)
        p = 0
        while p <= last:
            num, size, cnt = struct.unpack_from('<I2H', m, o + p)
            yield p, num, size, cnt
            p += size

    def dir_insert(self, d, name, tag):
        need = 8 + len(name) + 4 - len(name) % 4 + 8
        for page in range(d.hint, d.size // PG):
            m, o = d.bf.pg(page)
            last, = struct.unpack_from('<I', m, o + PG - 12)
            for p, num, size, _ in self.entries(m, o):
                real = size - 12 if p == last else size
                if not num and real >= need:
                    break
            else:
                continue
            break
        else:
            page = d.size // PG
            d.bf.fresh().add(page)
            d.bf.add_stg(page, 1)
            self.dir_page(d, page)
            d.size += PG
            d.hint = page
            p, size, real, last = 0, DIRBLK, DIRBLK, PG - DIRBLK
        m, o = d.bf.pin(page)
        used = need
        if real - need >= 20:
            struct.pack_into('<I2H', m, o + p + need, 0, size - need, 0)
            if p == last:
                struct.pack_into('<I', m, o + PG - 12, last + need)
        else:
            used = size
        pad = 4 - len(name) % 4
        struct.pack_into('<I2H', m, o + p, tag[0], used, len(name))
        e = o + p + 8
        m[e:e + len(name) + pad] = name + bytes(pad)
        struct.pack_into('<2I', m, e + len(name) + pad, *tag)

    def link(self, d, name, node):
        assert name not in d.kids and not d.index
        self.dir_insert(d, name.encode(), node.tag)
        d.kids[name] = node
        d.mtime = d.ctime = self.dom.tick()
        self.put_stat(d)

    def dir_remove(self, d, name):
        """remove_dir_ent(): the space joins its free neighbours"""
        b = name.encode()
        for page in range(d.size // PG):
            m, o = d.bf.pg(page)
            prev = None
            for p, num, size, cnt in self.entries(m, o):
                if num and m[o + p + 8:o + p + 8 + cnt] == b:
                    break
                prev = (p, size) if not num else None
            else:
                continue
            break
        else:
            raise KeyError(name)
        m, o = d.bf.pin(page)
        last, = struct.unpack_from('<I', m, o + PG - 12)
        end = p + size
        if p % DIRBLK and prev and prev[0] + prev[1] == p:
            p, size = prev[0], end - prev[0]
        if end % DIRBLK and end < PG:
            num, more, _ = struct.unpack_from('<I2H', m, o + end)
            if not num:
                size += more
                end += more
        struct.pack_into('<I2H', m, o + p, 0, size, 0)
        if end > last:
            struct.pack_into('<I', m, o + PG - 12, p)
        d.hint = 0
        del d.kids[name]
        d.mtime = d.ctime = self.dom.tick()
        self.put_stat(d)

    def unlink(self, path):
        """Remove a file whose storage nobody else needs."""
        d, name = self.split(path)
        n = d.kids[name]
        self.dir_remove(d, name)
        n.nlink -= 1
        if n.nlink:
            n.ctime = self.dom.tick()
            self.put_stat(n)
            return
        assert not self.clone or n.tag not in self.clone.shared
        assert not self.clone or n.tag not in self.clone.files
        if n.frag[1]:
            self.frag_free(*n.frag)
        for vol, blk in n.bf.map.values():
            vol.mark(blk, PGBLKS, 0)
        self.free_mcells(n.bf)
        self.tagdir.remove(n.tag)
        del self.files[n.tag]

    def free_mcells(self, bf):
        """bmt_free_mcell(): to the head of the list of the page"""
        for c in list(bf.chain()):
            m = c.vol.mm
            off = c.vol.bmt_off(c.mc >> 5)
            head, nextpg, nfree = struct.unpack_from('<3I', m, off)
            m[c.off:c.off + MCELL] = bytes(MCELL)
            struct.pack_into('<I', m, c.off, head)
            struct.pack_into('<HBB', m, c.off + MR0, 4, 0, 0)
            if not nfree:
                ho = c.vol.free_head_off()
                nextpg, = struct.unpack_from('<I', m, ho)
                struct.pack_into('<I', m, ho, c.mc >> 5)
            struct.pack_into('<3I', m, off, c.mc, nextpg, nfree + 1)

    # -- index files: bs_index.c ----------------------------------------

    def make_index(self, d, fill=300):
        """The two trees, as idx_convert_dir() and the inserts leave them"""
        names, free = [], []
        run = None      # goes on in the next page: idx_glom_entry_int()
        for page in range(d.size // PG):
            m, o = d.bf.pg(page)
            last, = struct.unpack_from('<I', m, o + PG - 12)
            for p, num, size, cnt in self.entries(m, o):
                a = page * PG + p
                if num:
                    names.append((idx_hash(m[o + p + 8:o + p + 8 + cnt]), a))
                    run = None
                    continue
                if p == last:
                    size = PG - p
                if run and run[0] + run[1] == a:
                    run[1] += size
                else:
                    run = [a, size]
                    free.append(run)
        names.sort(key=lambda e: e[0])
        ix = self.create_bf(FTX_AGENT, d.bf.vol)
        nodes = [None, None]
        root0, lev0 = self.build_tree(nodes, 0, names, fill, True)
        root1, lev1 = self.build_tree(nodes, 1, free, fill, False)
        ix.add_stg(0, len(nodes))
        for i, b in enumerate(nodes):
            ix.write(i, b)
        ix.put_rec(R_INDEX, struct.pack('<4I', root0, root1, lev0, lev1))
        d.bf.put_rec(R_DIR_INDEX, struct.pack('<2I', *ix.tag))
        d.index = ix

    @staticmethod
    def build_tree(nodes, page, ents, fill, names):
        """Put a sorted list into nodes; the first leaf is node page."""
        level = 0
        while True:
            parts = [ents[i:i + fill] for i in range(0, len(ents), fill)]
            parts = parts or [[]]
            pgs = [page]
            for _ in parts[1:]:
                pgs.append(len(nodes))
                nodes.append(None)
            for i, part in enumerate(parts):
                right = pgs[i + 1] if i + 1 < len(pgs) else -1
                if names:
                    left = 1 if i == 0 else 0
                else:
                    left = pgs[i - 1] if i else -1
                b = struct.pack('<Q2i2Q', len(part), left, right, 0, 0)
                b += b''.join(struct.pack('<2Q', *e) for e in part)
                nodes[pgs[i]] = b.ljust(PG, b'\0')
            if len(parts) == 1:
                return pgs[0], level
            ents = [(part[-1][0], pg) for part, pg in zip(parts, pgs)]
            level += 1
            page = len(nodes)
            nodes.append(None)

    # -- property lists: msfs_proplist.c --------------------------------

    def setxattr(self, n, name, value, flags=0):
        """msfs_pl_set_entry() for a new name"""
        v4 = self.dom.version >= 4
        num = len(n.xattr) + 1
        n.xattr[name] = value
        nb = name.encode() + b'\0'
        body = nb.ljust(rup(len(nb), 8), b'\0')
        body += value.ljust(rup(len(value), 8), b'\0')
        assert len(body) <= 1548
        large = len(body) > (R_SZ - 8) // 2
        if large:
            flags |= 0x0100000000000000
        head = struct.pack('<Q', flags)
        if v4:
            head += struct.pack('<2I', num, 0)
        head += struct.pack('<2I', len(nb), len(value))
        cell = R_SZ - 8 if large else len(head) + len(body)
        k = cell - len(head)
        rec, rest = head + body[:k], body[k:]
        bf = n.bf
        bf.cow_meta()
        for c in bf.chain():
            if c.add(R_PL_HEAD, rec) is not None:
                break
        else:
            c = bf.insert_mcell(bf.prim)
            assert c.add(R_PL_HEAD, rec) is not None
        seg = 0
        step = R_SZ - 8 - (8 if v4 else 0)
        while rest:
            c = bf.insert_mcell(c)
            h = struct.pack('<2I', num, seg) if v4 else b''
            d = h + rest[:step].ljust(step, b'\0')
            assert c.add(R_PL_DATA, d) is not None
            rest = rest[step:]
            seg += 1
        n.ctime = self.dom.tick()
        self.put_stat(n)

    # -- quota --------------------------------------------------------

    def put_quota(self):
        """What each user and group has: struct dqblk of version 3, dQBlk64
        of version 4.  An entry is at its id.  Limits and times are 0."""
        files = [self.lookup(q) for q in ('quota.user', 'quota.group')]
        large = self.dom.version >= 4
        size = 48 if large else 32
        for q, of in zip(files, ('uid', 'gid')):
            use = {}
            for n in self.nodes():
                if n not in files:
                    u = use.setdefault(getattr(n, of), [0, 0])
                    u[0] += len(n.bf.map) * PGBLKS + n.frag[1] * 2
                    u[1] += 1
            pages = {}
            for i, (blks, cnt) in use.items():
                e = struct.pack('<3Q6I', 0, 0, blks, 0, 0, cnt, 0, 0, 0) \
                    if large else struct.pack('<8I', 0, 0, blks, 0, 0, cnt,
                                              0, 0)
                for k in range(0, size, 4):	# an entry can cross pages
                    p, o = divmod(i * size + k, PG)
                    pages.setdefault(p, bytearray(PG))[o:o + 4] = e[k:k + 4]
            for p in sorted({*pages, *q.bf.map}):
                if p not in q.bf.map:
                    q.bf.fill_hole(p, 1)
                q.bf.write(p, bytes(pages.get(p, bytes(PG))))
            q.size = q.bf.npages * PG
            self.put_stat(q)

    # -- clones -------------------------------------------------------

    def make_clone(self, name):
        """bs_bfs_clone()"""
        assert not self.clone
        self.put_quota()
        for n in self.nodes():
            if self.dom.version >= 4 and stat.S_ISDIR(n.mode):
                self.sync_index(n)
        c = FileSet(self.dom, name, self.vol, self)
        c.dirbf.add_stg(0, self.dirbf.npages)
        for p in range(self.dirbf.npages):
            c.dirbf.write(p, self.dirbf.read(p))
        self.clone_cnt += 1
        self.num_clones += 1
        self.next_clone = c.tag
        self.clone = c
        c.clone_id = self.clone_cnt
        c.shared = set(self.files)
        c.frag_tag = self.frag_tag
        c.context = list(self.context)
        c.frag_grps = [list(g) for g in self.frag_grps]
        c.root = self.copy_tree(self.root, {})
        c.put_attr()
        self.put_attr()
        self.fresh = {}
        return c

    def copy_tree(self, n, seen):
        if n.tag in seen:
            return seen[n.tag]
        k = seen[n.tag] = n.copy()
        for name, child in n.kids.items():
            k.kids[name] = self.copy_tree(child, seen)
        return k

    # -- listing and the end --------------------------------------------

    def nodes(self):
        seen, todo = {}, [self.root]
        while todo:
            n = todo.pop()
            if n.tag not in seen:
                seen[n.tag] = n
                todo += n.kids.values()
        return seen.values()

    def sync_index(self, n):
        if n.size > PG and not n.index:
            self.make_index(n)

    def sync(self):
        if not self.orig:
            for n in list(self.nodes()):
                if stat.S_ISDIR(n.mode) and self.dom.version >= 4:
                    self.sync_index(n)
            self.put_quota()
        for bf in list(self.files.values()):
            bf.sync()
        self.dirbf.sync()

    def listing(self):
        """path|type|mode|uid|gid|size|nlink|mtime|rdev or target|md5"""
        kinds = {stat.S_IFDIR: 'd', stat.S_IFREG: 'f', stat.S_IFLNK: 'l',
                 stat.S_IFBLK: 'b', stat.S_IFCHR: 'c', stat.S_IFIFO: 'p',
                 stat.S_IFSOCK: 's'}
        out, attrs = [], []

        def walk(path, n):
            t = kinds[stat.S_IFMT(n.mode)]
            extra = md5 = ''
            if t in 'bc':
                extra = '%d:%d' % (n.rdev >> 20, n.rdev & 0xfffff)
            elif t == 'l':
                extra = n.target
            elif t == 'f':
                bf = n.bf if not self.orig else \
                    self.files.get(n.tag, n.bf)
                m = n.copy()
                m.bf = bf
                md5 = self.content_md5(m)
            out.append('%s|%s|%04o|%d|%d|%d|%d|%d.%09d|%s|%s' % (
                path, t, stat.S_IMODE(n.mode), n.uid, n.gid, n.size,
                n.nlink, *n.mtime, extra, md5))
            for k, v in n.xattr.items():
                attrs.append('%s: %s=0x%s' % (path, k, v.hex()))
            for name, c in n.kids.items():
                walk(path.rstrip('/') + '/' + name, c)
        walk('/', self.root)
        return sorted(out), sorted(attrs)


def idx_hash(name):
    """idx_hash_filename_int(); char is signed on Alpha"""
    h = 0
    for c in name:
        c = c - 256 if c > 127 else c
        h = ((h << 4) + c) & 0xffffffffffffffff
        g = h & 0xf000000000000000
        if g:
            h ^= g >> 56
        h &= ~g & 0xffffffffffffffff
    return h << 8 & 0xffffffffffffffff
