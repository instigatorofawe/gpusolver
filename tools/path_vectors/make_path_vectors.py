#!/usr/bin/env python3
"""Generates the C4 path vectors (tests/fixtures/path/<spot>.json) from the engine's own tree.

  make_path_vectors.py <tree_info binary> <out dir>

For each golden spot it runs `tree_info --dump` (the engine's ActionTree, bench/tree_info.cpp), takes every
template node, substitutes concrete turn / river cards for the chance steps, and writes:
  display   canonical path in displayed suits      "X/B18/C/D8d"
  pio       Pio node id                            "r:0:c:b18:c:8d"   (cumulative chips since the spot root)
  resolved  the solved instance under suit isomorphism (node_paths.md section 3)
  perm      display suit -> solved suit, as a 4-letter string over "cdhs" ("dchs" = c<->d swapped)
  kind      N (decision), T (terminal), D (chance)
The isomorphism rule is the engine's (isomorphism.hpp): two suits are interchangeable when the board holds
the same ranks in both and the ranges are suit-symmetric (true for the SRP ranges); a dealt card is solved
through the card of the same rank with the smallest interchangeable suit, applied to the already permuted
board, permutations composing along the path.
"""
import json
import pathlib
import subprocess
import sys

RANKS = "23456789TJQKA"
SUITS = "cdhs"
SPOTS = {
    # name: (board, flop bet, flop raise, turn/river bet, turn/river raise), engine syntax, pot 55, stack 975
    "S3_QsJh2h": ("QsJh2h", "33%", "", "75%", "3x"),
    "S3_QsJh2d": ("QsJh2d", "33%", "", "75%", "3x"),
}
TURN_CARDS = ["8d", "Ah", "2c", "Qd", "8c", "Ks"]
RIVER_CARDS = ["3d", "8c", "Kh", "2d"]


def card(s):
    return RANKS.index(s[0]) * 4 + SUITS.index(s[1])


def cstr(c):
    return RANKS[c // 4] + SUITS[c % 4]


def rep(board, c):
    ranks = [0] * 4
    for b in board:
        ranks[b % 4] |= 1 << (b // 4)
    s = c % 4
    for t in range(s):
        if ranks[t] == ranks[s]:
            return (c // 4) * 4 + t
    return c


def dump(tree_info, spot):
    board, fb, fr, lb, lr = spot
    out = subprocess.run([tree_info, "--dump", "f", "55", "975", fb, fr, lb, lr, lb, lr, "1.5", "0.15", "0.1"],
                         check=True, capture_output=True, text=True).stdout
    nodes = []
    for line in out.splitlines():
        if not line[:1] in "NTD" or "[" not in line:
            continue
        kind = line[0]
        toks = line[line.index("[") + 1:line.index("]")].split()
        nodes.append((kind, toks))
    return nodes


def vectors(board_s, nodes):
    board0 = [card(board_s[i:i + 2]) for i in range(0, len(board_s), 2)]
    out = []
    for kind, toks in nodes:
        deals = toks.count("/")
        choices = [[]]
        for d in range(deals):
            pool = TURN_CARDS if d == 0 else RIVER_CARDS
            choices = [c + [x] for c in choices for x in pool]
        for cards in choices[: 4 if deals else 1]:
            if len(set(cards)) != len(cards) or any(card(x) in board0 for x in cards):
                continue
            disp, pio, res = [], ["r", "0"], []
            perm = [0, 1, 2, 3]
            board = list(board0)  # solved suits
            commit = [0, 0]        # cumulative since the root
            street = [0, 0]
            actor = 0
            di = 0
            for t in toks:
                if t == "/":
                    c = card(cards[di]); di += 1
                    disp.append("D" + cstr(c)); pio.append(cstr(c))
                    cs = (c // 4) * 4 + perm[c % 4]
                    r = rep(board, cs)
                    if r != cs:
                        a, b = cs % 4, r % 4
                        perm = [b if p == a else a if p == b else p for p in perm]
                    board.append(r)
                    res.append("D" + cstr(r))
                    street = [0, 0]
                    actor = 0
                    continue
                disp.append(t); res.append(t)
                k = t[0]
                if k in "XF":
                    pio.append("c" if k == "X" else "f")
                elif k == "C":
                    commit[actor] += street[1 - actor] - street[actor]
                    street[actor] = street[1 - actor]
                    pio.append("c")
                else:
                    n = int(t[1:])
                    commit[actor] += n - street[actor]
                    street[actor] = n
                    pio.append("b%d" % commit[actor])
                actor = 1 - actor
            out.append({"kind": kind, "display": "/".join(disp) or "-", "pio": ":".join(pio),
                        "resolved": "/".join(res) or "-", "perm": "".join(SUITS[p] for p in perm)})
    return out


def main():
    tree_info, outdir = sys.argv[1], pathlib.Path(sys.argv[2])
    for name, spot in SPOTS.items():
        v = vectors(spot[0], dump(tree_info, spot))
        doc = {"schema": "gs.pathvectors/1", "spot": f"schemas/examples/{name}.ispot",
               "doc": "C4 vectors from the engine tree (tools/path_vectors/make_path_vectors.py); "
                      "display <-> pio round trip, display -> resolved under isomorphism",
               "vectors": v}
        (outdir / f"{name}.json").write_text(json.dumps(doc, indent=1) + "\n")
        print(name, len(v), "vectors")


if __name__ == "__main__":
    main()
