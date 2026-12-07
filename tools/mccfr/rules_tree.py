#!/usr/bin/env python3
"""Reference interpreter of the gs.spot/2 preflop rule layer (docs/design/spot_v2.md section 5).

This is the executable form of the rule semantics, written for clarity, not speed. It enumerates the public
preflop tree of a preflop-rooted gs.spot/2 document (tree.kind "rules") and is the oracle for:

  * the tree-count goldens of docs/design/preflop_scope.md section 2.3 (tests/fixtures/mccfr/tree_counts.json),
    which MC3's rule compiler and the nlhe_mccfr_stub must reproduce;
  * the preflop node-path vectors (tests/fixtures/path/pushfold_N*.json, gs.pathvectors/2).

Usage:
  rules_tree.py --check  tests/fixtures/mccfr/tree_counts.json     every golden case (CTest gpusolver_mccfr_tree_counts)
  rules_tree.py --counts spot.json                                  counts of one spot (JSON on stdout)
  rules_tree.py --paths  spot.json [--name NAME]                    gs.pathvectors/2 document on stdout
  rules_tree.py --spot   tests/fixtures/mccfr/tree_counts.json CASE the gs.spot/2 document of a golden case
  rules_tree.py --case-paths tests/fixtures/mccfr/tree_counts.json CASE   gs.pathvectors/2 of a golden case
  rules_tree.py --check-paths DIR tests/fixtures/mccfr/tree_counts.json   DIR/<case>.json are up to date

Standard library only. Chips are integers (spot chip units).
"""
import json
import math
import pathlib
import sys

ACTIONS = ("fold", "check", "call", "raise", "allin")
FACING = ("unopened", "limp", "raise", "allin")


# ---------------------------------------------------------------------------------------------------------
# Seats and positions (spot_v2.md section 3)
# ---------------------------------------------------------------------------------------------------------
def position_names(n):
    """Canonical position names in seat order (postflop action order; the button is the last seat).

    HU: [BB, SB] (the SB is the button; "BTN" is an alias of the SB in rules). N >= 3: SB, BB, then the
    non-blind seats from early to late, the button last.
    """
    if n == 2:
        return ["BB", "SB"]
    m = n - 2
    tail = ["HJ", "CO", "BTN"]
    if m <= 3:
        early = tail[3 - m:]
    elif m == 4:
        early = ["UTG"] + tail
    else:
        early = ["UTG"] + ["UTG+%d" % i for i in range(1, m - 4)] + ["LJ"] + tail
    return ["SB", "BB"] + early


def blind_seats(n):
    """(sb_seat, bb_seat) as seat indices."""
    return (1, 0) if n == 2 else (0, 1)


# ---------------------------------------------------------------------------------------------------------
# Size expressions (spot_v2.md section 5.4)
# ---------------------------------------------------------------------------------------------------------
def parse_size(expr):
    """'2.5bb' | '3x' | '250c', with an optional '+<k>bb/caller' suffix -> (kind, value, per_caller_bb)."""
    e = expr.strip()
    per_caller = 0.0
    if "+" in e:
        e, suffix = e.split("+", 1)
        if not suffix.endswith("bb/caller"):
            raise ValueError("bad size suffix: " + expr)
        per_caller = float(suffix[: -len("bb/caller")])
    if e.endswith("bb"):
        return ("bb", float(e[:-2]), per_caller)
    if e.endswith("x"):
        return ("x", float(e[:-1]), per_caller)
    if e.endswith("c"):
        return ("c", float(e[:-1]), per_caller)
    raise ValueError("bad size: " + expr)


def round_chips(x, unit):
    """Nearest multiple of the chip unit, halves up."""
    return int(math.floor(x / unit + 0.5)) * unit


# ---------------------------------------------------------------------------------------------------------
# Game state
# ---------------------------------------------------------------------------------------------------------
class Spot:
    def __init__(self, doc):
        if doc.get("schema") != "gs.spot/2":
            raise ValueError("not a gs.spot/2 document")
        if doc["start"]["street"] != "preflop":
            raise ValueError("the rule interpreter needs a preflop-rooted spot")
        tree = doc["tree"]
        if tree.get("kind") != "rules":
            raise ValueError("tree.kind must be rules")
        g = doc["game"]
        self.unit = g.get("chip_unit", 1)
        self.bb = g["bb"]
        self.sb = g.get("sb", self.bb // 2)
        ante = g.get("ante", {"mode": "none"})
        self.ante_mode = ante.get("mode", "none")
        self.ante = ante.get("amount", 0) if self.ante_mode != "none" else 0
        self.seats = doc["seats"]
        self.n = len(self.seats)
        if not 2 <= self.n <= 10:
            raise ValueError("2..10 seats")
        self.ids = [s["id"] for s in self.seats]
        self.positions = position_names(self.n)
        self.start_stack = [s["stack"] for s in self.seats]  # before blinds and antes
        self.max_post = tree.get("max_postflop_players", 2)
        self.rules = tree.get("preflop", [])
        self.sb_seat, self.bb_seat = blind_seats(self.n)

    def initial_state(self):
        n = self.n
        dead = [0] * n  # antes: dead money, not street commitment
        behind = list(self.start_stack)
        if self.ante_mode == "each":
            for s in range(n):
                dead[s] = min(self.ante, behind[s])
                behind[s] -= dead[s]
        elif self.ante_mode == "bb":
            # The BB posts the ante first (a short BB: the ante before the blind).
            dead[self.bb_seat] = min(self.ante, behind[self.bb_seat])
            behind[self.bb_seat] -= dead[self.bb_seat]
        commit = [0] * n
        for seat, amt in ((self.sb_seat, self.sb), (self.bb_seat, self.bb)):
            c = min(amt, behind[seat])
            commit[seat] += c
            behind[seat] -= c
        st = State()
        st.n = n
        st.dead = dead
        st.commit = commit
        st.behind = behind
        st.folded = [False] * n
        st.vol = [False] * n          # entered voluntarily (limp, call, raise, BB check)
        st.acted = [False] * n        # acted since the last raise of the current bet
        st.can_raise = [True] * n     # betting is open for the seat (not facing only incomplete raises)
        st.level = 0
        st.current_bet = max(commit)
        st.min_raise_inc = self.bb
        st.last_aggressor = -1
        st.callers = 0                # callers of the current bet level (limpers at level 0)
        st.limpers = 0
        st.allin_bet = False          # the current bet was set by an all-in
        st.to_act = (self.bb_seat + 1) % n
        st.path = []
        return st


class State:
    def copy(self):
        s = State()
        s.__dict__ = {k: (list(v) if isinstance(v, list) else v) for k, v in self.__dict__.items()}
        return s

    def live(self):
        return [q for q in range(self.n) if not self.folded[q]]

    def in_pot(self):
        return sum(1 for q in range(self.n) if not self.folded[q] and self.vol[q])

    def pot(self):
        return sum(self.commit) + sum(self.dead)


def eff_allin(spot, st, p):
    """Street bet-to of the actor's effective all-in: min(own total, largest other live total)."""
    own = st.commit[p] + st.behind[p]
    other = max(st.commit[q] + st.behind[q] for q in st.live() if q != p)
    return min(own, other)


def facing_of(st):
    if st.allin_bet:
        return "allin"
    if st.level >= 1:
        return "raise"
    return "limp" if st.limpers > 0 else "unopened"


def matches(spot, st, p, when):
    if not when:
        return True
    lvl = st.level
    if "level" in when and lvl != when["level"]:
        return False
    if "level_gte" in when and lvl < when["level_gte"]:
        return False
    if "level_lte" in when and lvl > when["level_lte"]:
        return False
    if "facing" in when:
        f = when["facing"]
        if facing_of(st) not in (f if isinstance(f, list) else [f]):
            return False
    if "position" in when:
        names = {spot.positions[p]}
        if spot.n == 2 and p == spot.sb_seat:
            names.add("BTN")
        if not names & set(when["position"]):
            return False
    if "seat" in when and spot.ids[p] not in when["seat"]:
        return False
    if "ip_vs_aggressor" in when:
        if st.last_aggressor < 0:
            return False
        if (p > st.last_aggressor) != when["ip_vs_aggressor"]:
            return False
    after = st.in_pot() + (0 if st.vol[p] else 1)
    if "in_pot_after_gte" in when and after < when["in_pot_after_gte"]:
        return False
    if "in_pot_after_lte" in when and after > when["in_pot_after_lte"]:
        return False
    if "limpers_gte" in when and st.limpers < when["limpers_gte"]:
        return False
    if "callers_gte" in when and st.callers < when["callers_gte"]:
        return False
    eff_bb = min(spot.start_stack[p], max(spot.start_stack[q] for q in st.live() if q != p)) / spot.bb
    if "eff_bb_lte" in when and eff_bb > when["eff_bb_lte"]:
        return False
    if "eff_bb_gte" in when and eff_bb < when["eff_bb_gte"]:
        return False
    return True


def legal_actions(spot, st, p):
    """[(token, kind, street_to)] in canonical action order: fold, check, call, raises ascending, all-in."""
    to_call = st.current_bet - st.commit[p]
    allin_to = eff_allin(spot, st, p)
    after = st.in_pot() + (0 if st.vol[p] else 1)
    capped = after > spot.max_post
    if capped:
        allow, sizes = {"fold", "check", "allin"}, []
    else:
        allow, sizes = {"fold", "check", "call"}, []  # no matching rule: passive options only
        for r in spot.rules:
            if matches(spot, st, p, r.get("when")):
                allow, sizes = set(r["allow"]), list(r.get("raise", []))
                break
    acts = []
    if "fold" in allow and to_call > 0:
        acts.append(("F", "fold", st.commit[p]))
    if "check" in allow and to_call == 0:
        acts.append(("X", "check", st.commit[p]))
    # A call, or an all-in that does not exceed the current bet (the all-in *is* the call).
    # When betting is not reopened for the actor (only incomplete raises since it acted), an allowed all-in
    # degrades to the call as well.
    call_ok = to_call > 0 and ("call" in allow or ("allin" in allow and (allin_to <= st.current_bet or
                                                                        not st.can_raise[p])))
    if call_ok and capped and st.commit[p] + st.behind[p] > st.current_bet:
        # Under the cap a call that leaves the caller with chips behind is legal only if afterwards no other
        # live seat has chips behind (else a short all-in would let two deep stacks reach a multiway flop
        # through a side pot; spot_v2.md section 5.3).
        call_ok = not any(st.behind[q] > 0 for q in st.live() if q != p)
    if call_ok:
        acts.append(("C", "call", min(st.current_bet, st.commit[p] + st.behind[p])))
    raises = set()
    if "raise" in allow and st.can_raise[p] and allin_to > st.current_bet:
        min_to = st.current_bet + st.min_raise_inc
        for expr in sizes:
            kind, v, per_caller = parse_size(expr)
            if kind == "bb":
                to = v * spot.bb
            elif kind == "x":
                to = v * st.current_bet
            else:
                to = v
            to += per_caller * spot.bb * st.callers
            to = round_chips(to, spot.unit)
            to = max(to, min_to)
            if to >= allin_to:
                continue  # the all-in, if allowed, covers it
            raises.add(to)
    for to in sorted(raises):
        acts.append(("R%d" % to, "raise", to))
    if "allin" in allow and st.can_raise[p] and allin_to > st.current_bet:
        acts.append(("A%d" % allin_to, "allin", allin_to))  # may be an incomplete raise
    return acts


def apply(spot, st, p, act):
    tok, kind, to = act
    s = st.copy()
    s.path = st.path + [tok]
    if kind == "fold":
        s.folded[p] = True
    else:
        add = to - s.commit[p]
        s.commit[p] = to
        s.behind[p] -= add
        s.vol[p] = True
        if to > s.current_bet:  # a raise (sized or all-in, complete or not)
            inc = to - s.current_bet
            full = inc >= s.min_raise_inc
            for q in range(s.n):
                if q == p:
                    continue
                if full:
                    s.can_raise[q] = True
                elif s.acted[q]:
                    s.can_raise[q] = False  # an incomplete raise does not reopen betting to who already acted
                s.acted[q] = False  # everyone else has to respond
            if full:
                s.min_raise_inc = inc
            s.level += 1
            s.last_aggressor = p
            s.callers = 0
            s.current_bet = to
            s.allin_bet = s.behind[p] == 0
        elif kind == "call":
            s.callers += 1
            if s.level == 0:
                s.limpers += 1
    s.acted[p] = True
    return s


def next_actor(st):
    """Next seat to act after st.to_act - 1, or None when the betting round is closed."""
    for i in range(st.n):
        q = (st.to_act + i) % st.n
        if st.folded[q] or st.behind[q] == 0:
            continue
        if not st.acted[q] or st.commit[q] < st.current_bet:
            return q
    return None


def pot_type(level):
    return {0: "limped", 1: "srp", 2: "3bp", 3: "4bp"}.get(level, "5bp+")


class Counts:
    def __init__(self):
        self.decisions = 0
        self.actions = 0
        self.fold_terminals = 0
        self.allin_terminals = {}
        self.flop_roots = 0
        self.flop_roots_by_type = {}
        self.max_actions = 0


def walk(spot, visit=None):
    """Depth-first enumeration in action order. visit(kind, state, actor, actions) for every node."""
    counts = Counts()

    def rec(st):
        live = st.live()
        if len(live) == 1:
            counts.fold_terminals += 1
            if visit:
                visit("fold", st, -1, [])
            return
        p = next_actor(st)
        # Everyone else folded or all-in and the actor already matches: nothing left to decide.
        if p is not None:
            others_with_chips = [q for q in live if q != p and st.behind[q] > 0]
            if not others_with_chips and st.commit[p] >= st.current_bet:
                p = None
        if p is None:
            with_chips = [q for q in live if st.behind[q] > 0]
            if len(with_chips) <= 1:
                k = len(live)
                counts.allin_terminals[k] = counts.allin_terminals.get(k, 0) + 1
                if visit:
                    visit("showdown", st, -1, [])
                return
            if len(live) > spot.max_post:
                raise RuntimeError("multiway flop under the cap: " + "/".join(st.path))
            counts.flop_roots += 1
            t = pot_type(st.level)
            counts.flop_roots_by_type[t] = counts.flop_roots_by_type.get(t, 0) + 1
            if visit:
                visit("flop", st, -1, [])
            return
        acts = legal_actions(spot, st, p)
        if not acts:
            raise RuntimeError("no legal action at " + ("/".join(st.path) or "-"))
        counts.decisions += 1
        counts.actions += len(acts)
        counts.max_actions = max(counts.max_actions, len(acts))
        if visit:
            visit("decision", st, p, acts)
        for a in acts:
            s = apply(spot, st, p, a)
            s.to_act = (p + 1) % st.n
            rec(s)

    sys.setrecursionlimit(100000)
    rec(spot.initial_state())
    return counts


def counts_json(c):
    return {
        "decision_nodes": c.decisions,
        "actions": c.actions,
        "infosets": c.decisions * 169,
        "infoset_actions": c.actions * 169,
        "fold_terminals": c.fold_terminals,
        "allin_terminals": sum(c.allin_terminals.values()),
        "allin_terminals_by_players": {str(k): v for k, v in sorted(c.allin_terminals.items())},
        "flop_roots": c.flop_roots,
        "flop_roots_by_pot_type": dict(sorted(c.flop_roots_by_type.items())),
        "max_actions": c.max_actions,
    }


# ---------------------------------------------------------------------------------------------------------
# Golden cases
# ---------------------------------------------------------------------------------------------------------
def case_spot(golden, case):
    """The gs.spot/2 document of a golden case: seats named by position, the profile's tree; equal stacks
    (`stack_bb`) unless the case lists `stacks_bb` in seat order."""
    prof = golden["profiles"][case["profile"]]
    n = case["seats"]
    bb = golden["game"]["bb"]
    names = position_names(n)
    stacks_bb = case.get("stacks_bb") or [case["stack_bb"]] * n
    seats = [{"id": names[i], "stack": int(round(stacks_bb[i] * bb))} for i in range(n)]
    game = json.loads(json.dumps(golden["game"]))
    if "ante_bb" in case:
        game["ante"] = {"mode": case.get("ante_mode", "each"), "amount": int(round(case["ante_bb"] * bb))}
    return {
        "schema": "gs.spot/2",
        "game": game,
        "seats": seats,
        "start": {"street": "preflop"},
        "tree": prof["tree"],
    }


def check(golden_file):
    golden = json.loads(pathlib.Path(golden_file).read_text())
    bad = 0
    for case in golden["cases"]:
        got = counts_json(walk(Spot(case_spot(golden, case))))
        exp = case["expect"]
        diff = {k: (v, got.get(k)) for k, v in exp.items() if got.get(k) != v}
        status = "ok" if not diff else "MISMATCH %s" % diff
        print("%-28s %s" % (case["name"], status))
        bad += bool(diff)
    print("%d cases, %d mismatches" % (len(golden["cases"]), bad))
    return 1 if bad else 0


# ---------------------------------------------------------------------------------------------------------
# Path vectors (gs.pathvectors/2; node_paths.md section 8)
# ---------------------------------------------------------------------------------------------------------
def path_vectors(spot, name):
    out = []
    kinds = {"decision": "N", "fold": "F", "showdown": "S", "flop": "D"}

    def visit(kind, st, actor, acts):
        v = {
            "path": "/".join(st.path) if st.path else "-",
            "kind": kinds[kind],
            "pot": st.pot(),
            "committed": [st.commit[q] + st.dead[q] for q in range(st.n)],
            "stacks": list(st.behind),
            "live": [0 if f else 1 for f in st.folded],
        }
        if kind == "decision":
            v["actor"] = actor
            v["actions"] = [a[0] for a in acts]
        if kind == "flop":
            v["pot_type"] = pot_type(st.level)
        out.append(v)

    walk(spot, visit)
    return {"schema": "gs.pathvectors/2", "name": name, "seats": spot.ids, "positions": spot.positions,
            "nodes": out}


def vectors_text(golden_file, case_name):
    """One node per line, so diffs stay readable."""
    golden = json.loads(pathlib.Path(golden_file).read_text())
    case = next(c for c in golden["cases"] if c["name"] == case_name)
    pv = path_vectors(Spot(case_spot(golden, case)), case_name)
    head = {k: v for k, v in pv.items() if k != "nodes"}
    head["spot"] = case_spot(golden, case)
    lines = [json.dumps(n, separators=(",", ":")) for n in pv["nodes"]]
    text = json.dumps(head, separators=(",", ":"))[:-1] + ',"nodes":[\n' + ",\n".join(lines) + "\n]}\n"
    return text


def main(argv):
    if len(argv) >= 2 and argv[0] == "--check":
        return check(argv[1])
    if len(argv) >= 2 and argv[0] == "--counts":
        doc = json.loads(pathlib.Path(argv[1]).read_text())
        print(json.dumps(counts_json(walk(Spot(doc))), indent=1))
        return 0
    if len(argv) >= 2 and argv[0] == "--paths":
        doc = json.loads(pathlib.Path(argv[1]).read_text())
        name = argv[3] if len(argv) >= 4 and argv[2] == "--name" else pathlib.Path(argv[1]).stem
        print(json.dumps(path_vectors(Spot(doc), name), separators=(",", ":")))
        return 0
    if len(argv) >= 3 and argv[0] in ("--case-paths", "--check-paths"):
        if argv[0] == "--case-paths":
            print(vectors_text(argv[1], argv[2]), end="")
            return 0
        bad = 0
        for f in sorted(pathlib.Path(argv[1]).glob("*.json")):
            doc = json.loads(f.read_text())
            if doc.get("schema") != "gs.pathvectors/2":
                continue
            ok = f.read_text() == vectors_text(argv[2], doc["name"])
            print("%-28s %s" % (f.name, "ok" if ok else "STALE (regenerate with --case-paths)"))
            bad += not ok
        return 1 if bad else 0
    if len(argv) >= 3 and argv[0] == "--spot":
        golden = json.loads(pathlib.Path(argv[1]).read_text())
        case = next(c for c in golden["cases"] if c["name"] == argv[2])
        print(json.dumps(case_spot(golden, case), indent=1))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
