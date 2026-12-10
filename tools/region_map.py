#!/usr/bin/env python3
"""Map one release's addresses onto another release of the same game (USA -> Europe / Japan).

Red Three hooks the game by address: config/<ID>/symbols.txt and hooks.txt, src/runtime/game.h and
the hard-coded guest addresses in src/runtime (hle_game_glre64.cpp above all). Another release
is the same code linked at other addresses. This tool finds, for every function of the release
we know (USA, GLRE64), the same function in the other release's main.dol, and from the matched
code the data addresses and small-data (r13 / r2) offsets that moved.

How it matches
  1. Both executables are loaded: the DOL's sections and any DOL image stored zlib-compressed
     inside a data section (Rebel Strike's main code, config/<ID>/layout.txt "embedded_zlib").
  2. Every instruction is reduced to a token that does not depend on where things were linked:
     the displacement of b / bl / bc is dropped, as are the immediates of lis and of the addi / ori /
     load / store that completes it, and the r13 / r2 small-data offsets.
  3. Anchors: USA functions whose token sequence is unique in the USA code and occurs exactly
     once in the other release ("exact-unique").
  4. Neighbors: a function next to a matched one is tried at the same distance from it
     ("exact-neighbor"); this places the short and repeated functions (blr, li r3,0; blr).
  5. Call graph: matched function pairs are walked in step; where the USA one calls (or takes
     the address of) function F, the other one's operand at the same place is F's counterpart
     ("exact-callgraph", or "changed-callgraph" when the code there differs).
     Steps 4 and 5 repeat until nothing new is found.
  6. Gaps: what is left between two matched functions is aligned by a diff of the two token
     streams ("gap-diff"); these are the functions that changed.
  7. Data: in step-walked exact pairs, each lis-pair address and each r13 / r2 offset in the USA
     code names its counterpart in the other release. Addresses no code names directly are
     interpolated only when the nearest named addresses on both sides moved by the same amount.

Outputs (in --out)
  address_map.txt         USA function start -> the other release's, with confidence and method
  data_map.txt            data addresses and small-data offsets, with their votes
  runtime_addresses.txt   every guest address written in src/runtime (code and comments) with
                          its mapped value or "unmapped" ("n/a": a constant that only looks
                          like an address)
  config/<ID>/            symbols.txt, hooks.txt and layout.txt translated for the other release
  summary.txt             counts, section tables, the shifts found

Usage
  python tools/region_map.py <USA main.dol or disc> <other main.dol or disc> --id GLRP64 \\
      --functions <build>/gen/functions.txt --config config/GLRE64 --src src/runtime --out <dir>

Disc images (.iso / .gcm; .rvz / .wia through tools/rvz.py) are read for their main.dol. Nothing
this tool writes contains game code: only addresses. Tests: tools/region_map_test.py.
"""
import argparse
import bisect
import collections
import difflib
import os
import re
import struct
import sys
import zlib

KGRAM = 6          # words in the index key; shorter functions are placed by their neighbors
LIS_WINDOW = 12    # instructions a lis stays paired with later uses of its register
GAP_LIMIT = 8000   # words: larger unmatched gaps are not diffed
NOP_STORES = {151, 183, 407, 215, 247, 439, 663, 695, 727, 759, 662, 918, 150, 1014, 54, 86, 278, 246, 467, 0, 32}
RA_DEST = {28, 444, 316, 476, 124, 60, 412, 284, 24, 536, 792, 824, 26, 954, 922}


# --- executables ------------------------------------------------------------------------
class Section:
    def __init__(self, addr, data, text, where):
        self.addr, self.data, self.text, self.where = addr, data, text, where

    @property
    def end(self):
        return self.addr + len(self.data)


def parse_dol(blob, where):
    """-> (sections, (bss address, bss size), entry) of a DOL-format image."""
    if len(blob) < 0x100:
        raise ValueError("%s: too short for a DOL" % where)
    offs = struct.unpack(">18I", blob[0:72])
    addrs = struct.unpack(">18I", blob[72:144])
    sizes = struct.unpack(">18I", blob[144:216])
    bss, bss_size, entry = struct.unpack(">3I", blob[216:228])
    secs = []
    for i in range(18):
        if not sizes[i]:
            continue
        if offs[i] + sizes[i] > len(blob) or offs[i] < 0x100:
            raise ValueError("%s: section %d lies outside the file" % (where, i))
        secs.append(Section(addrs[i], blob[offs[i]:offs[i] + sizes[i]], i < 7, where))
    if not secs:
        raise ValueError("%s: no sections" % where)
    return secs, (bss, bss_size), entry


def find_embedded(sections):
    """DOL images stored zlib-compressed in data sections: [(address, image bytes)].
    Layout: compressed size, unpacked size (big-endian u32), then the zlib stream."""
    found = []
    for s in sections:
        if s.text:
            continue
        d = s.data
        for o in range(0, len(d) - 16, 4):
            if d[o + 8] != 0x78 or ((d[o + 8] << 8) | d[o + 9]) % 31:
                continue
            csize, usize = struct.unpack_from(">II", d, o)
            if csize < 0x100 or usize < 0x100 or o + 8 + csize > len(d) or usize < csize // 2 or usize > (64 << 20):
                continue
            try:
                img = zlib.decompress(d[o + 8:o + 8 + csize])
            except zlib.error:
                continue
            if len(img) != usize:
                continue
            try:
                parse_dol(img, "embedded")
            except ValueError:
                continue
            found.append((s.addr + o, img))
    return found


def read_dol(path):
    """main.dol's bytes from a .dol file or a disc image."""
    low = path.lower()
    if low.endswith((".rvz", ".wia")):
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import rvz
        disc = rvz.Disc(path)
        read = disc.read
    else:
        f = open(path, "rb")
        head = f.read(0x440)
        if len(head) < 0x440 or head[0x1C:0x20] != b"\xC2\x33\x9F\x3D":
            f.seek(0)
            return f.read()

        def read(off, size):
            f.seek(off)
            return f.read(size)
    hdr = read(0, 0x440)
    dol_off = struct.unpack(">I", hdr[0x420:0x424])[0]
    dh = read(dol_off, 0x100)
    offs = struct.unpack(">18I", dh[0:72])
    sizes = struct.unpack(">18I", dh[144:216])
    return read(dol_off, max(o + s for o, s in zip(offs, sizes)))


class Text:
    """One text section, scanned: tokens and what each instruction refers to."""

    def __init__(self, sec):
        self.sec = sec
        self.base = sec.addr
        n = len(sec.data) // 4
        self.n = n
        self.words = struct.unpack(">%dI" % n, sec.data[:4 * n])
        self.branch = {}   # word index -> target address (b / bl / bc)
        self.abs = {}      # word index -> (index of its lis, address)
        self.sda = {}      # word index -> (register, signed offset)
        toks = list(self.words)
        lis = {}
        words, branch, absr, sda, base = self.words, self.branch, self.abs, self.sda, self.base
        for i, w in enumerate(words):
            op = w >> 26
            if op == 18:
                li = w & 0x03FFFFFC
                if li & 0x02000000:
                    li -= 0x04000000
                branch[i] = (li if w & 2 else base + 4 * i + li) & 0xFFFFFFFF
                toks[i] = w & 0xFC000003
                if w & 1:
                    lis.clear()
            elif op == 16:
                bd = w & 0xFFFC
                if bd & 0x8000:
                    bd -= 0x10000
                branch[i] = (bd if w & 2 else base + 4 * i + bd) & 0xFFFFFFFF
                toks[i] = w & 0xFFFF0003
            elif op == 15:
                rd = (w >> 21) & 31
                toks[i] = w & 0xFFFF0000
                if (w >> 16) & 31 == 0:
                    lis[rd] = (i, (w & 0xFFFF) << 16)
                else:
                    lis.pop(rd, None)
            elif op in (12, 13, 14, 24) or 32 <= op <= 55:
                if op == 24:
                    br, dst = (w >> 21) & 31, (w >> 16) & 31
                else:
                    br, dst = (w >> 16) & 31, (w >> 21) & 31
                imm = w & 0xFFFF
                simm = imm - 0x10000 if imm & 0x8000 else imm
                if op != 24 and br in (13, 2):
                    toks[i] = w & 0xFFFF0000
                    sda[i] = (br, simm)
                elif (br or op == 24) and br in lis and i - lis[br][0] <= LIS_WINDOW:
                    toks[i] = w & 0xFFFF0000
                    hi = lis[br][1]
                    absr[i] = (lis[br][0], (hi | imm) if op == 24 else (hi + simm) & 0xFFFFFFFF)
                if lis:
                    if op in (12, 13, 14, 24) or op <= 35 or 40 <= op <= 43:
                        lis.pop(dst, None)
                    elif op == 46:
                        lis.clear()
            elif lis:
                if op == 19:
                    if w == 0x4E800020:
                        lis.clear()
                elif op == 31:
                    xo = (w >> 1) & 0x3FF
                    if xo in RA_DEST:
                        lis.pop((w >> 16) & 31, None)
                    elif xo not in NOP_STORES:
                        lis.pop((w >> 21) & 31, None)
                elif op in (20, 21, 23, 25, 26, 27, 28, 29):
                    lis.pop((w >> 16) & 31, None)
                elif op in (7, 8):
                    lis.pop((w >> 21) & 31, None)
        self.toks = toks
        self.blob = struct.pack(">%dI" % n, *toks)
        self._index = None

    def index(self):
        """KGRAM-word token keys -> word index, or a list of them."""
        if self._index is None:
            d, blob, k = {}, self.blob, 4 * KGRAM
            for i in range(self.n - KGRAM + 1):
                key = blob[4 * i:4 * i + k]
                v = d.get(key)
                if v is None:
                    d[key] = i
                elif type(v) is list:
                    v.append(i)
                else:
                    d[key] = [v, i]
            self._index = d
        return self._index


class Image:
    def __init__(self, sections, bss_list, name=""):
        self.name = name
        self.sections = sorted(sections, key=lambda s: s.addr)
        self.bss = bss_list
        self.texts = [Text(s) for s in self.sections if s.text]
        self._tbase = [t.base for t in self.texts]
        self.embedded = []
        # data regions: data sections, and the parts of each bss range no section covers
        regs = [(s.addr, s.end, "data") for s in self.sections if not s.text]
        for b, size in bss_list:
            cur = b
            for s in self.sections:
                if s.end <= cur or s.addr >= b + size:
                    continue
                if s.addr > cur:
                    regs.append((cur, s.addr, "bss"))
                cur = max(cur, s.end)
            if cur < b + size:
                regs.append((cur, b + size, "bss"))
        self.regions = sorted(regs)
        self.r13, self.r2 = self._small_data_bases()

    @staticmethod
    def load(path, embedded_addrs=None):
        blob = read_dol(path)
        secs, bss, _ = parse_dol(blob, "main.dol")
        bss_list = [bss]
        emb = []
        if embedded_addrs:
            for a in embedded_addrs:
                for s in secs:
                    if not s.text and s.addr <= a < s.end:
                        o = a - s.addr
                        csize = struct.unpack_from(">I", s.data, o)[0]
                        emb.append((a, zlib.decompress(s.data[o + 8:o + 8 + csize])))
        else:
            emb = find_embedded(secs)
        for a, img in emb:
            esecs, ebss, _ = parse_dol(img, "embedded@%08X" % a)
            secs += esecs
            bss_list.append(ebss)
        im = Image(secs, bss_list, os.path.basename(path))
        im.embedded = [a for a, _ in emb]
        return im

    def _small_data_bases(self):
        out = []
        for hi_op, lo_op in ((0x3DA00000, 0x61AD0000), (0x3C400000, 0x60420000)):
            c = collections.Counter()
            for t in self.texts:
                w = t.words
                for i in range(t.n - 1):
                    if w[i] & 0xFFFF0000 == hi_op and w[i + 1] & 0xFFFF0000 == lo_op:
                        c[((w[i] & 0xFFFF) << 16) | (w[i + 1] & 0xFFFF)] += 1
            out.append(c.most_common(1)[0][0] if c else None)
        return out

    def text_at(self, addr):
        i = bisect.bisect_right(self._tbase, addr) - 1
        if i >= 0:
            t = self.texts[i]
            if addr < t.base + 4 * t.n:
                return i, (addr - t.base) >> 2
        return None

    def region_of(self, addr):
        for lo, hi, kind in self.regions:
            if lo <= addr < hi:
                return lo, hi, kind
        return None


# --- functions --------------------------------------------------------------------------
class Func:
    __slots__ = ("addr", "n", "name", "ti", "idx")

    def __init__(self, addr, n, name, ti, idx):
        self.addr, self.n, self.name, self.ti, self.idx = addr, n, name, ti, idx


def read_functions(path, image):
    """functions.txt from r2recomp ("<address> <instructions> [name]") -> [Func] inside the image."""
    out = []
    for line in open(path, encoding="utf-8", errors="replace"):
        p = line.split()
        if len(p) < 2 or line.startswith("#"):
            continue
        try:
            addr, n = int(p[0], 16), int(p[1])
        except ValueError:
            continue
        loc = image.text_at(addr)
        if loc and n > 0 and loc[1] + n <= image.texts[loc[0]].n:
            out.append(Func(addr, n, p[2] if len(p) > 2 else "", loc[0], loc[1]))
    out.sort(key=lambda f: f.addr)
    # (overlapping entries: keep each start, clip it at the next one)
    for a, b in zip(out, out[1:]):
        if a.ti == b.ti and a.idx + a.n > b.idx:
            a.n = b.idx - a.idx
    return [f for f in out if f.n > 0]


def guess_functions(image):
    """Function starts without functions.txt: call targets, section starts, code after a return."""
    out = []
    for ti, t in enumerate(image.texts):
        starts = {0}
        w = t.words
        for txt in image.texts:
            for i, tgt in txt.branch.items():
                if txt.words[i] >> 26 == 18 and txt.words[i] & 1:
                    loc = image.text_at(tgt)
                    if loc and loc[0] == ti:
                        starts.add(loc[1])
        for i in range(1, t.n):
            if w[i] and (w[i - 1] == 0x4E800020 or w[i - 1] == 0) and w[i] >> 16 == 0x9421:
                starts.add(i)
        order = sorted(starts)
        for s, e in zip(order, order[1:] + [t.n]):
            while e > s and w[e - 1] == 0:
                e -= 1
            if e > s:
                out.append(Func(t.base + 4 * s, e - s, "", ti, s))
    return out


# --- matching ---------------------------------------------------------------------------
class Mapping:
    """The result: functions (USA start -> other start), data addresses, small-data offsets."""

    def __init__(self, usa, other, funcs):
        self.usa, self.other, self.funcs = usa, other, funcs
        self.match = {}      # function number -> (other address, method, similarity)
        self.conflicts = {}  # function number -> callers that point elsewhere
        self.data = {}       # USA address -> Counter of other addresses
        self.sdamap = {}     # (register, USA offset) -> Counter of other offsets
        self._starts = [f.addr for f in funcs]
        self._anchors = None
        self._align = {}

    # -- helpers
    def _same(self, f, tloc):
        if tloc is None:
            return False
        ti, idx = tloc
        t = self.other.texts[ti]
        if idx < 0 or idx + f.n > t.n:
            return False
        u = self.usa.texts[f.ti]
        return u.blob[4 * f.idx:4 * (f.idx + f.n)] == t.blob[4 * idx:4 * (idx + f.n)]

    def _similarity(self, f, taddr):
        loc = self.other.text_at(taddr)
        if not loc:
            return 0.0
        u = self.usa.texts[f.ti].toks[f.idx:f.idx + min(f.n, 3000)]
        t = self.other.texts[loc[0]].toks[loc[1]:loc[1] + len(u) + 32]
        sm = difflib.SequenceMatcher(None, u, t, autojunk=False)
        return sum(b.size for b in sm.get_matching_blocks()) / max(1, len(u))

    def exact(self, fi):
        m = self.match.get(fi)
        return bool(m) and m[1].startswith("exact")

    # -- the passes
    def run(self, log=lambda s: None):
        usa, other, funcs = self.usa, self.other, self.funcs
        # 3. anchors
        groups = collections.defaultdict(list)
        for fi, f in enumerate(funcs):
            if f.n >= KGRAM:
                groups[(usa.texts[f.ti].blob[4 * f.idx:4 * (f.idx + f.n)])].append(fi)
        for pat, fis in groups.items():
            if len(fis) != 1:
                continue
            f = funcs[fis[0]]
            hits = []
            for ti, t in enumerate(other.texts):
                c = t.index().get(pat[:4 * KGRAM])
                if c is None:
                    continue
                for idx in (c if type(c) is list else (c,)):
                    if t.blob[4 * idx:4 * idx + len(pat)] == pat:
                        hits.append(t.base + 4 * idx)
                        if len(hits) > 1:
                            break
            if len(hits) == 1:
                self.match[fis[0]] = (hits[0], "exact-unique", 1.0)
        log("anchors: %d of %d functions" % (len(self.match), len(funcs)))
        # 4 + 5. neighbors and the call graph, until nothing changes
        harvested = set()
        votes = collections.defaultdict(collections.Counter)
        fnum = {f.addr: i for i, f in enumerate(funcs)}
        while True:
            before = len(self.match)
            self._neighbors()
            for fi in list(self.match):
                if fi in harvested or not self.exact(fi):
                    continue
                harvested.add(fi)
                f = funcs[fi]
                ut = usa.texts[f.ti]
                tti, tidx = other.text_at(self.match[fi][0])
                tt = other.texts[tti]
                d = tidx - f.idx
                for i in range(f.idx, f.idx + f.n):
                    b = ut.branch.get(i)
                    if b is not None:
                        if b in fnum and not (f.addr < b < f.addr + 4 * f.n) and (i + d) in tt.branch:
                            votes[fnum[b]][tt.branch[i + d]] += 1
                        continue
                    a = ut.abs.get(i)
                    if a is not None:
                        o = tt.abs.get(i + d)
                        if o is not None:
                            self.data.setdefault(a[1], collections.Counter())[o[1]] += 1
                            if a[1] in fnum:
                                votes[fnum[a[1]]][o[1]] += 1
                        continue
                    s = ut.sda.get(i)
                    if s is not None:
                        o = tt.sda.get(i + d)
                        if o is not None and o[0] == s[0]:
                            self.sdamap.setdefault(s, collections.Counter())[o[1]] += 1
            for fi, c in votes.items():
                if fi in self.match:
                    continue
                (best, n), total = c.most_common(1)[0], sum(c.values())
                if n * 3 < total * 2 or not other.text_at(best):
                    continue
                f = funcs[fi]
                if self._same(f, other.text_at(best)):
                    self.match[fi] = (best, "exact-callgraph", 1.0)
                else:
                    self.match[fi] = (best, "changed-callgraph", self._similarity(f, best))
            if len(self.match) == before:
                break
        log("neighbors + call graph: %d" % len(self.match))
        # 6. gaps
        # 6. gaps: the changed functions first, so that their unchanged neighbors are placed from
        # them (step 4) before the diff's own word is taken for those
        self._gaps(False)
        self._neighbors()
        self._gaps(True)
        self._neighbors()
        log("after gaps: %d" % len(self.match))
        for fi, c in votes.items():
            m = self.match.get(fi)
            if m:
                bad = sum(n for a, n in c.items() if a != m[0])
                if bad and bad >= c.get(m[0], 0):
                    self.conflicts[fi] = bad
        return self

    def _neighbors(self):
        funcs, other, match = self.funcs, self.other, self.match
        changed = True
        while changed:
            changed = False
            for step in (1, -1):
                order = range(len(funcs)) if step == 1 else range(len(funcs) - 1, -1, -1)
                for fi in order:
                    if fi in match:
                        continue
                    nb = fi - step
                    if nb < 0 or nb >= len(funcs) or nb not in match or funcs[nb].ti != funcs[fi].ti:
                        continue
                    if step == 1 and not self.exact(nb):
                        continue
                    cand = (match[nb][0] + funcs[fi].addr - funcs[nb].addr) & 0xFFFFFFFF
                    if self._same(funcs[fi], other.text_at(cand)):
                        match[fi] = (cand, "exact-neighbor", 1.0)
                        changed = True

    def _gaps(self, keep_exact):
        funcs, usa, other, match = self.funcs, self.usa, self.other, self.match
        fi = 0
        while fi < len(funcs):
            if fi in match:
                fi += 1
                continue
            lo = fi
            while fi < len(funcs) and fi not in match and funcs[fi].ti == funcs[lo].ti:
                fi += 1
            hi = fi  # the unmatched run [lo, hi)
            ti = funcs[lo].ti
            ut = usa.texts[ti]
            left = lo - 1 if lo > 0 and funcs[lo - 1].ti == ti else None
            right = hi if hi < len(funcs) and funcs[hi].ti == ti and hi in match else None
            if left is not None:
                lf = funcs[left]
                tloc = other.text_at(match[left][0])
                if self.exact(left):
                    us, ts_ti, ts = lf.idx + lf.n, tloc[0], tloc[1] + lf.n
                else:
                    us, ts_ti, ts = lf.idx, tloc[0], tloc[1]
            elif ti < len(other.texts):
                us, ts_ti, ts = 0, ti, 0
            else:
                continue
            tt = other.texts[ts_ti]
            if right is not None:
                rloc = other.text_at(match[right][0])
                if rloc[0] != ts_ti:
                    continue
                ue, te = funcs[right].idx, rloc[1]
            else:
                ue, te = ut.n, tt.n
            if te <= ts or ue - us > GAP_LIMIT or te - ts > GAP_LIMIT:
                continue
            a, b = ut.toks[us:ue], tt.toks[ts:te]
            blocks = difflib.SequenceMatcher(None, a, b, autojunk=False).get_matching_blocks()
            for g in range(lo, hi):
                f = funcs[g]
                o = f.idx - us
                # the start each matching block gives this function, weighted by the words it covers
                cands, same = collections.Counter(), 0
                for blk in blocks:
                    n = min(blk.a + blk.size, o + f.n) - max(blk.a, o)
                    if n > 0:
                        cands[blk.b - blk.a + o] += n + (f.n if blk.a <= o else 0)
                        same += n
                if not cands:
                    continue
                hit = cands.most_common(1)[0][0]
                if hit < 0 or ts + hit >= tt.n:
                    continue
                taddr = tt.base + 4 * (ts + hit)
                if self._same(f, (ts_ti, ts + hit)):
                    if keep_exact:
                        match[g] = (taddr, "exact-gap", 1.0)
                else:
                    match[g] = (taddr, "gap-diff", same / f.n)

    # -- results
    def confidence(self, fi):
        m = self.match.get(fi)
        if not m:
            return "none"
        if fi in self.conflicts:
            return "low"
        if m[1] in ("exact-unique", "exact-neighbor", "exact-callgraph"):
            return "high"
        if m[1] == "exact-gap":
            return "medium"
        if m[1] == "changed-callgraph":
            return "medium" if m[2] >= 0.6 else "low"
        return "medium" if m[2] >= 0.9 else "low"

    def _best(self, counter):
        (a, n), total = counter.most_common(1)[0], sum(counter.values())
        return a, n, total

    def _data_anchors(self):
        if self._anchors is None:
            pts = {}
            for a, c in self.data.items():
                b, n, total = self._best(c)
                if n == total and self.usa.region_of(a) and self.other.region_of(b):
                    pts[a] = b
            for (reg, off), c in self.sdamap.items():
                b, n, total = self._best(c)
                ub, ob = (self.usa.r13, self.other.r13) if reg == 13 else (self.usa.r2, self.other.r2)
                if n == total and ub is not None and ob is not None:
                    pts.setdefault((ub + off) & 0xFFFFFFFF, (ob + b) & 0xFFFFFFFF)
            self._anchors = sorted(pts.items())
        return self._anchors

    def map_sda(self, reg, off):
        """-> (other offset or None, confidence, note) for a small-data offset."""
        c = self.sdamap.get((reg, off))
        if not c:
            return None, "none", "no matched code uses r%d%+d" % (reg, off)
        b, n, total = self._best(c)
        if n == total:
            return b, "high" if n >= 2 else "medium", "small-data ref, %d use%s" % (n, "" if n == 1 else "s")
        return b, "low", "small-data ref, %d of %d uses agree" % (n, total)

    def map_addr(self, addr):
        """-> (other address or None, confidence, note) for any guest address."""
        usa = self.usa
        if 0x80000000 <= addr < 0x80003100:
            return addr, "high", "low memory (the same on every disc)"
        loc = usa.text_at(addr)
        if loc:
            i = bisect.bisect_right(self._starts, addr) - 1
            if i >= 0 and addr < self.funcs[i].addr + 4 * self.funcs[i].n:
                f, m = self.funcs[i], self.match.get(i)
                if not m:
                    return None, "none", "in function %08X, which is unmapped" % f.addr
                if addr == f.addr:
                    return m[0], self.confidence(i), "function start, " + m[1]
                if m[1].startswith("exact"):
                    return m[0] + addr - f.addr, self.confidence(i), "in function %08X (+0x%X), %s" % (f.addr, addr - f.addr, m[1])
                t = self._aligned(i, (addr - f.addr) >> 2)
                if t is None:
                    return None, "none", "in function %08X, which changed there (it starts at %08X)" % (f.addr, m[0])
                return t, "low", "in changed function %08X (+0x%X), aligned by diff" % (f.addr, addr - f.addr)
            # text outside any function: between two functions that moved alike
            lo, hi = self.match.get(i) if i >= 0 else None, self.match.get(i + 1) if i + 1 < len(self.funcs) else None
            if lo and hi and lo[0] - self.funcs[i].addr == hi[0] - self.funcs[i + 1].addr:
                return addr + lo[0] - self.funcs[i].addr, "medium", "text between functions that moved alike"
            return None, "none", "text outside the known functions"
        for reg_no, ub, ob in ((13, usa.r13, self.other.r13), (2, usa.r2, self.other.r2)):
            if addr == ub and ob is not None:
                return ob, "high", "the r%d small-data base, read from the code" % reg_no
        c = self.data.get(addr)
        if c:
            b, n, total = self._best(c)
            if n == total:
                return b, "high" if n >= 2 else "medium", "data ref, %d use%s" % (n, "" if n == 1 else "s")
            return b, "low", "data ref, %d of %d uses agree" % (n, total)
        if usa.r13 is not None and self.other.r13 is not None and -0x8000 <= addr - usa.r13 < 0x8000:
            off, conf, note = self.map_sda(13, addr - usa.r13)
            if off is not None:
                return (self.other.r13 + off) & 0xFFFFFFFF, conf, note
        reg = usa.region_of(addr)
        if not reg:
            # the end of a section (a range's upper bound): the same section's end over there
            if len(usa.sections) == len(self.other.sections):
                for s, o in zip(usa.sections, self.other.sections):
                    if addr == s.end and s.text == o.text:
                        return o.end, "medium", "the end of the section at %08X (sections paired in order)" % s.addr
            return None, "n/a", NOT_OURS
        an = self._data_anchors()
        k = bisect.bisect_left(an, (addr, 0))
        below = an[k - 1] if k > 0 and an[k - 1][0] >= reg[0] else None
        above = an[k] if k < len(an) and an[k][0] < reg[1] else None
        if below and above:
            d1, d2 = below[1] - below[0], above[1] - above[0]
            if d1 == d2:
                near = max(addr - below[0], above[0] - addr) <= 0x100
                return (addr + d1) & 0xFFFFFFFF, "medium" if near else "low", \
                    "interpolated: refs at %08X and %08X both moved by %+d" % (below[0], above[0], d1)
            return None, "none", "between refs that moved differently (%08X by %+d, %08X by %+d)" % (below[0], d1, above[0], d2)
        one = below or above
        if one:
            return None, "none", "only one ref nearby in its %s region (%08X moved by %+d)" % (reg[2], one[0], one[1] - one[0])
        return None, "none", "no matched code refers to its %s region" % reg[2]

    def _aligned(self, fi, word):
        if fi not in self._align:
            f, m = self.funcs[fi], self.match[fi]
            loc = self.other.text_at(m[0])
            u = self.usa.texts[f.ti].toks[f.idx:f.idx + f.n]
            t = self.other.texts[loc[0]].toks[loc[1]:loc[1] + f.n + 64]
            self._align[fi] = (m[0], difflib.SequenceMatcher(None, u, t, autojunk=False).get_matching_blocks()) \
                if f.n <= GAP_LIMIT else (m[0], [])
        base, blocks = self._align[fi]
        for b in blocks:
            if b.a <= word < b.a + b.size:
                return base + 4 * (b.b + word - b.a)
        return None


def map_images(usa, other, funcs, log=lambda s: None):
    return Mapping(usa, other, funcs).run(log)


# --- outputs ----------------------------------------------------------------------------
NOT_OURS = "not in the executable (a constant, or memory the game allocates)"
ADDR_RE = re.compile(r"\b0x((?:7[EF]|8[0-9A-Fa-f])[0-9A-Fa-f]{6})[uU]?\b")
R13_RE = re.compile(r"\b(r13|r2)\s*([-+])\s*(0x[0-9A-Fa-f]+|\d+)\b")
SRC_EXT = (".cpp", ".h", ".hpp", ".inc")


def write_address_map(m, path):
    with open(path, "w", encoding="utf-8") as o:
        o.write("# %s -> %s: function starts\n# <usa> <other> <instructions> <confidence> <method> <similarity> [name]\n" % (m.usa.name, m.other.name))
        for fi, f in enumerate(m.funcs):
            mm = m.match.get(fi)
            if mm:
                o.write("%08X %08X %6d %-6s %-17s %.3f %s\n" % (f.addr, mm[0], f.n, m.confidence(fi), mm[1], mm[2], f.name))
            else:
                o.write("%08X unmapped %6d none   -                 0.000 %s\n" % (f.addr, f.n, f.name))


def write_data_map(m, path):
    with open(path, "w", encoding="utf-8") as o:
        o.write("# data addresses named by matched code\n# <usa> <other> <uses agreeing>/<uses>\n")
        for a in sorted(m.data):
            if m.usa.text_at(a):
                continue
            b, n, total = m._best(m.data[a])
            o.write("%08X %08X %d/%d\n" % (a, b, n, total))
        o.write("# small-data bases: r13 %s -> %s, r2 %s -> %s\n" % tuple(
            "?" if v is None else "%08X" % v for v in (m.usa.r13, m.other.r13, m.usa.r2, m.other.r2)))
        o.write("# small-data offsets: <register> <usa offset> <other offset> <uses agreeing>/<uses>\n")
        for (reg, off) in sorted(m.sdamap):
            b, n, total = m._best(m.sdamap[(reg, off)])
            o.write("r%d %+d %+d %d/%d\n" % (reg, off, b, n, total))


def scan_sources(m, src_dirs, root):
    """Every guest address (and r13 / r2 offset) written in the runtime's sources."""
    rows = []
    files = []
    for d in src_dirs:
        if os.path.isfile(d):
            files.append(d)
        for base, _, names in os.walk(d):
            files += [os.path.join(base, n) for n in names if n.endswith(SRC_EXT)]
    for path in sorted(files):
        rel = os.path.relpath(path, root) if root else path
        for ln, line in enumerate(open(path, encoding="utf-8", errors="replace"), 1):
            cpos = line.find("//")
            for mt in ADDR_RE.finditer(line):
                a = int(mt.group(1), 16)
                where = "comment" if 0 <= cpos < mt.start() else "code"
                t, conf, note = m.map_addr(a)
                rows.append((rel, ln, where, "%08X" % a, ("n/a" if conf == "n/a" else "unmapped") if t is None else "%08X" % t, conf, note))
            for mt in R13_RE.finditer(line):
                reg = 13 if mt.group(1) == "r13" else 2
                off = int(mt.group(3), 0) * (-1 if mt.group(2) == "-" else 1)
                where = "comment" if 0 <= cpos < mt.start() else "code"
                t, conf, note = m.map_sda(reg, off)
                rows.append((rel, ln, where, "r%d%+d" % (reg, off), "unmapped" if t is None else "r%d%+d" % (reg, t), conf, note))
    return rows


def write_runtime_report(rows, path):
    with open(path, "w", encoding="utf-8") as o:
        o.write("# guest addresses written in the runtime's sources, and where they are in the other release\n")
        o.write("# <file>:<line> <code|comment> <usa> <other|unmapped> <confidence> <how>\n")
        for r in rows:
            o.write("%s:%d\t%s\t%s\t%s\t%s\t%s\n" % r)


def translate_config(m, cfg, out, game_id):
    """config/<USA>/symbols.txt, hooks.txt, layout.txt -> out (config/<ID>/). -> unmapped count."""
    os.makedirs(out, exist_ok=True)
    missing = 0
    note = "# Translated from %s by tools/region_map.py for %s. Comments quote the USA addresses.\n" % (os.path.basename(cfg.rstrip("/\\")), game_id)
    sym = os.path.join(cfg, "symbols.txt")
    if os.path.exists(sym):
        with open(os.path.join(out, "symbols.txt"), "w", encoding="utf-8") as o:
            o.write(note)
            for line in open(sym, encoding="utf-8"):
                mt = re.match(r"^([0-9A-Fa-f]{8})(\s+\S+.*)$", line.rstrip("\n"))
                if not mt:
                    o.write(line)
                    continue
                t, conf, how = m.map_addr(int(mt.group(1), 16))
                if t is None:
                    missing += 1
                    o.write("# UNMAPPED (%s): %s" % (how, line))
                else:
                    o.write("%08x%s\n" % (t, mt.group(2)))
                    if conf != "high":
                        o.write("# ^ CHECK: %s confidence (%s); USA %s\n" % (conf, how, mt.group(1)))
    hooks = os.path.join(cfg, "hooks.txt")
    if os.path.exists(hooks):
        with open(os.path.join(out, "hooks.txt"), "w", encoding="utf-8") as o:
            o.write(note)
            for line in open(hooks, encoding="utf-8"):
                mt = re.match(r"^(\w+\s+)([0-9A-Fa-f]{8})\b(.*)$", line.rstrip("\n"))
                if not mt or line.startswith("#"):
                    o.write(line)
                    continue
                t, conf, how = m.map_addr(int(mt.group(2), 16))
                if t is None:
                    missing += 1
                    o.write("# UNMAPPED (%s): %s" % (how, line))
                else:
                    o.write("%s%08x%s\n" % (mt.group(1), t, mt.group(3)))
                    if conf != "high":
                        o.write("# ^ CHECK: %s confidence (%s); USA %s\n" % (conf, how, mt.group(2)))
    with open(os.path.join(out, "layout.txt"), "w", encoding="utf-8") as o:
        o.write("# Executable layout of %s, found by tools/region_map.py (see config/GLRE64/layout.txt).\n" % game_id)
        for a in m.other.embedded:
            o.write("embedded_zlib %08x\n" % a)
    return missing


def summary(m, rows, missing_cfg):
    out = []
    by = collections.Counter(mm[1] for mm in m.match.values())
    conf = collections.Counter(m.confidence(fi) for fi in range(len(m.funcs)))
    out.append("functions: %d, mapped %d, unmapped %d" % (len(m.funcs), len(m.match), len(m.funcs) - len(m.match)))
    out.append("  by method: " + ", ".join("%s %d" % kv for kv in sorted(by.items())))
    out.append("  by confidence: " + ", ".join("%s %d" % (k, conf[k]) for k in ("high", "medium", "low", "none") if conf[k]))
    if m.conflicts:
        out.append("  %d mapped functions have callers that point elsewhere (low confidence)" % len(m.conflicts))
    for im, label in ((m.usa, "usa"), (m.other, "other")):
        out.append("%s sections (%s):" % (label, im.name))
        for s in im.sections:
            out.append("  %08X-%08X %s %s" % (s.addr, s.end, "text" if s.text else "data", s.where))
        out.append("  bss " + ", ".join("%08X+%X" % b for b in im.bss) +
                   "; r13 %s, r2 %s; embedded images at %s" % ("?" if im.r13 is None else "%08X" % im.r13, "?" if im.r2 is None else "%08X" % im.r2,
                                                           ", ".join("%08X" % a for a in im.embedded) or "none"))
    # runs of functions that moved by the same amount
    out.append("shifts (runs of functions that moved alike):")
    run = None
    runs = []
    for fi, f in enumerate(m.funcs):
        mm = m.match.get(fi)
        if not mm:
            continue
        d = mm[0] - f.addr
        if run and run[0] == d:
            run[2], run[3] = f.addr, run[3] + 1
        else:
            run = [d, f.addr, f.addr, 1]
            runs.append(run)
    for d, a, b, n in runs[:200]:
        out.append("  %+9d (0x%X) from %08X to %08X: %d functions" % (d, d & 0xFFFFFFFF, a, b, n))
    if len(runs) > 200:
        out.append("  ... %d more runs (address_map.txt has every function)" % (len(runs) - 200))
    datas = [a for a in m.data if not m.usa.text_at(a)]
    out.append("data addresses named by matched code: %d; small-data offsets: %d" % (len(datas), len(m.sdamap)))
    if rows is not None:
        un = sum(1 for r in rows if r[4] == "unmapped")
        code_un = sum(1 for r in rows if r[4] == "unmapped" and r[2] == "code")
        na = sum(1 for r in rows if r[4] == "n/a")
        weak = sum(1 for r in rows if r[5] in ("medium", "low"))
        out.append("runtime source addresses: %d; unmapped %d (%d in code, the rest in comments); to check (medium / low) %d; "
                   "not addresses of the executable %d" % (len(rows) - na, un, code_un, weak, na))
    if missing_cfg is not None:
        out.append("config lines left unmapped: %d" % missing_cfg)
    return "\n".join(out) + "\n"


def main(argv=None):
    here = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.dirname(here)
    ap = argparse.ArgumentParser(description="Map the USA release's addresses onto another release's main.dol.")
    ap.add_argument("usa", help="the USA main.dol (or disc image)")
    ap.add_argument("other", help="the other release's main.dol (or disc image)")
    ap.add_argument("--id", default="OTHER", help="the other release's disc ID (names config/<ID>)")
    ap.add_argument("--functions", help="functions.txt r2recomp wrote for the USA build (<build>/gen/functions.txt)")
    ap.add_argument("--config", default=os.path.join(repo, "config", "GLRE64"), help="the USA config folder")
    ap.add_argument("--src", action="append", help="runtime sources to scan for guest addresses (default: src/runtime)")
    ap.add_argument("--out", default="region_map_out", help="output folder")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args(argv)
    log = (lambda s: None) if a.quiet else (lambda s: print(s, file=sys.stderr))

    emb = []
    lay = os.path.join(a.config, "layout.txt")
    if os.path.exists(lay):
        for line in open(lay, encoding="utf-8"):
            p = line.split()
            if len(p) == 2 and p[0] == "embedded_zlib":
                emb.append(int(p[1], 16))
    usa = Image.load(a.usa, emb or None)
    other = Image.load(a.other)
    if a.functions:
        funcs = read_functions(a.functions, usa)
    else:
        log("no --functions: guessing function starts (less exact)")
        funcs = guess_functions(usa)
    log("%d functions in %s" % (len(funcs), usa.name))
    m = map_images(usa, other, funcs, log)

    os.makedirs(a.out, exist_ok=True)
    write_address_map(m, os.path.join(a.out, "address_map.txt"))
    write_data_map(m, os.path.join(a.out, "data_map.txt"))
    src = a.src or [os.path.join(repo, "src", "runtime")]
    rows = scan_sources(m, src, repo)
    write_runtime_report(rows, os.path.join(a.out, "runtime_addresses.txt"))
    missing = translate_config(m, a.config, os.path.join(a.out, "config", a.id), a.id) if os.path.isdir(a.config) else None
    text = summary(m, rows, missing)
    with open(os.path.join(a.out, "summary.txt"), "w", encoding="utf-8") as o:
        o.write(text)
    if not a.quiet:
        print(text, end="")
    return 0


if __name__ == "__main__":
    sys.exit(main())
