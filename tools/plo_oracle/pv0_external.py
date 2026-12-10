#!/usr/bin/env python3
"""PV0 external oracle (docs/design/pl2.md §5.3): exact hand-vs-hand equity from PHEvaluator (Apache-2.0,
pip `phevaluator`), compared with `isolver equity --json`. Usage: pv0_external.py ISOLVER [random cases] [seed]"""
import itertools, json, random, subprocess, sys
from multiprocessing import Pool

import phevaluator as ph

RANKS, SUITS = "23456789TJQKA", "cdhs"
DECK = [r + s for r in RANKS for s in SUITS]


def split(h):
    return [h[i:i + 2] for i in range(0, len(h), 2)]


def shares(args):
    hands, board, first = args
    used = set(board) | {c for h in hands for c in h}
    rest = [c for c in DECK if c not in used]
    need = 5 - len(board)
    share = [0] * len(hands)  # halves: two players
    boards = 0
    for extra in itertools.combinations(rest, need):
        if need and extra[0] != first:
            continue
        b = list(board) + list(extra)
        r = [ph.evaluate_omaha_cards(*b, *h) for h in hands]
        best = min(r)
        win = [i for i, x in enumerate(r) if x == best]
        for i in win:
            share[i] += 2 // len(win) if len(win) <= 2 else 0
        boards += 1
    return boards, share


def oracle(hands, board):
    used = set(board) | {c for h in hands for c in h}
    rest = [c for c in DECK if c not in used]
    if len(board) == 5:
        jobs = [(hands, board, None)]
    else:
        jobs = [(hands, board, c) for c in rest]
    with Pool(6) as p:
        out = p.map(shares, jobs)
    return sum(o[0] for o in out), [sum(o[1][i] for o in out) for i in range(len(hands))]


def isolver(exe, hands, board):
    args = [exe, "equity", "--variant", "plo4", *["".join(h) for h in hands], "--json"]
    if board:
        args += ["--board", "".join(board)]
    return json.loads(subprocess.run(args, check=True, capture_output=True, text=True).stdout)


def check(exe, hands, board):
    boards, share = oracle(hands, board)
    j = isolver(exe, hands, board)
    ok = j["boards"] == boards and j["denominator"] == 2 * boards and [p["share"] for p in j["players"]] == share
    print(f"{' vs '.join(''.join(h) for h in hands)} board {''.join(board) or '-'}: oracle {share[0]}/{2 * boards}"
          f" isolver {j['players'][0]['share']}/{j['denominator']} {'OK' if ok else 'MISMATCH'}", flush=True)
    return ok


def main():
    exe = sys.argv[1]
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    rng = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 1)
    cases = [([split("AsAhKsKh"), split("9c8d7c6d")], [])]
    for i in range(n):
        d = rng.sample(DECK, 8 + 3 + i % 3)
        cases.append(([d[0:4], d[4:8]], d[8:]))
    # Adversarial: board flush / straight traps, ties.
    cases += [([split("AsKd2c3h"), split("QsJs4d5h")], split("TsJdQh2s")),
              ([split("AhKhQd2c"), split("AdKdQh3c")], split("JsTc9h")),
              ([split("7c7d2h3s"), split("8c8d2s3h")], split("7h8h9h")),
              ([split("AsAh5c6d"), split("KsKh5d6c")], split("2s3s4sQd"))]
    bad = sum(not check(exe, h, b) for h, b in cases)
    print(f"PV0 external oracle (PHEvaluator): {len(cases)} cases, {bad} mismatches: {'PASS' if not bad else 'FAIL'}")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
