#!/usr/bin/env python3
"""Checks .pfref fixtures (gs.pfref/1, docs/design/mc5.md §4) without the C++ reader.

Usage: check_pfref.py <file or directory> ...

Per file: the format, probabilities in [0, 1] with rows summing to 1, range % equal to the combo-weighted
probabilities, values summing to zero (rake-free), NashConv = sum of the gains, gains >= 0. Files of our solver
(source gpusolver) must have NashConv <= 1e-7 bb (preflop_scope.md §6: the reference gate, heads-up and
three-handed). Heads-up files matching a row of the exact
reference table of preflop_scope.md §6 V1 must reproduce its SB value within 1e-5 bb and its push / call % within
0.05 pp. Across files of one directory: heads-up push % falls with the stack; for each portfolio file
(portfolio_*.pfref) the matching gpusolver file in the same terminal model is compared (values, range %), the
differences printed and gated at the V5 tolerances (range % within 0.05 pp, values within 1e-4 bb).
"""
import math
import os
import sys

K = 169


def class_combos(c):
    r, col = divmod(c, 13)
    return 6 if r == col else (4 if col > r else 12)


def parse(path):
    with open(path) as f:
        lines = [l.rstrip("\n") for l in f]
    if not lines or lines[0] != "gs.pfref/1":
        raise ValueError("missing gs.pfref/1 header")
    r = {"comments": [], "decisions": []}
    cur = None
    ended = False
    for n, line in enumerate(lines[1:], start=2):
        if not line:
            continue
        if line.startswith("#"):
            r["comments"].append(line[2:])
            continue
        if ended:
            raise ValueError(f"line {n}: content after end")
        t = line.split()
        k = t[0]
        if k == "game":
            kv = dict(x.split("=", 1) for x in t[1:])
            r["seats"] = int(kv["seats"])
            r["bb"], r["sb"], r["ante"] = int(kv["bb"]), int(kv["sb"]), int(kv["ante"])
            r["ante_mode"] = kv["ante_mode"]
        elif k == "positions":
            r["positions"] = t[1:]
        elif k == "stacks_chips":
            r["stacks"] = [int(x) for x in t[1:]]
        elif k in ("terminal_model", "tables", "solver", "source", "unit"):
            r[k] = line[len(k) + 1:]
        elif k == "nash_conv":
            r["nash_conv"] = float(t[1])
        elif k in ("gain", "value"):
            r[k] = [float(x) for x in t[1:]]
        elif k == "decision":
            cur = {"path": t[5], "actor": t[7], "actions": t[9:], "p": {}, "ev": {}}
            r["decisions"].append(cur)
        elif k == "range":
            cur["range"] = [float(x) for x in t[1:]]
        elif k in ("p", "ev"):
            if len(t) != 2 + K:
                raise ValueError(f"line {n}: {k} needs 169 numbers")
            cur[k][t[1]] = [float(x) for x in t[2:]]
        elif k == "end":
            ended = True
        else:
            raise ValueError(f"line {n}: unknown key {k}")
    if not ended:
        raise ValueError("missing end")
    return r


# preflop_scope.md §6 V1: (stack bb, ante bb) -> (SB value, push %, call %), exact references.
V1 = {(5, 0): (0.056201, 71.48, 62.07), (10, 0): (-0.045371, 58.28, 37.38), (15, 0): (-0.127227, 45.65, 28.55),
      (20, 0): (-0.183190, 40.24, 21.73), (10, 0.125): (-0.052571, 61.61, 41.92)}


def check_file(path):
    r = parse(path)
    errs = []
    n = r["seats"]
    if len(r["positions"]) != n or len(r["stacks"]) != n or len(r["gain"]) != n or len(r["value"]) != n:
        errs.append("seat arrays disagree")
    if r["unit"] != "bb_per_hand":
        errs.append("unit is not bb_per_hand")
    if abs(sum(r["value"])) > 1e-8:
        errs.append(f"values sum to {sum(r['value']):.2e}")
    if abs(sum(r["gain"]) - r["nash_conv"]) > 1e-9 + 1e-6 * abs(r["nash_conv"]):
        errs.append("nash_conv is not the sum of the gains")
    if min(r["gain"]) < -1e-10:
        errs.append("negative gain")
    ours = r["source"] == "gpusolver"
    limit = 1e-7
    if ours and r["nash_conv"] > limit:
        errs.append(f"NashConv {r['nash_conv']:.2e} above {limit:g}")
    for d in r["decisions"]:
        if set(d["p"]) != set(d["actions"]):
            errs.append(f"{d['path']}: p rows missing")
            continue
        for c in range(K):
            s = sum(d["p"][a][c] for a in d["actions"])
            if abs(s - 1) > 1e-8 or any(not (-1e-12 <= d["p"][a][c] <= 1 + 1e-12) for a in d["actions"]):
                errs.append(f"{d['path']}: class {c} row {s}")
                break
        for i, a in enumerate(d["actions"]):
            pct = 100.0 * sum(class_combos(c) * d["p"][a][c] for c in range(K)) / 1326.0
            if abs(pct - d["range"][i]) > 1e-3:
                errs.append(f"{d['path']}: range % of {a} {d['range'][i]} vs {pct:.4f}")
    if ours and n == 2 and r["stacks"][0] == r["stacks"][1]:
        key = (round((r["stacks"][0] - r["ante"]) / r["bb"], 6), r["ante"] / r["bb"])
        if key in V1:
            v, push, call = V1[key]
            sbv = r["value"][1]
            pp = r["decisions"][0]["range"][1]
            cp = r["decisions"][1]["range"][1]
            if abs(sbv - v) > 1e-5 or abs(pp - push) > 0.05 or abs(cp - call) > 0.05:
                errs.append(f"V1 {key}: SB value {sbv:.6f} push {pp:.2f} call {cp:.2f} vs {v} {push} {call}")
    return r, errs


def compare(a, b):
    """Max |value diff| and max |range % diff| of two files of one game."""
    dv = max(abs(x - y) for x, y in zip(a["value"], b["value"]))
    db = {d["path"]: d for d in b["decisions"]}
    dr = max(abs(x - y) for d in a["decisions"] for x, y in zip(d["range"], db[d["path"]]["range"]))
    return dv, dr


def main(argv):
    files = []
    for p in argv:
        if os.path.isdir(p):
            files += sorted(os.path.join(p, f) for f in os.listdir(p) if f.endswith(".pfref"))
        else:
            files.append(p)
    if not files:
        print("check_pfref: no files")
        return 1
    bad = 0
    parsed = {}
    for f in files:
        try:
            r, errs = check_file(f)
            parsed[os.path.basename(f)] = r
        except Exception as e:  # noqa: BLE001
            errs = [f"parse error: {e}"]
        status = "ok" if not errs else "FAILED: " + "; ".join(errs)
        print(f"{os.path.basename(f)}: {status}")
        bad += bool(errs)
    # Heads-up push % falls with the stack (no ante).
    hu = sorted(((r["stacks"][0] / r["bb"], r["decisions"][0]["range"][1]) for name, r in parsed.items()
                 if name.startswith("hu_") and r["seats"] == 2 and r["ante"] == 0))
    for (s1, p1), (s2, p2) in zip(hu, hu[1:]):
        if not p2 < p1:
            print(f"heads-up push % not falling: {s1} bb {p1:.2f}% -> {s2} bb {p2:.2f}%")
            bad += 1
    # Portfolio files against ours (same game, same terminal model).
    for name, r in sorted(parsed.items()):
        if not name.startswith("portfolio_"):
            continue
        mine = parsed.get(name[len("portfolio_"):])
        if not mine:
            continue
        dv, dr = compare(r, mine)
        ok = dv <= 1e-4 and dr <= 0.05
        print(f"{name} vs {name[len('portfolio_'):]}: max |value diff| {dv:.2e} bb, max |range diff| {dr:.4f} pp: "
              f"{'ok' if ok else 'OUTSIDE V5 tolerance'}")
        bad += not ok
    print(f"check_pfref: {len(files)} files, {bad} failed")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
