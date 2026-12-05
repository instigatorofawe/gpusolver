#!/usr/bin/env python3
"""Aggregates poc_baseline.sh raw.csv into summary.csv: per (spot, flop, compress, pfs_build,
check_rule), the median of every numeric column over runs, plus the min of each crossing time
(t_*_min). A run that did not reach a target (-1) makes that target's t_/it_/gap_ medians -1. Prints a readable table and, per
(spot, flop), the better of fp32 / compressed for each target."""
import csv
import statistics
import sys


def fmt(v):
    return str(int(v)) if float(v).is_integer() else "%.6g" % v


def main(raw_path, out_path):
    rows = list(csv.DictReader(open(raw_path)))
    if not rows:
        sys.exit("no rows in " + raw_path)
    keys = ("spot", "flop", "compress", "pfs_build", "check_rule")
    num_cols = [c for c in rows[0] if c not in keys + ("run",)]
    tcols = [c for c in num_cols if c.startswith("t_")]
    target_cols = [c for c in num_cols if c.split("_")[0] in ("t", "it", "gap")]
    groups = {}
    for r in rows:
        groups.setdefault(tuple(r[k] for k in keys), []).append(r)
    out_cols = list(keys) + ["n_runs"] + num_cols + [c + "_min" for c in tcols]
    summary = []
    for key, rs in groups.items():
        s = dict(zip(keys, key))
        s["n_runs"] = len(rs)
        for c in num_cols:
            vals = [float(r[c]) for r in rs if r[c] != ""]
            if not vals:
                s[c] = ""
            elif c in target_cols and any(v < 0 for v in vals):
                s[c] = -1
            else:
                s[c] = fmt(statistics.median(vals))
        for c in tcols:
            vals = [float(r[c]) for r in rs if r[c] != "" and float(r[c]) >= 0]
            s[c + "_min"] = fmt(min(vals)) if vals else -1
        summary.append(s)
    with open(out_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=out_cols)
        w.writeheader()
        w.writerows(summary)

    print("%-4s %-7s %-4s %4s %7s %9s %9s %s" % ("spot", "flop", "cmp", "runs", "iters", "ms/iter", "RSS GiB",
                                                "  ".join("t@%s%%" % c[2:] for c in tcols)))
    for s in summary:
        rss = float(s["max_rss_bytes"]) / 2**30 if s["max_rss_bytes"] != "" else float("nan")
        print("%-4s %-7s %-4s %4d %7s %9s %9.2f %s" % (s["spot"], s["flop"], s["compress"], s["n_runs"], s["iters"],
                                                     s["ms_per_iter"], rss, "  ".join("%7s" % s[c] for c in tcols)))
    best = {}
    for s in summary:
        for c in tcols:
            v = float(s[c])
            if v >= 0:
                k = (s["spot"], s["flop"], c)
                if k not in best or v < best[k][0]:
                    best[k] = (v, s["compress"])
    for (spot, flop, c), (v, cmp_) in sorted(best.items()):
        print("best %s %s %s: %.3f s (compress=%s)" % (spot, flop, c, v, cmp_))
    builds = sorted({(s["pfs_build"], s["check_rule"]) for s in summary})
    print("pfs build / check rule: " + ", ".join("%s / %s" % b for b in builds))
    print("wrote " + out_path)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
