#!/usr/bin/env python3
"""Summarize a benchmark CSV (R2_BENCH_CSV): frame time, game-thread time, presenting, draws, stutters.

Usage: summarize.py <bench.csv> [--from RETRACE] [--to RETRACE] [--label NAME] [--json OUT]

Only frames between --from and --to (retrace counts, from the CSV) are counted, so warm-up
(boot, menus, shader compiles) can be left out and two runs compared over the same span.
"""
import argparse
import csv
import json
import statistics


def pct(values, p):
    if not values:
        return 0.0
    s = sorted(values)
    k = (len(s) - 1) * p / 100.0
    lo, hi = int(k), min(int(k) + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv")
    ap.add_argument("--from", dest="start", type=int, default=0)
    ap.add_argument("--to", dest="end", type=int, default=1 << 31)
    ap.add_argument("--label", default="")
    ap.add_argument("--json")
    a = ap.parse_args()
    rows = []
    with open(a.csv, newline="") as f:
        for r in csv.DictReader(f):
            # (a row cut off when the run was stopped has missing fields: None. Skip it, or every
            # column it lacks would drop out of the means below.)
            if any(v is None or v == "" for v in r.values()):
                continue
            try:
                if a.start <= int(r["retrace"]) <= a.end:
                    rows.append(r)
            except (KeyError, ValueError):
                pass
    if not rows:
        print("no frames in range")
        return
    frame = [float(r["frame_us"]) / 1000 for r in rows]
    busy = [float(r["busy_us"]) / 1000 for r in rows]
    pres = [float(r["present_us"]) / 1000 for r in rows]
    draws = [int(r["draws"]) for r in rows]
    span = float(rows[-1]["host_s"]) - float(rows[0]["host_s"])
    out = {
        "label": a.label,
        "frames": len(rows),
        "retraces": [int(rows[0]["retrace"]), int(rows[-1]["retrace"])],
        "fps": len(rows) / span if span > 0 else 0.0,
        "frame_ms_mean": statistics.fmean(frame),
        "frame_ms_p50": pct(frame, 50),
        "frame_ms_p95": pct(frame, 95),
        "frame_ms_p99": pct(frame, 99),
        "frame_ms_max": max(frame),
        "busy_ms_mean": statistics.fmean(busy),
        "busy_ms_p95": pct(busy, 95),
        "present_ms_mean": statistics.fmean(pres),
        "draws_mean": statistics.fmean(draws),
        "draws_max": max(draws),
        "frames_over_16_7ms": sum(1 for x in frame if x > 16.7),
        "frames_over_25ms": sum(1 for x in frame if x > 25.0),
        "frames_over_50ms": sum(1 for x in frame if x > 50.0),
    }
    # GP thread columns (docs/PERF_GPTHREAD_STAGES.md), when the CSV has them: per-frame means;
    # the *_us ones are 0 unless the run had R2_GP_PERF=1.
    for col in (rows[0].keys() if rows else []):
        if col and col.startswith("gp_"):
            try:
                out[col + "_mean"] = statistics.fmean(float(r[col]) for r in rows)
            except (TypeError, ValueError):
                pass
    if "gp_exec_us_mean" in out and "gp_job_us_mean" in out:
        out["gp_stage3_prize_ms"] = (out["gp_exec_us_mean"] - out["gp_job_us_mean"]) / 1000
    w = max(len(k) for k in out)
    for k, v in out.items():
        print(f"{k:<{w}}  {v:.2f}" if isinstance(v, float) else f"{k:<{w}}  {v}")
    if a.json:
        with open(a.json, "w") as f:
            json.dump(out, f, indent=1)


if __name__ == "__main__":
    main()
