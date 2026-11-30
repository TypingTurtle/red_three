#!/usr/bin/env python3
"""refs.py <run dir> <retrace>...: which dumped frame stands for each reference retrace (the
first frame presented at or after it, from bench.csv), and whether its dump is there."""
import csv
import os
import sys

d = sys.argv[1]
rows = [int(r["retrace"]) for r in csv.DictReader(open(os.path.join(d, "bench.csv")))]
dumped = sorted(int(f[9:-4]) for f in os.listdir(d) if f.startswith("gx_frame_") and f[9:-4].isdigit() and f.endswith(".png"))
for r in map(int, sys.argv[2:]):
    # CSV row i (0-based) is presented frame i+2 (the CSV starts at the second frame)
    i = next((k for k, v in enumerate(rows) if v >= r), None)
    f = None if i is None else i + 2
    near = [x for x in dumped if f is not None and abs(x - f) <= 2]
    print(f"reference retrace {r}: frame {f if f is not None else '(not reached)'}; dump "
          + (f"gx_frame_{near[0]}" if near else "missing"))
