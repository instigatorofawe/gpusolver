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
The isomorphism rule is the engine's (isomorphism.hpp, node_paths.md section 2): at a chance node, a suit
transposition (a b) is a symmetry when it maps the ROOT board (the spot board) to itself as a set, fixes every
card dealt after the root (none of them has suit a or b), and the ranges are suit-symmetric (true for the SRP
ranges). A dealt card is solved through the card of the same rank with the smallest suit in its class, on the
already permuted (solved) board; permutations compose along the path.

The rule is re-implemented here only to write the files: tests/api/test_paths.cpp
(api_path_vectors_engine_resolution) recomputes `resolved` and `perm` for every vector with the engine's
next_card_outcomes on the spot's ranges, so a divergence from the engine fails the test suite.

Coverage: one-deal paths use every turn card in TURN_CARDS; two-deal paths rotate through all TURN x RIVER
pairs (TWO_DEAL_PER_TEMPLATE per template), so every turn appears with rivers (e.g. QsJh2d turn 2c, river 3d,
where clubs and diamonds hold the same ranks but the flop is not symmetric).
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
RIVER_CARDS = ["3d", "8c", "Kh", "2d", "Qc"]
TWO_DEAL_PER_TEMPLATE = 5


def card(s):
    return RANKS.index(s[0]) * 4 + SUITS.index(s[1])


def cstr(c):
    return RANKS[c // 4] + SUITS[c % 4]


def rep(board, root_n, c):
    """Representative of card c dealt onto `board` (solved suits; the first root_n cards are the root)."""
    ranks = [0] * 4
    for b in board[:root_n]:
        ranks[b % 4] |= 1 << (b // 4)
    used_after_root = {b % 4 for b in board[root_n:]}
    s = c % 4
    if s in used_after_root:
        return c
    for t in range(s):
        if t not in used_after_root and ranks[t] == ranks[s]:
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
    pairs = [[t, r] for t in TURN_CARDS for r in RIVER_CARDS]
    two_deal = 0
    for kind, toks in nodes:
        deals = toks.count("/")
        if deals == 0:
            choices = [[]]
        elif deals == 1:
            choices = [[t] for t in TURN_CARDS]
        else:
            k = two_deal * TWO_DEAL_PER_TEMPLATE
            choices = [pairs[(k + j) % len(pairs)] for j in range(TWO_DEAL_PER_TEMPLATE)]
            two_deal += 1
        for cards in choices:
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
                    r = rep(board, len(board0), cs)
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
