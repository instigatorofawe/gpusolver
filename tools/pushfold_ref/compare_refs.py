#!/usr/bin/env python3
"""Compares pairs of .pfref files of one game (docs/design/mc5.md §7), one CSV row per pair.

Usage: compare_refs.py [--gap-tol X] A1.pfref B1.pfref [A2.pfref B2.pfref ...]

Columns: the names, NashConv of A and B (bb/hand), max |value diff| over the seats (bb/hand), max |range %
diff| over every action of every decision (pp of 1,326 combos) and where (at_range), max |probability diff|
over all classes (at_p) and over the classes whose action-value gap in B (best minus second-best action value,
bb per dealt hand of the class; B must carry `ev` rows) exceeds --gap-tol (default 1e-3 bb), and where
(at_p_gap). Equilibria are not
unique and near-indifferent classes may mix freely (preflop_scope.md §6), so only the gated column is a
strategy difference in the usual sense.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from check_pfref import K, parse  # noqa: E402

RANKS = "AKQJT98765432"


def class_name(c):
    r, col = divmod(c, 13)
    if r == col:
        return RANKS[r] * 2
    return RANKS[min(r, col)] + RANKS[max(r, col)] + ("s" if col > r else "o")


def compare(a, b, gap_tol):
    dv = max(abs(x - y) for x, y in zip(a["value"], b["value"]))
    db = {d["path"]: d for d in b["decisions"]}
    best_r = (0.0, "-")
    best_p = (0.0, "-")
    best_g = (0.0, "-")
    for d in a["decisions"]:
        e = db[d["path"]]
        where = f"{d['actor']}@{d['path']}"
        for i, act in enumerate(d["actions"]):
            r = abs(d["range"][i] - e["range"][i])
            if r > best_r[0]:
                best_r = (r, f"{where}:{act}")
        for c in range(K):
            p = max(abs(d["p"][x][c] - e["p"][x][c]) for x in d["actions"])
            if p > best_p[0]:
                best_p = (p, f"{where}:{class_name(c)}")
            if e["ev"]:
                evs = sorted((e["ev"][x][c] for x in d["actions"]), reverse=True)
                if evs[0] - evs[1] > gap_tol and p > best_g[0]:
                    best_g = (p, f"{where}:{class_name(c)}")
    return dv, best_r, best_p, best_g


def main(argv):
    gap_tol = 1e-3
    if argv[:1] == ["--gap-tol"]:
        gap_tol = float(argv[1])
        argv = argv[2:]
    if len(argv) % 2 or not argv:
        print(__doc__)
        return 2
    print("a,b,nash_conv_a,nash_conv_b,max_value_diff_bb,max_range_diff_pp,at_range,max_p_diff,at_p,"
          f"max_p_diff_gap_gt_{gap_tol:g},at_p_gap")
    for fa, fb in zip(argv[0::2], argv[1::2]):
        a, b = parse(fa), parse(fb)
        dv, r, p, g = compare(a, b, gap_tol)
        print(f"{os.path.basename(fa)},{os.path.basename(fb)},{a['nash_conv']:.3e},{b['nash_conv']:.3e},{dv:.3e},"
              f"{r[0]:.4f},{r[1]},{p[0]:.4f},{p[1]},{g[0]:.4f},{g[1]}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
