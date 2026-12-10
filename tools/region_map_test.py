#!/usr/bin/env python3
"""Tests for tools/region_map.py.

  python tools/region_map_test.py                      a generated PowerPC executable (no game needed)
  python tools/region_map_test.py <USA main.dol> <functions.txt>
                                                       the same tests on the real USA executable too

Each executable is tested three ways:
  self    mapped onto itself: every function, data address and small-data offset maps to itself
  relink  mapped onto a copy "linked differently": filler functions inserted between functions,
          an instruction inserted into some functions, a constant changed in others, data
          moved, some r13 offsets moved, every branch and address pair fixed up to match. The
          tool has to recover the known new place of every function
  files   through the command line, from DOL files (one holding a zlib-packed image as Rebel
          Strike's does): the translated config and the runtime address report
"""
import os
import random
import struct
import sys
import tempfile
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import region_map as rm

FAILED = []


def check(ok, what):
    print("  %s %s" % ("ok  " if ok else "FAIL", what))
    if not ok:
        FAILED.append(what)


# --- a generated executable -------------------------------------------------------------
def build_dol(texts, datas, bss=(0, 0), entry=0):
    """A DOL file from [(address, bytes)] text and data sections."""
    offs, addrs, sizes = [0] * 18, [0] * 18, [0] * 18
    body = b""
    for slot, (a, d) in list(enumerate(texts)) + [(7 + i, s) for i, s in enumerate(datas)]:
        d = d + b"\0" * (-len(d) % 32)
        offs[slot], addrs[slot], sizes[slot] = 0x100 + len(body), a, len(d)
        body += d
    hdr = struct.pack(">18I18I18I3I", *(offs + addrs + sizes), bss[0], bss[1], entry)
    return hdr + b"\0" * (0x100 - len(hdr)) + body


def gen_code(rng, base, count, data_lo, data_hi, peers):
    """count random functions at base -> (words, [(start index, length)]). Calls are left as
    ('bl', function number) for link(); peers: how many functions there are in all."""
    words, funcs = [], []
    for k in range(count):
        start = len(words)
        kind = rng.random()
        if k == 0:
            # small-data bases, as __init_registers sets them
            words += [0x3DA08011, 0x61AD8000, 0x3C408012, 0x60428000, 0x4E800020]
        elif kind < 0.05:
            words.append(0x4E800020)
        elif kind < 0.10:
            words += [0x38600000, 0x4E800020]
        else:
            words += [0x9421FFE0, 0x7C0802A6, 0x90010024]
            for _ in range(rng.randint(2, 30)):
                c = rng.random()
                rd, ra, rb = rng.randint(3, 12), rng.randint(3, 12), rng.randint(3, 12)
                if c < 0.2:
                    words.append(0x38000000 | rd << 21 | ra << 16 | rng.randint(0, 0x7FF))
                elif c < 0.25:
                    words.append(0x38000000 | rd << 21 | rng.randint(1, 0x7FF))  # li
                elif c < 0.4:
                    off = -4 * rng.randint(0x40, 0x1C00)
                    words.append((0x80000000 if rng.random() < 0.6 else 0x90000000) | rd << 21 | 13 << 16 | (off & 0xFFFF))
                elif c < 0.6:
                    a = rng.randrange(data_lo, data_hi, 4)
                    words.append(0x3C000000 | rd << 21 | (((a + 0x8000) >> 16) & 0xFFFF))
                    if rng.random() < 0.5:
                        words.append(0x38000000 | rd << 21 | rd << 16 | (a & 0xFFFF))
                    else:
                        words.append(0x80000000 | ra << 21 | rd << 16 | (a & 0xFFFF))
                elif c < 0.8:
                    words.append(("bl", rng.randrange(peers)))
                elif c < 0.9:
                    words += [0x2C030000, 0x41820008, 0x7C000214 | rd << 21 | ra << 16 | rb << 11]
                else:
                    words.append(0x7C000214 | rd << 21 | ra << 16 | rb << 11)
            words += [0x80010024, 0x7C0803A6, 0x38210020, 0x4E800020]
        funcs.append((start, len(words) - start))
        if rng.random() < 0.2:
            words.append(0)  # alignment padding
    return words, funcs


def gen_image(seed=1):
    """-> (main.dol bytes, functions [(address, words)]): two text sections in the DOL and one
    more in a zlib-packed image inside a data section."""
    rng = random.Random(seed)
    plan = [(0x80003100, 6, 0x80100000, 0x80104000), (0x80004000, 300, 0x80100000, 0x80104000),
            (0x7F200000, 300, 0x7F300000, 0x7F304000)]
    total = sum(p[1] for p in plan)
    parts = [gen_code(rng, b, n, lo, hi, total) for b, n, lo, hi in plan]
    addrs = [p[0] + 4 * s for p, (_, fl) in zip(plan, parts) for s, _ in fl]
    texts = []
    for p, (words, _) in zip(plan, parts):
        out = []
        for i, w in enumerate(words):
            if isinstance(w, tuple):
                w = 0x48000001 | ((addrs[w[1]] - (p[0] + 4 * i)) & 0x03FFFFFC)
            out.append(w)
        texts.append((p[0], struct.pack(">%dI" % len(out), *out)))
    funcs = [(p[0] + 4 * s, n) for p, (_, fl) in zip(plan, parts) for s, n in fl]
    data = bytes(rng.randrange(256) for _ in range(0x4000))
    inner = build_dol([texts[2]], [(0x7F300000, data)], (0x7F304000, 0x1000))
    packed = zlib.compress(inner)
    blob = b"\0" * 0x40 + struct.pack(">II", len(packed), len(inner)) + packed
    dol = build_dol(texts[:2], [(0x80100000, data), (0x80118000, bytes(0x100)), (0x80200000 - 0x40, blob)], (0x80104000, 0x14000), 0x80003100)
    return dol, funcs


# --- "linked differently" ---------------------------------------------------------------
def relink(img, funcs, seed, shifts, sda_from, pad_every=37, nop_every=53, const_every=61):
    """A copy of img with code and data moved. shifts: [(lo, hi, delta)] for data addresses.
    -> (new Image, F: text address map, G: any address map, edited function numbers,
        data addresses whose every use was fixed up, sda offsets fixed up)"""
    rng = random.Random(seed)
    inserts = [dict() for _ in img.texts]      # word index -> filler words placed before it
    edited = set()
    for fi, f in enumerate(funcs):
        if fi and fi % pad_every == 0:
            n = rng.randint(1, 24)
            inserts[f.ti][f.idx] = [0x38600000 | rng.randint(1, 0x7FFF), 0x4E800020] + [0x60000000] * (n - 1)
        if fi % nop_every == 7 and f.n >= 8:
            inserts[f.ti][f.idx + 4] = [0x60000000]
            edited.add(fi)
    const = {}
    for fi, f in enumerate(funcs):
        if fi % const_every == 11 and fi not in edited:
            t = img.texts[f.ti]
            for i in range(f.idx, f.idx + f.n):
                w = t.words[i]
                if w >> 26 == 14 and (w >> 16) & 31 == 0:  # li
                    const[(f.ti, i)] = w ^ 0x15
                    edited.add(fi)
                    break
    cum = []
    for ti, t in enumerate(img.texts):
        keys = sorted(inserts[ti])
        tot, acc = 0, []
        for k in keys:
            tot += len(inserts[ti][k])
            acc.append(tot)
        cum.append((keys, acc))

    import bisect

    def F(addr):
        loc = img.text_at(addr)
        if not loc:
            return None
        keys, acc = cum[loc[0]]
        j = bisect.bisect_right(keys, loc[1])
        return addr + 4 * (acc[j - 1] if j else 0)

    def G(addr):
        t = F(addr)
        if t is not None:
            return t
        for lo, hi, d in shifts:
            if lo <= addr < hi:
                return addr + d
        return addr

    fixed_data, stale_data, fixed_sda = set(), set(), set()
    new_secs = []
    for ti, t in enumerate(img.texts):
        groups = {}
        for i, (li, v) in t.abs.items():
            groups.setdefault(li, []).append((i, v))
        patch = {}
        for li, uses in groups.items():
            his = set()
            for i, v in uses:
                nv = G(v)
                his.add((nv >> 16) if t.words[i] >> 26 == 24 else ((nv + 0x8000) >> 16) & 0xFFFF)
            if len(his) == 1 and li not in patch:
                patch[li] = (t.words[li] & 0xFFFF0000) | his.pop()
                for i, v in uses:
                    patch[i] = (t.words[i] & 0xFFFF0000) | (G(v) & 0xFFFF)
                    fixed_data.add(v)
            else:
                stale_data.update(v for _, v in uses)
        out = []
        for i, w in enumerate(t.words):
            fill = inserts[ti].get(i)
            if fill:
                out += fill
            here = F(t.base + 4 * i)
            op = w >> 26
            if i in patch:
                w = patch[i]
            elif (ti, i) in const:
                w = const[(ti, i)]
            elif op == 18 and not w & 2:
                w = (w & 0xFC000003) | ((G(t.branch[i]) - here) & 0x03FFFFFC)
            elif op == 16 and not w & 2:
                bd = w & 0xFFFC
                bd -= 0x10000 if bd & 0x8000 else 0
                nt = F(t.base + 4 * i + bd)
                if nt is not None and -0x8000 <= nt - here < 0x8000:
                    w = (w & 0xFFFF0003) | ((nt - here) & 0xFFFC)
            elif i in t.sda and t.sda[i][0] == 13 and sda_from <= t.sda[i][1] < 0x7FF0:
                w = (w & 0xFFFF0000) | ((t.sda[i][1] + 8) & 0xFFFF)
                fixed_sda.add(t.sda[i][1])
            out.append(w)
        new_secs.append(rm.Section(t.base, struct.pack(">%dI" % len(out), *out), True, t.sec.where))
    for s in img.sections:
        if s.text:
            continue
        addr, data = s.addr, s.data
        for lo, hi, d in shifts:
            if lo <= addr < hi:
                addr += d
            elif addr < lo < s.end:
                data = data[:lo - addr] + b"\0" * d + data[lo - addr:]
        new_secs.append(rm.Section(addr, data, False, s.where))
    bss = [(G(b), n) for b, n in img.bss]
    return rm.Image(new_secs, bss, img.name + " (relinked)"), F, G, edited, fixed_data - stale_data, fixed_sda


# --- the tests --------------------------------------------------------------------------
def test_self(img, funcs):
    print("self: %d functions" % len(funcs))
    m = rm.map_images(img, img, funcs)
    check(len(m.match) == len(funcs), "every function mapped (%d of %d)" % (len(m.match), len(funcs)))
    check(all(m.match[fi][0] == f.addr for fi, f in enumerate(funcs) if fi in m.match), "every function maps to itself")
    check(all(m.confidence(fi) == "high" for fi in range(len(funcs))), "all with high confidence")
    datas = [a for a in m.data if img.region_of(a)]
    bad = [a for a in datas if m.map_addr(a)[0] != a]
    check(not bad and datas, "%d data addresses map to themselves" % len(datas))
    check(all(m.map_sda(r, o)[0] == o for r, o in m.sdamap) and m.sdamap, "%d small-data offsets map to themselves" % len(m.sdamap))
    mids = [f.addr + 4 * (f.n // 2) for f in funcs[::7]]
    check(all(m.map_addr(a)[0] == a for a in mids), "addresses inside functions map to themselves")
    check(not m.conflicts, "no call-graph conflicts")


def test_relink(img, funcs, shifts, sda_from, seed=3):
    other, F, G, edited, fixed_data, fixed_sda = relink(img, funcs, seed, shifts, sda_from)
    m = rm.map_images(img, other, funcs)
    n = len(funcs)
    right = [fi for fi in range(n) if fi in m.match and m.match[fi][0] == F(funcs[fi].addr)]
    wrong = [fi for fi in range(n) if fi in m.match and m.match[fi][0] != F(funcs[fi].addr)]
    moved = sum(1 for f in funcs if F(f.addr) != f.addr)
    print("relink: %d functions, %d moved, %d edited; mapped %d, right %d, wrong %d, unmapped %d" % (
        n, moved, len(edited), len(m.match), len(right), len(wrong), n - len(m.match)))
    high_wrong = [fi for fi in wrong if m.confidence(fi) == "high"]
    check(not high_wrong, "no high-confidence mapping is wrong (%d)" % len(high_wrong))
    check(len(right) >= 0.995 * n, "at least 99.5%% of the functions recovered (%.2f%%)" % (100.0 * len(right) / n))
    plain = [fi for fi in range(n) if fi not in edited]
    check(all(fi in right for fi in plain if m.confidence(fi) == "high") and
          sum(1 for fi in plain if m.confidence(fi) == "high") >= 0.99 * len(plain),
          "unedited functions: %d of %d at high confidence, all right" % (sum(1 for fi in plain if m.confidence(fi) == "high"), len(plain)))
    ed_right = [fi for fi in edited if fi in right]
    check(len(ed_right) >= 0.9 * len(edited), "edited functions found: %d of %d" % (len(ed_right), len(edited)))
    check(all(not m.match[fi][1].startswith("exact") for fi in edited if fi in m.match), "edited functions are reported as changed")
    # data: every address whose uses were all fixed up
    seen = [a for a in fixed_data if a in m.data and not img.text_at(a) and img.region_of(a)]
    good = [a for a in seen if m.map_addr(a)[0] == G(a)]
    shifted = sum(1 for a in seen if G(a) != a)
    check(seen and len(good) >= 0.999 * len(seen), "data addresses: %d of %d right (%d of them moved)" % (len(good), len(seen), shifted))
    fixed_sda = {o for o in fixed_sda if (13, o) in m.sdamap}  # (those some unedited function uses)
    sgood = [o for o in fixed_sda if m.map_sda(13, o)[0] == o + 8]
    still = [o for (r, o) in m.sdamap if r == 13 and o < sda_from]
    check(fixed_sda and len(sgood) == len(fixed_sda), "moved r13 offsets: %d of %d right" % (len(sgood), len(fixed_sda)))
    check(all(m.map_sda(13, o)[0] == o for o in still), "%d unmoved r13 offsets stay" % len(still))
    mids = [(f.addr + 4 * (f.n // 2)) for fi, f in enumerate(funcs) if fi % 5 == 0 and fi not in edited and fi in m.match]
    check(all(m.map_addr(a)[0] == F(a) for a in mids), "%d addresses inside unedited functions follow them" % len(mids))
    return other, F, G, m


def funcs_of(img, pairs):
    out = []
    for a, n in pairs:
        ti, idx = img.text_at(a)
        out.append(rm.Func(a, n, "", ti, idx))
    return sorted(out, key=lambda f: f.addr)


def test_generated():
    print("== generated executable")
    dol, pairs = gen_image()
    with tempfile.TemporaryDirectory() as tmp:
        usa_path = os.path.join(tmp, "usa.dol")
        open(usa_path, "wb").write(dol)
        img = rm.Image.load(usa_path)
        check(img.embedded == [0x80200000], "the zlib-packed image is found (%s)" % ", ".join("%08X" % a for a in img.embedded))
        check(len(img.texts) == 3 and img.r13 == 0x80118000 and img.r2 == 0x80128000, "three text sections, r13 and r2 read from the code")
        funcs = funcs_of(img, pairs)
        test_self(img, funcs)
        shifts = [(0x80102000, 0x80200000 - 0x40, 0x1040), (0x7F301000, 0x7F400000, 0x20)]
        other, F, G, m = test_relink(img, funcs, shifts, -0x3000)
        check(other.r13 == 0x80118000 + 0x1040, "the moved r13 base is read from the relinked code")

        # files: write the relinked image as a DOL (its packed image re-packed) and run the CLI
        print("files:")
        inner_t = [(s.addr, s.data) for s in other.sections if s.text and s.where.startswith("embedded")]
        inner_d = [(s.addr, s.data) for s in other.sections if not s.text and s.where.startswith("embedded")]
        inner = build_dol(inner_t, inner_d, other.bss[1])
        packed = zlib.compress(inner)
        outer_t = [(s.addr, s.data) for s in other.sections if s.text and s.where == "main.dol"]
        outer_d = [(s.addr, s.data) for s in other.sections if not s.text and s.where == "main.dol" and s.end != 0x80200000 + len(img.sections[-1].data) - 0x40]
        outer_d = [d for d in outer_d if d[0] < 0x80180000] + [(0x80200000, struct.pack(">II", len(packed), len(inner)) + packed)]
        other_path = os.path.join(tmp, "other.dol")
        open(other_path, "wb").write(build_dol(outer_t, outer_d, other.bss[0], 0x80003100))
        cfg = os.path.join(tmp, "config", "USA")
        os.makedirs(cfg)
        named = [f for f in funcs if f.n >= 8][5:400:60]
        with open(os.path.join(cfg, "symbols.txt"), "w") as o:
            o.write("# test symbols\n")
            for k, f in enumerate(named):
                o.write("%08x Fn%d   # a comment\n" % (f.addr, k))
        mid = named[1].addr + 8
        with open(os.path.join(cfg, "hooks.txt"), "w") as o:
            o.write("# test hooks\nhle     Fn0\nidle    %08x\n" % mid)
        with open(os.path.join(cfg, "layout.txt"), "w") as o:
            o.write("embedded_zlib 80200000\n")
        with open(os.path.join(tmp, "functions.txt"), "w") as o:
            for f in funcs:
                o.write("%08X %6d\n" % (f.addr, f.n))
        src = os.path.join(tmp, "src")
        os.makedirs(src)
        d_usa = next(a for a in sorted(m.data) if img.region_of(a) and G(a) != a and m.map_addr(a)[0] == G(a))
        s_usa = max(o for (r, o) in m.sdamap if r == 13 and o >= -0x3000 and m.map_sda(13, o)[0] == o + 8)
        with open(os.path.join(src, "hle.cpp"), "w") as o:
            o.write("static constexpr u32 kFn = 0x%08Xu;  // called from 0x%08X\n" % (named[2].addr, mid))
            o.write("static constexpr u32 kData = 0x%08Xu;\n// r13-0x%X and low memory 0x800000F8, not ours: 0x81234568\n" % (d_usa, -s_usa))
        out = os.path.join(tmp, "out")
        rc = rm.main([usa_path, other_path, "--id", "TEST01", "--functions", os.path.join(tmp, "functions.txt"),
                      "--config", cfg, "--src", src, "--out", out, "--quiet"])
        check(rc == 0, "the command line runs")
        sym = open(os.path.join(out, "config", "TEST01", "symbols.txt")).read()
        check(all("%08x Fn%d " % (F(f.addr), k) in sym for k, f in enumerate(named)), "symbols.txt translated")
        hooks = open(os.path.join(out, "config", "TEST01", "hooks.txt")).read()
        check("idle    %08x" % F(mid) in hooks and "hle     Fn0" in hooks, "hooks.txt translated (names kept, addresses mapped)")
        check("embedded_zlib 80200000" in open(os.path.join(out, "config", "TEST01", "layout.txt")).read(), "layout.txt written")
        rep = open(os.path.join(out, "runtime_addresses.txt")).read()
        check("%08X\t%08X" % (named[2].addr, F(named[2].addr)) in rep and "%08X\t%08X" % (mid, F(mid)) in rep, "report: code addresses mapped")
        check("%08X\t%08X" % (d_usa, G(d_usa)) in rep, "report: a moved data address mapped")
        check("r13%+d\tr13%+d" % (s_usa, s_usa + 8) in rep, "report: a moved r13 offset mapped")
        check("800000F8\t800000F8" in rep and "81234568\tn/a" in rep, "report: low memory kept, a foreign constant unmapped")
        amap = open(os.path.join(out, "address_map.txt")).read()
        check(amap.count("\n") == len(funcs) + 2, "address_map.txt lists every function")
        # without functions.txt: starts are guessed
        g = rm.guess_functions(img)
        gs = {f.addr for f in g}
        hit = sum(1 for f in funcs if f.addr in gs)
        check(hit >= 0.85 * len(funcs), "guessed function starts cover %d of %d real ones" % (hit, len(funcs)))


def test_real(dol, functions):
    print("== %s" % dol)
    img = rm.Image.load(dol)
    funcs = rm.read_functions(functions, img)
    test_self(img, funcs)
    test_relink(img, funcs, [(0x7F700000, 0x7F900000, 0x10C0), (0x80050000, 0x80200000, 0x20)], -0x6000)


if __name__ == "__main__":
    test_generated()
    if len(sys.argv) >= 3:
        test_real(sys.argv[1], sys.argv[2])
    elif len(sys.argv) == 2:
        sys.exit("usage: region_map_test.py [<USA main.dol> <functions.txt>]")
    print("%d failed" % len(FAILED) if FAILED else "all passed")
    sys.exit(1 if FAILED else 0)
