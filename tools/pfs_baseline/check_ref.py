#!/usr/bin/env python3
"""Validates .pfsref files (format: tools/pfs_baseline/README.md). Exit status 1 on any failure.

Usage: check_ref.py FILE...

Checks, independently of postflop-solver:
  * structure and field order; counts match;
  * range strings equal tests/test_data.hpp's kSrpOopRange / kSrpIpRange (when the file uses them);
  * hand lists equal our own expansion of the range strings minus board-blocked combos, in pfs order
    (ascending (low card id, high card id), card id = 4 * rank + suit, suits c < d < h < s), and agree
    with bench/data/srp_btn_bb_QsJh2h.txt when the board starts with QsJh2h and the ranges are the SRP ones;
  * ev <p> == sum_i nw_i * hand_ev[p][i] / sum_i nw_i with nw_i = w_i * sum_{j compatible} w_j, and
    ev oop + ev ip == pot (with rake: pot minus a rake between that of the starting pot and that of the
    largest pot); the same weighted averages of hand_eq sum to 1;
  * per hand: 0 <= hand_eq <= 1 and pot/2 - stack <= hand_ev <= pot/2 + stack; on a river board,
    hand_eq equals our own brute-force showdown equity (pins its normalization);
  * trace iterations increase; exploitability >= 0;
  * node lines (full dumps): preorder (each parent path seen before); the acting player and the
    action tokens are consistent with replaying the path (OOP acts first on every street, players
    alternate, X only facing no bet, F/C only facing a bet, bet-to amounts increase); completeness:
    the root is present, and every action that does not end the hand leads to a node line, either
    directly or, when it closes a street before the river with chips behind, through every one of
    the 52 - |board| cards (no card is excluded for the SRP ranges); no other node lines exist;
    strategies in [0, 1] and summing to 1 for every hand not blocked by the node's board.
"""
import itertools
import math
import os
import re
import sys

RANKS = "23456789TJQKA"
SUITS = "cdhs"
ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


def card_id(s):
    return 4 * RANKS.index(s[0]) + SUITS.index(s[1])


def card_str(c):
    return RANKS[c // 4] + SUITS[c % 4]


def parse_cards(s):
    return [card_id(s[i:i + 2]) for i in range(0, len(s), 2)]


def hole_str(a, b):
    hi, lo = max(a, b), min(a, b)
    return card_str(hi) + card_str(lo)


def combos(r1, r2, kind):
    """All combos of ranks r1 >= r2 (indices) of kind 'p', 's', 'o' or '' (= s + o)."""
    out = []
    for s1 in range(4):
        for s2 in range(4):
            a, b = 4 * r1 + s1, 4 * r2 + s2
            if r1 == r2:
                if s1 < s2:
                    out.append((a, b))
            elif kind in ("s", "") and s1 == s2:
                out.append((a, b))
            elif kind in ("o", "") and s1 != s2:
                out.append((a, b))
    return out


def expand_range(rs):
    """Our own expansion of the range syntax used here: XX, XX+, XX-YY, XYs/o, XYs/o+, XYs-XZs."""
    hands = {}
    for tok in rs.split(","):
        tok = tok.strip()
        if not tok:
            continue
        if ":" in tok:
            raise ValueError("weighted ranges are not supported by this checker: " + tok)
        m = re.fullmatch(r"([2-9TJQKA])([2-9TJQKA])([so]?)(\+?)(?:-([2-9TJQKA])([2-9TJQKA])([so]?))?", tok)
        if not m:
            raise ValueError("bad range token " + tok)
        h, k, kind, plus, h2, k2, kind2 = m.groups()
        r1, r2 = RANKS.index(h), RANKS.index(k)
        if r1 < r2:
            r1, r2 = r2, r1
        pairs = []
        if r1 == r2:  # pocket pairs
            if plus:
                pairs = [(r, r) for r in range(r1, 13)]
            elif h2:
                lo = RANKS.index(h2)
                pairs = [(r, r) for r in range(min(r1, lo), max(r1, lo) + 1)]
            else:
                pairs = [(r1, r1)]
        else:
            if plus:
                pairs = [(r1, r) for r in range(r2, r1)]
            elif h2:
                assert RANKS.index(h2) == r1 and kind2 == kind, tok
                lo = RANKS.index(k2)
                pairs = [(r1, r) for r in range(min(r2, lo), max(r2, lo) + 1)]
            else:
                pairs = [(r1, r2)]
        for a, b in pairs:
            for c in combos(a, b, kind):
                hands[(min(c), max(c))] = 1.0
    return hands


def read_test_ranges():
    path = os.path.join(ROOT, "tests", "test_data.hpp")
    txt = open(path).read()
    out = {}
    for name in ("kSrpOopRange", "kSrpIpRange"):
        m = re.search(name + r'\s*=\s*"([^"]*)"', txt)
        out[name] = m.group(1) if m else None
    return out


def read_bench_hands():
    path = os.path.join(ROOT, "bench", "data", "srp_btn_bb_QsJh2h.txt")
    if not os.path.exists(path):
        return None
    d = {}
    for line in open(path):
        t = line.split()
        if t and t[0] in ("oop", "ip"):
            d[t[0]] = t[1:]
    return d


def eval5(cards):
    """Comparable rank of a 5-card hand (higher is better); card ids as above."""
    ranks = sorted((c // 4 for c in cards), reverse=True)
    flush = len({c % 4 for c in cards}) == 1
    uniq = sorted(set(ranks), reverse=True)
    straight_hi = None
    if len(uniq) == 5:
        if uniq[0] - uniq[4] == 4:
            straight_hi = uniq[0]
        elif uniq == [12, 3, 2, 1, 0]:  # wheel
            straight_hi = 3
    counts = sorted(((ranks.count(r), r) for r in uniq), reverse=True)
    shape = [c for c, _ in counts]
    kick = [r for _, r in counts]
    if straight_hi is not None and flush:
        return (8, straight_hi)
    if shape == [4, 1]:
        return (7, *kick)
    if shape == [3, 2]:
        return (6, *kick)
    if flush:
        return (5, *ranks)
    if straight_hi is not None:
        return (4, straight_hi)
    if shape == [3, 1, 1]:
        return (3, *kick)
    if shape == [2, 2, 1]:
        return (2, *kick)
    if shape == [2, 1, 1, 1]:
        return (1, *kick)
    return (0, *ranks)


def eval7(cards):
    return max(eval5(c) for c in itertools.combinations(cards, 5))


def replay(path, stack):
    """Replays a node path. Returns (to_act, bets [oop, ip] on the current street, chips each player
    committed on earlier streets, number of dealt cards, previous token) or raises ValueError."""
    to_act, bets, committed, dealt, prev = 0, [0, 0], 0, 0, None
    for tok in ([] if path == "-" else path.split("/")):
        if tok.startswith("D"):
            if bets[0] != bets[1] or prev not in ("X", "C"):
                raise ValueError("card dealt before the street closed")
            committed += bets[0]
            to_act, bets, dealt = 0, [0, 0], dealt + 1
        elif tok == "X":
            if bets[0] != bets[1]:
                raise ValueError("check facing a bet")
            to_act = 1 - to_act
        elif tok in ("C", "F"):
            if bets[to_act] >= bets[1 - to_act]:
                raise ValueError("%s without a bet to face" % tok)
            if tok == "C":
                bets[to_act] = bets[1 - to_act]
            to_act = 1 - to_act
        else:
            amt = int(tok[1:])
            if amt <= bets[1 - to_act] or committed + amt > stack:
                raise ValueError("bad bet-to amount %s" % tok)
            bets[to_act] = amt
            to_act = 1 - to_act
        prev = tok
    return to_act, bets, committed, dealt, prev


class Checker:
    def __init__(self, path):
        self.path = path
        self.errors = []

    def err(self, msg):
        if len(self.errors) < 50:
            self.errors.append(msg)

    def run(self):
        lines = open(self.path).read().split("\n")
        if lines and lines[-1] == "":
            lines.pop()
        toks = [ln.split() for ln in lines]
        pos = 0

        def take(key, nmin=1):
            nonlocal pos
            if pos >= len(toks) or not toks[pos] or toks[pos][0] != key:
                raise ValueError("line %d: expected '%s', got '%s'" % (pos + 1, key, lines[pos] if pos < len(lines) else "EOF"))
            t = toks[pos]
            pos += 1
            if len(t) < nmin + 1:
                raise ValueError("line %d: too few fields" % pos)
            return t[1:]

        def peek():
            return toks[pos][0] if pos < len(toks) and toks[pos] else None

        if take("pfsref") != ["1"]:
            self.err("unsupported version")
        spot = take("spot")[0]
        board_s = take("board")[0]
        board = parse_cards(board_s)
        initial = take("initial")[0]
        exp_initial = {3: "flop", 4: "turn", 5: "river"}[len(board)]
        if initial != exp_initial:
            self.err("initial %s does not match board length" % initial)
        pot = int(take("pot")[0])
        stack = int(take("stack")[0])
        streets = ["flop", "turn", "river"]
        for st in streets[streets.index(initial):]:
            t = take("sizes", 2)
            if t[0] != st or len(t[1].split(";")) != 4:
                self.err("bad sizes line for %s: %s" % (st, t))
        thr = [float(x) for x in take("thresholds", 3)]
        rake_rate, rake_cap = 0.0, 0.0
        if peek() == "rake":
            t = take("rake", 2)
            rake_rate, rake_cap = float(t[0]), float(t[1])  # cap "inf" = no cap
            if not (0 <= rake_rate <= 1) or not rake_cap >= 0:
                self.err("bad rake %s" % t)
        raked = rake_rate > 0 and rake_cap > 0
        ranges = {}
        for p in ("oop", "ip"):
            t = take("range", 2)
            if t[0] != p:
                self.err("range order")
            ranges[p] = t[1]
        hands = {}
        for p in ("oop", "ip"):
            t = take("hands", 2)
            n = int(t[1])
            if t[0] != p or len(t) - 2 != n:
                self.err("hands %s count mismatch" % p)
            hands[p] = t[2:]
        iters = int(take("iterations")[0])
        trace = []
        while peek() == "trace":
            t = take("trace", 2)
            trace.append((int(t[0]), float(t[1])))
        expl = float(take("exploitability")[0])
        ev = {}
        for p in ("oop", "ip"):
            t = take("ev", 2)
            if t[0] != p:
                self.err("ev order")
            ev[p] = float(t[1])
        hand_ev, hand_eq = {}, {}
        for key, dst in (("hand_ev", hand_ev), ("hand_eq", hand_eq)):
            for p in ("oop", "ip"):
                t = take(key, 2)
                n = int(t[1])
                if t[0] != p or n != len(hands[p]) or len(t) - 2 != n:
                    self.err("%s %s count mismatch" % (key, p))
                dst[p] = [float(x) for x in t[2:]]

        # --- ranges and hand lists
        tr = read_test_ranges()
        for p, name in (("oop", "kSrpOopRange"), ("ip", "kSrpIpRange")):
            if tr.get(name) is not None and ranges[p] != tr[name]:
                print("  note: %s range differs from tests/test_data.hpp %s" % (p, name))
        bmask = set(board)
        ids = {}
        for p in ("oop", "ip"):
            exp = sorted(c for c in expand_range(ranges[p]) if c[0] not in bmask and c[1] not in bmask)
            exp_s = [hole_str(a, b) for a, b in exp]
            if exp_s != hands[p]:
                self.err("hands %s differ from our range expansion (%d vs %d)" % (p, len(hands[p]), len(exp_s)))
            ids[p] = [tuple(sorted(parse_cards(h))) for h in hands[p]]
        bench = read_bench_hands()
        srp = ranges["oop"] == tr.get("kSrpOopRange") and ranges["ip"] == tr.get("kSrpIpRange")
        if bench and srp and board_s.startswith("QsJh2h"):
            extra = set(board[3:])
            for p in ("oop", "ip"):
                want = [h for h in bench[p] if not (set(parse_cards(h)) & extra)]
                if want != hands[p]:
                    self.err("hands %s disagree with bench/data/srp_btn_bb_QsJh2h.txt" % p)

        # --- values
        opp = {"oop": "ip", "ip": "oop"}
        nw = {}
        for p in ("oop", "ip"):
            q = opp[p]
            # weights are all 1 (unweighted ranges): nw_i = number of compatible opponent combos
            card_cnt = [0] * 52
            for a, b in ids[q]:
                card_cnt[a] += 1
                card_cnt[b] += 1
            qset = set(ids[q])
            nw[p] = [len(ids[q]) - card_cnt[a] - card_cnt[b] + (1 if (a, b) in qset else 0) for a, b in ids[p]]
        avg = {}
        for p in ("oop", "ip"):
            s = sum(nw[p])
            avg[p] = sum(w * v for w, v in zip(nw[p], hand_ev[p])) / s
            if abs(avg[p] - ev[p]) > 1e-5 * pot:
                self.err("ev %s = %.6f but weighted hand_ev average = %.6f" % (p, ev[p], avg[p]))
            if any(not math.isfinite(v) for v in hand_ev[p] + hand_eq[p]):
                self.err("non-finite hand values for %s" % p)
        if not raked:
            if abs(ev["oop"] + ev["ip"] - pot) > 1e-5 * pot:
                self.err("ev oop + ev ip = %.6f != pot %d" % (ev["oop"] + ev["ip"], pot))
        else:
            # Raked: the EVs sum to the pot minus the expected rake, which is at least the rake of the
            # smallest pot and at most that of the largest (pot + 2 stacks).
            lo_rake = min(pot * rake_rate, rake_cap)
            hi_rake = min((pot + 2 * stack) * rake_rate, rake_cap)
            total = ev["oop"] + ev["ip"]
            if not (pot - hi_rake - 1e-5 * pot <= total <= pot - lo_rake + 1e-5 * pot):
                self.err("raked: ev oop + ev ip = %.6f outside [pot - %.4f, pot - %.4f]" % (total, hi_rake, lo_rake))
        eqsum = sum(sum(w * v for w, v in zip(nw[p], hand_eq[p])) / sum(nw[p]) for p in ("oop", "ip"))
        if abs(eqsum - 1.0) > 1e-5:
            self.err("weighted hand_eq averages sum to %.7f, not 1" % eqsum)
        eq_dev = None
        for p in ("oop", "ip"):
            if any(v < -1e-6 or v > 1 + 1e-6 for v in hand_eq[p]):
                self.err("hand_eq %s outside [0, 1]" % p)
            lo, hi = pot / 2 - stack, pot / 2 + stack
            if any(v < lo - 1e-3 or v > hi + 1e-3 for v in hand_ev[p]):
                self.err("hand_ev %s outside [pot/2 - stack, pot/2 + stack]" % p)
        if len(board) == 5:
            # brute-force showdown equity against the opponent's (unweighted) range
            strength = {p: [eval7(board + list(h)) for h in ids[p]] for p in ("oop", "ip")}
            eq_dev = 0.0
            for p in ("oop", "ip"):
                q = opp[p]
                for i, h in enumerate(ids[p]):
                    tot = cnt = 0
                    for j, g in enumerate(ids[q]):
                        if set(h) & set(g):
                            continue
                        a, b = strength[p][i], strength[q][j]
                        tot += 1.0 if a > b else 0.5 if a == b else 0.0
                        cnt += 1
                    want = tot / cnt if cnt else 0.0
                    eq_dev = max(eq_dev, abs(want - hand_eq[p][i]))
            if eq_dev > 1e-5:
                self.err("hand_eq deviates from brute-force river equity by up to %.3g" % eq_dev)
        if expl < 0:
            self.err("negative exploitability")
        for (i0, _), (i1, _) in zip(trace, trace[1:]):
            if i1 <= i0:
                self.err("trace iterations not increasing")
        if trace and trace[-1][0] > iters:
            self.err("trace beyond iterations")

        # --- nodes
        nodes = 0
        node_actions = {}
        max_dev = 0.0
        seen = {"-"}
        streets_seen = {}
        while peek() == "node":
            t = take("node", 3)
            path, player, k = t[0], int(t[1]), int(t[2])
            actions = t[3:]
            if len(actions) != k or k < 1:
                self.err("node %s: action count" % path)
            parts = [] if path == "-" else path.split("/")
            if parts:
                # parent decision node: drop the last action; after a dealt card, also drop the
                # action that closed the previous street (chance nodes have no node line)
                drop = 2 if parts[-1].startswith("D") else 1
                if len(parts) >= 2 and parts[-1].startswith("D") and parts[-2].startswith("D"):
                    self.err("node %s: two consecutive dealt cards" % path)
                parent = "/".join(parts[:-drop]) or "-"
                if parent not in seen:
                    self.err("node %s: parent %s not seen before (not preorder)" % (path, parent))
            seen.add(path)
            for a in actions:
                if not re.fullmatch(r"F|X|C|[BRA]\d+", a):
                    self.err("node %s: bad action token %s" % (path, a))
            try:
                to_act, _, _, _, _ = replay(path, stack)
                if to_act != player:
                    self.err("node %s: player %d, but replaying the path gives %d" % (path, player, to_act))
                for a in actions:
                    replay(path + "/" + a if path != "-" else a, stack)
            except ValueError as e:
                self.err("node %s: %s" % (path, e))
            node_actions[path] = actions
            dealt = [card_id(x[1:]) for x in path.split("/") if x.startswith("D")]
            nb = len(board) + len(dealt)
            streets_seen[nb] = streets_seen.get(nb, 0) + 1
            node_board = bmask | set(dealt)
            vals = [float(x) for x in take("strat", 1)]
            pl = "oop" if player == 0 else "ip"
            n = len(hands[pl])
            if len(vals) != k * n:
                self.err("node %s: strat length %d != %d*%d" % (path, len(vals), k, n))
                continue
            for i, (a, b) in enumerate(ids[pl]):
                if a in node_board or b in node_board:
                    continue
                col = [vals[j * n + i] for j in range(k)]
                if any(v < -1e-6 or v > 1 + 1e-6 for v in col):
                    self.err("node %s hand %s: strategy out of [0,1]" % (path, hands[pl][i]))
                max_dev = max(max_dev, abs(sum(col) - 1.0))
            nodes += 1
        if max_dev > 1e-5:
            self.err("strategy sums deviate from 1 by up to %.3g" % max_dev)
        if node_actions:
            self.check_complete(node_actions, board, stack)
        take("end", 0)
        if pos != len(toks):
            self.err("trailing lines after end")

        size = os.path.getsize(self.path)
        if eq_dev is not None:
            print("  max |hand_eq - brute-force river equity| %.2g" % eq_dev)
        print("%s: spot %s board %s pot %d stack %d | hands %d/%d | iterations %d | exploitability %.6g chips (%.5f%% pot)"
              % (self.path, spot, board_s, pot, stack, len(hands["oop"]), len(hands["ip"]), iters, expl, 100 * expl / pot))
        print("  ev oop %.6f ip %.6f (weighted hand_ev: %.6f / %.6f) | eq avg sum %.7f | trace points %d | thresholds %s"
              % (ev["oop"], ev["ip"], avg["oop"], avg["ip"], eqsum, len(trace), thr))
        if nodes:
            per = ", ".join("%d-card board: %d" % (b, c) for b, c in sorted(streets_seen.items()))
            print("  decision nodes %d (%s) | max |sum(strategy) - 1| over unblocked hands %.2g" % (nodes, per, max_dev))
        print("  size %d bytes" % size)
        return not self.errors


    def check_complete(self, node_actions, board, stack):
        """Every child that does not end the hand must be a node line (directly, or after every
        possible dealt card), and every node line must be such a child of the root's subtree."""
        expected = {"-"}
        missing = 0
        for path, actions in node_actions.items():
            for a in actions:
                if a == "F":
                    continue
                child = a if path == "-" else path + "/" + a
                try:
                    to_act, bets, committed, dealt, _ = replay(child, stack)
                except ValueError:
                    continue  # reported at the node
                closes = a == "C" or (a == "X" and to_act == 0)  # X by IP closes; X by OOP passes
                if not closes:
                    kids = [child]
                elif committed + bets[0] >= stack or len(board) + dealt == 5:
                    kids = []  # all-in runout or showdown: no further decisions
                else:
                    used = set(board) | {card_id(t[1:]) for t in child.split("/") if t.startswith("D")}
                    kids = [child + "/D" + card_str(c) for c in range(52) if c not in used]
                for k in kids:
                    expected.add(k)
                    if k not in node_actions:
                        missing += 1
                        if missing <= 5:
                            self.err("node %s missing" % k)
        extra = [p for p in node_actions if p not in expected]
        if missing:
            self.err("%d expected node lines missing" % missing)
        if extra:
            self.err("%d unexpected node lines, e.g. %s" % (len(extra), extra[0]))


def main():
    ok = True
    for path in sys.argv[1:]:
        c = Checker(path)
        try:
            good = c.run()
        except (ValueError, IndexError, KeyError) as e:
            c.err(str(e))
            good = False
        for e in c.errors:
            print("  ERROR: " + e)
        print("  " + ("OK" if good else "FAILED"))
        ok = ok and good
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
