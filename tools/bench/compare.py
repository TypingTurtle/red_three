#!/usr/bin/env python3
"""Compare two benchmark runs of a scenario for determinism.

Usage: compare.py <runA dir or bench.csv> <runB dir or bench.csv> [--from RETRACE] [--to RETRACE]

CSV: the frames (retrace numbers) each run presented and the draws of each; the first frame
where they part is reported. Directories (scenarios.sh output) also have their reference dumps
compared in order: gx_frame_<n>.png byte for byte and gx_frame_<n>.txt (every GX command).
"""
import argparse
import csv
import filecmp
import glob
import os
import re


def load(path):
    p = os.path.join(path, "bench.csv") if os.path.isdir(path) else path
    rows = []
    with open(p, newline="") as f:
        for r in csv.DictReader(f):
            try:
                rows.append((int(r["retrace"]), int(r["draws"])))
            except (KeyError, ValueError, TypeError):
                pass
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--from", dest="start", type=int, default=0)
    ap.add_argument("--to", dest="end", type=int, default=1 << 31)
    x = ap.parse_args()
    A = [r for r in load(x.a) if x.start <= r[0] <= x.end]
    B = [r for r in load(x.b) if x.start <= r[0] <= x.end]
    n = min(len(A), len(B))
    first = next((i for i in range(n) if A[i] != B[i]), None)
    print(f"frames: {len(A)} vs {len(B)} in range")
    if first is None:
        print(f"same retraces and draws for all {n} common frames" + ("" if len(A) == len(B) else " (one run is longer)"))
    else:
        print(f"first difference at frame #{first}: A retrace {A[first][0]} draws {A[first][1]}, "
              f"B retrace {B[first][0]} draws {B[first][1]}")
        da = {r: d for r, d in A}
        db = {r: d for r, d in B}
        common = sorted(set(da) & set(db))
        same = sum(1 for r in common if da[r] == db[r])
        print(f"retraces both presented: {len(common)} (A only {len(da) - len(common)}, B only {len(db) - len(common)}); "
              f"same draws at {same} of them")
    if os.path.isdir(x.a) and os.path.isdir(x.b):
        # the reference dumps, paired in order (their names are presented-frame numbers, which
        # differ between runs when the frames before the uncap point did)
        def dumps(d):
            return sorted((int(m.group(1)), m.group(0)) for m in
                          (re.match(r"gx_frame_(\d+)\.png$", os.path.basename(p)) for p in glob.glob(os.path.join(d, "gx_frame_*.png"))) if m)
        da, db = dumps(x.a), dumps(x.b)
        for (fa, na), (fb, nb) in zip(da, db):
            same_png = filecmp.cmp(os.path.join(x.a, na), os.path.join(x.b, nb), shallow=False)
            ta, tb = os.path.join(x.a, f"gx_frame_{fa}.txt"), os.path.join(x.b, f"gx_frame_{fb}.txt")
            same_txt = os.path.exists(ta) and os.path.exists(tb) and _same_cmds(ta, tb)
            print(f"ref frame {fa} vs {fb}: picture {'identical' if same_png else 'DIFFERENT'}"
                  f"{'' if same_png else _pixel_diff(os.path.join(x.a, na), os.path.join(x.b, nb))}, "
                  f"GX commands {'identical' if same_txt else 'DIFFERENT'}")
        if len(da) != len(db):
            print(f"dumps: {len(da)} vs {len(db)}")


def _pixel_diff(a, b):
    """how far apart two pictures are: mean absolute difference (0-255) and the share of pixels off by more than 16"""
    try:
        from PIL import Image, ImageChops
    except ImportError:
        return ""
    ia, ib = Image.open(a).convert("RGB"), Image.open(b).convert("RGB")
    if ia.size != ib.size:
        return f" (sizes {ia.size} vs {ib.size})"
    d = ImageChops.difference(ia, ib).convert("L")
    h = d.histogram()
    n = sum(h)
    mean = sum(i * c for i, c in enumerate(h)) / n
    return f" (mean diff {mean:.1f}/255, {100 * sum(h[17:]) / n:.1f}% of pixels off by >16)"


def _same_cmds(a, b):
    """the dumps' commands, without the header line that names the frame number"""
    def body(p):
        with open(p, "rb") as f:
            return [l for l in f if not l.startswith(b"=== presented frame")]
    return body(a) == body(b)

if __name__ == "__main__":
    main()
