#!/usr/bin/env python3
"""Reference interpreter of the gs.spot/2 preflop rule layer (docs/design/spot_v2.md section 5).

This is the executable form of the rule semantics, written for clarity, not speed. It enumerates the public
preflop tree of a preflop-rooted gs.spot/2 document (tree.kind "rules") and is the oracle for:

  * the tree-count goldens of docs/design/preflop_scope.md section 2.3 (tests/fixtures/mccfr/tree_counts.json),
    which MC3's rule compiler and the nlhe_mccfr_stub must reproduce;
  * the preflop node-path vectors (tests/fixtures/path/preflop/*.json, gs.pathvectors/2).

Usage:
  rules_tree.py --check  tests/fixtures/mccfr/tree_counts.json     every golden case (CTest gpusolver_mccfr_tree_counts)
  rules_tree.py --counts spot.json                                  counts of one spot (JSON on stdout)
  rules_tree.py --paths  spot.json [--name NAME]                    gs.pathvectors/2 document on stdout
  rules_tree.py --spot   tests/fixtures/mccfr/tree_counts.json CASE the gs.spot/2 document of a golden case
  rules_tree.py --case-paths tests/fixtures/mccfr/tree_counts.json CASE   gs.pathvectors/2 of a golden case
  rules_tree.py --check-paths DIR tests/fixtures/mccfr/tree_counts.json   DIR/<case>.json are up to date
  rules_tree.py --fuzz SEED N [--pl]                                N random profiles, stacks, blinds and antes: no
                                                                    multiway flop, no empty decision (section 5.5) and,
                                                                    without open_limps, no limp but the SB's completion;
                                                                    tree.capped_raises "rules" in half the spots (MC20a);
                                                                    --pl: every spot pot-limit (no raise or all-in
                                                                    above the pot-limit maximum)

Standard library only. Chips are integers (spot chip units).
"""
import json
import math
import pathlib
import random
import re
import sys

ACTIONS = ("fold", "check", "call", "raise", "allin")  # "max" (PL3r) is the same action as "allin"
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
    """'2.5bb' | '3x' | '250c', with an optional '+<k>bb/caller' suffix -> (kind, value, per_caller_bb).
    Every number must be positive (the schema's pattern; the C++ stub agrees)."""
    e = expr.strip()
    per_caller = 0.0
    if "+" in e:
        e, suffix = e.split("+", 1)
        if not suffix.endswith("bb/caller"):
            raise ValueError("bad size suffix: " + expr)
        per_caller = float(suffix[: -len("bb/caller")])
        if not per_caller > 0:
            raise ValueError("bad size: " + expr)
    for unit, kind in (("bb", "bb"), ("x", "x"), ("c", "c")):
        if e.endswith(unit):
            v = float(e[: -len(unit)])
            if not v > 0:
                raise ValueError("bad size: " + expr)
            return (kind, v, per_caller)
    raise ValueError("bad size: " + expr)


def round_chips(x, unit):
    """Nearest multiple of the chip unit, halves up."""
    return int(math.floor(x / unit + 0.5)) * unit


# ---------------------------------------------------------------------------------------------------------
# Tree edits (MC21a; spot_v2.md section 5.9, node_paths.md section 9, docs/design/mc21.md)
# ---------------------------------------------------------------------------------------------------------
MAX_EDITS = 1024
MAX_RAISE_SIZES = 8
EDIT_OPS = ("set_menu", "add_size", "remove_action")
SEAT_ID = re.compile(r"[A-Za-z][A-Za-z0-9_+]{0,15}")
RANKED = re.compile(r"R([1-9])of([2-9])")
CHIPS = re.compile(r"([RA])(0|[1-9][0-9]{0,14})")


class Step:
    """One step of an edit selector: [seat:] F | X | C | A | R | R<k>of<n>, or (input only) a C4 chip step
    R<to> / A<to>. kind is the C4 letter; plain R is rank 1 of count 1."""

    def __init__(self, seat, kind, rank=0, count=0, chips=None):
        self.seat, self.kind, self.rank, self.count, self.chips = seat, kind, rank, count, chips

    def matches(self, actor_id, kind, to, rank, nraise):
        if self.seat is not None and self.seat != actor_id:
            return False
        if self.kind != kind:
            return False
        if self.chips is not None:
            return self.chips == to
        if kind == "R":
            return nraise == self.count and rank == self.rank
        return True

    def text(self):
        t = (self.seat + ":") if self.seat is not None else ""
        if self.chips is not None:
            return t + "%s%d" % (self.kind, self.chips)
        if self.kind == "R" and self.count > 1:
            return t + "R%dof%d" % (self.rank, self.count)
        return t + self.kind


def parse_step(text, seat_ok=True):
    seat = None
    tok = text
    if ":" in text:
        seat, tok = text.split(":", 1)
        if not seat_ok or not SEAT_ID.fullmatch(seat):
            raise ValueError("bad selector step %r" % text)
    if tok in ("F", "X", "C", "A"):
        return Step(seat, tok)
    if tok == "R":
        return Step(seat, "R", 1, 1)
    m = RANKED.fullmatch(tok)
    if m:
        k, n = int(m.group(1)), int(m.group(2))
        if k > n:
            raise ValueError("bad selector step %r: rank above the count" % text)
        return Step(seat, "R", k, n)
    m = CHIPS.fullmatch(tok)
    if m and seat_ok:
        return Step(seat, m.group(1), chips=int(m.group(2)))
    raise ValueError("bad selector step %r" % text)


def parse_selector(text):
    """'-' (the first decision) or steps joined by '/': [] or [Step]."""
    if not isinstance(text, str):
        raise ValueError("`at` must be a string")
    if text == "-":
        return []
    return [parse_step(t) for t in text.split("/")]


class Edit:
    """A parsed tree.edits entry. allow: normalized kinds ("max" -> "allin"), allow_raw the tokens as written."""

    def __init__(self, doc):
        if not isinstance(doc, dict):
            raise ValueError("an edit must be an object")
        self.op = doc.get("op")
        if self.op not in EDIT_OPS:
            raise ValueError("unknown edit op %r" % (self.op,))
        members = {"set_menu": {"allow", "raise"}, "add_size": {"size"}, "remove_action": {"action"}}[self.op]
        for k in doc:
            if k not in members | {"op", "at", "when", "note", "hint"}:
                raise ValueError("edit member %r is not one of op %s" % (k, self.op))
        self.at = parse_selector(doc["at"]) if "at" in doc else None
        self.when = doc.get("when")
        if self.when is not None and not isinstance(self.when, dict):
            raise ValueError("`when` must be an object")
        if self.at is None and self.when is None:
            raise ValueError("an edit needs `at`, `when` or both")
        self.pattern = self.when is not None
        self.allow_raw = doc.get("allow")
        self.allow = None if self.allow_raw is None else ["allin" if a == "max" else a for a in self.allow_raw]
        self.raise_ = doc.get("raise")
        self.size = doc.get("size")
        self.action = None
        if self.op == "set_menu":
            if self.allow is None and self.raise_ is None:
                raise ValueError("set_menu needs `allow` or `raise`")
            if self.allow is not None and (not self.allow or any(a not in ACTIONS for a in self.allow)):
                raise ValueError("bad allow %r" % (self.allow_raw,))
            if self.raise_ is not None:
                if len(self.raise_) > MAX_RAISE_SIZES:
                    raise ValueError("at most 8 sizes")
                for z in self.raise_:
                    parse_size(z)
        elif self.op == "add_size":
            parse_size(self.size)
        else:
            self.action = parse_step(doc.get("action", ""), seat_ok=False)
            if self.pattern and self.action.kind == "R":
                raise ValueError("a pattern edit removes kinds only (F, X, C, A)")

    def raise_remove(self):
        return self.op == "remove_action" and self.action.kind == "R"


def apply_menu_op(spot, e, i, menu, report):
    """Steps 2-3 of the menu pipeline: one set_menu, add_size or kind remove (spot_v2.md section 5.9)."""
    if e.op == "set_menu":
        if e.allow is not None:
            menu.allow = set(e.allow)
            menu.allow_src = i
        if e.raise_ is not None:
            menu.sizes = [(z, ("edit", i, j)) for j, z in enumerate(e.raise_)]
            if e.raise_:
                menu.allow.add("raise")
    elif e.op == "add_size":
        z = parse_size(e.size)
        if all(parse_size(x) != z for x, _ in menu.sizes):
            if len(menu.sizes) >= MAX_RAISE_SIZES:
                report.error(i, "/size", "more than 8 raise sizes")
                return
            menu.sizes.append((e.size, ("edit", i, 0)))
        menu.allow.add("raise")
    else:  # a kind remove; raise removes act on the built list (step 5)
        k = {"F": "fold", "X": "check", "C": "call", "A": "allin"}[e.action.kind]
        menu.allow.discard(k)


class EditReport:
    """Per edit: decisions it applied at, decisions it changed, stale step, errors; the edit diagnostics as
    (severity, pointer) with the aggregation of spot_v2.md section 5.9 (one per edit and condition)."""

    def __init__(self, n):
        self.matched = [0] * n
        self.changed = [0] * n
        self.fail_step = [-1] * n      # the selector step that does not resolve
        self.not_decision = [False] * n  # `at` resolves to a terminal or a flop root
        self.target = [None] * n       # node edits: the C4 path of the node
        self.action_stale = [False] * n
        self.errors = {}               # edit -> pointer suffix (an error found while building)
        self.notes = {}                # (edit, pointer suffix, code) -> severity

    def error(self, i, ptr, message):
        self.errors.setdefault(i, ptr)

    def note(self, i, ptr, code, severity):
        self.notes.setdefault((i, ptr, code), severity)

    def finish(self, spot):
        """[(status, decisions, changed, step)] per edit and [(severity, pointer)] diagnostics."""
        statuses, diags = [], []
        for i, e in enumerate(spot.edits):
            base = "/tree/edits/%d" % i
            if i in self.errors:
                st, step = "error", -1
                diags.append(("error", base + self.errors[i]))
            elif e.at is not None and (self.fail_step[i] >= 0 or self.not_decision[i]):
                st, step = "stale", self.fail_step[i] if self.fail_step[i] >= 0 else len(e.at)
                diags.append(("error", base + "/at"))
            elif self.action_stale[i]:
                st, step = "stale", -1
                diags.append(("error", base + "/action"))
            elif e.pattern and self.matched[i] == 0:
                st, step = "unmatched", -1
                diags.append(("warning", base))
            elif self.changed[i] == 0:
                st, step = "no_effect", -1
                diags.append(("info", base))
            else:
                st, step = "applied", -1
            statuses.append([st, self.matched[i], self.changed[i], step])
        for (i, ptr, code), sev in sorted(self.notes.items()):
            diags.append((sev, "/tree/edits/%d%s" % (i, ptr)))
        return statuses, sorted(diags)


def limp_refused(spot, st, p, to):
    """Rule 4a refuses this passive action (open limps off, not the SB completing when folded to)."""
    return not spot.open_limps and is_limp(spot, st, p, to) and not folded_to_sb(spot, st, p)


def edited_actions(spot, st, p, capped, patterns, node_edits, report, path):
    """The menu pipeline of spot_v2.md section 5.9 at one decision: the base, pattern edits, node menu ops (list
    order), the actions (rules 1, 4-7, section 5.4), node raise removes. Records statuses and diagnostics.
    Returns (actions, the base's actions, edits applied in order, per action its sources)."""
    menu, _rule = base_menu(spot, st, p, capped)
    acts = build_actions(spot, st, p, menu, capped)
    base = acts
    ops = list(patterns) + [i for i in node_edits if not spot.edits[i].raise_remove()]
    removes = [i for i in node_edits if spot.edits[i].raise_remove()]
    applied = []
    for i in ops:
        apply_menu_op(spot, spot.edits[i], i, menu, report)
        new = build_actions(spot, st, p, menu, capped)
        report.matched[i] += 1
        report.changed[i] += new != acts
        applied.append(i)
        acts = new
    outcomes = []
    acts = build_actions(spot, st, p, menu, capped, outcomes)
    raises = [a for a in acts if a[1] == "raise"]
    gone = set()
    for i in removes:
        report.matched[i] += 1
        applied.append(i)
        a = spot.edits[i].action
        if len(raises) == a.count:
            gone.add(raises[a.rank - 1][2])
            report.changed[i] += 1
        else:
            report.action_stale[i] = True
    final = [a for a in acts if not (a[1] == "raise" and a[2] in gone)]
    # Diagnostics: what the menu's edit asked for and the node does not offer, sizes clamped or dropped.
    to_call = st.current_bet - st.commit[p]
    allin_to = eff_allin(spot, st, p)
    kinds = {a[1] for a in acts}
    k = menu.allow_src
    if k >= 0:
        ek = spot.edits[k]
        sev = "info" if ek.pattern else "warning"
        for j, tok in enumerate(ek.allow):
            if tok not in menu.allow:
                continue
            why = None
            if tok == "fold" and to_call == 0:
                why = "nothing to fold to"
            elif tok == "call" and to_call > 0 and "call" not in kinds:
                why = "the cap" if capped else \
                    "open limps off" if limp_refused(spot, st, p, call_to(spot, st, p)) else None
            elif tok == "check" and to_call == 0 and "check" not in kinds and limp_refused(spot, st, p, st.commit[p]):
                why = "open limps off"
            elif tok == "raise" and not st.can_raise[p] and allin_to > st.current_bet:
                why = "betting is not reopened"
            if why:
                report.note(k, "/allow/%d" % j, why, sev)
    if outcomes:
        for (expr, src), (amount, cmin, cmax, dropped) in zip(menu.sizes, outcomes):
            if src[0] != "edit":
                continue
            i, j = src[1], src[2]
            ptr = "/raise/%d" % j if spot.edits[i].op == "set_menu" else "/size"
            if dropped:
                report.note(i, ptr, "dropped", "info" if "allin" in kinds else "warning")
            else:
                if cmin:
                    report.note(i, ptr, "min", "info")
                if cmax:
                    report.note(i, ptr, "plmax", "warning")
    if not final:
        last = applied[-1] if applied else None
        if last is None:
            raise TreeError("no legal action at " + path, "/tree/preflop")
        raise TreeError("no legal action at " + path + " after the tree edits", "/tree/edits/%d" % last)
    return final, base, applied


# ---------------------------------------------------------------------------------------------------------
# Game state
# ---------------------------------------------------------------------------------------------------------
HOLE_CARDS = {"nlhe": 2, "plo4": 4, "plo5": 5, "plo6": 6}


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
        self.sb = g.get("sb", self.bb // 2 // self.unit * self.unit)  # bb / 2 rounded down to the chip unit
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
        # game.variant and game.limit (plo.md section 2.1, 5), as the compiler's parser: a known variant, no more
        # seats than one deck deals (52 - 5 board cards over the hole cards: PLO5 9, PLO6 7), and the limit
        # absent = the variant's default (nlhe: nl, plo4-6: pl).
        variant = g.get("variant", "nlhe")
        hole = HOLE_CARDS.get(variant) if isinstance(variant, str) else None
        if hole is None:
            raise ValueError("unknown variant %r (nlhe, plo4, plo5, plo6)" % (variant,))
        if self.n > (52 - 5) // hole:
            raise ValueError("%s deals at most %d players from one deck" % (variant, (52 - 5) // hole))
        self.variant = variant
        self.limit = g.get("limit", "pl" if hole > 2 else "nl")
        if self.limit not in ("nl", "pl"):
            raise ValueError("game.limit must be nl or pl")
        self.max_post = tree.get("max_postflop_players", 2)
        self.open_limps = tree.get("open_limps", False)
        # MC20a: what a capped actor (rule 1) may raise. "allin" (the default): only the all-in. "rules": also
        # the raise sizes of its matching rule, when that rule allows "raise" (docs/design/mc20a.md).
        self.capped_raises = tree.get("capped_raises", "allin")
        if self.capped_raises not in ("allin", "rules"):
            raise ValueError("tree.capped_raises must be allin or rules")
        self.rules = tree.get("preflop", [])
        self.sb_seat, self.bb_seat = blind_seats(self.n)
        # MC21a: tree.edits, per-node and pattern edits over the rules (spot_v2.md section 5.9, docs/design/mc21.md).
        self.edits = [Edit(e) for e in tree.get("edits", [])]
        if len(self.edits) > MAX_EDITS:
            raise ValueError("at most %d tree edits" % MAX_EDITS)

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
        # A short blind is all-in for less, but the bet to call stays the full big blind (spot_v2.md section 5.1).
        st.current_bet = max([self.bb] + commit)
        st.min_raise_inc = self.bb
        st.last_aggressor = -1
        st.opener = -1                # MC21a: the seat that made the first raise (opener_position)
        st.callers = 0                # callers of the current bet level (limpers at level 0)
        st.limpers = 0
        st.allin_bet = False          # the current bet was set by an all-in
        st.to_act = (self.bb_seat + 1) % n
        st.path = []
        st.sel = []                   # MC21a: the node's edit selector steps (node_paths.md section 9)
        return st


class State:
    def copy(self):
        s = State()
        s.__dict__ = {k: (list(v) if isinstance(v, list) else v) for k, v in self.__dict__.items()}
        return s

    def live(self):
        return [q for q in range(self.n) if not self.folded[q]]

    def counted(self, q):
        """In the pot for the cap: live and entered voluntarily, or all-in (a blind or ante can put a seat
        all-in before it acts; it is live to the end)."""
        return not self.folded[q] and (self.vol[q] or self.behind[q] == 0)

    def in_pot(self):
        return sum(1 for q in range(self.n) if self.counted(q))

    def in_pot_after(self, p):
        return self.in_pot() + (0 if self.counted(p) else 1)

    def pot(self):
        return sum(self.commit) + sum(self.dead)


def eff_allin(spot, st, p):
    """Street bet-to of the actor's effective all-in: min(own total, largest other live total)."""
    own = st.commit[p] + st.behind[p]
    other = max(st.commit[q] + st.behind[q] for q in st.live() if q != p)
    return min(own, other)


def pot_limit_max(spot, st, p):
    """Street bet-to of the pot-limit maximum raise (plo.md section 5.1): call, then raise by the pot after the
    call: current bet + pot (every commitment and the antes) + the call. None under no-limit."""
    if spot.limit != "pl":
        return None
    return st.current_bet + st.pot() + (st.current_bet - st.commit[p])


def call_to(spot, st, p):
    """Street bet-to of a call: the current bet, or less when the actor or every other live seat has less
    (chips nobody can match are never put in)."""
    return min(st.current_bet, eff_allin(spot, st, p))


def entry_after(spot, st, p):
    """in_pot_after for a passive entry at level 0 (a limp, or a check by a blind that has matched the bet): every
    other live seat that has matched the bet and is not counted yet can still check, so it counts as in
    (spot_v2.md section 5.3, rule 4b). Normally that is the big blind; also the SB when sb = bb."""
    pending = sum(1 for q in st.live() if q != p and not st.counted(q) and st.commit[q] >= st.current_bet)
    return st.in_pot_after(p) + pending


def is_limp(spot, st, p, to):
    """A limp (spot_v2.md section 5.3, rule 4a): at level 0, a call or check by a seat other than the big blind after
    which the actor and at least one other live seat still have chips behind. An all-in call for at most the big
    blind, or a call against seats that are all in, is not a limp: it cannot lead to a flop."""
    if st.level != 0 or p == spot.bb_seat or st.behind[p] - (to - st.commit[p]) <= 0:
        return False
    return any(st.behind[q] > 0 for q in st.live() if q != p)


def folded_to_sb(spot, st, p):
    """The actor is the small blind and every seat other than the two blinds has folded."""
    return p == spot.sb_seat and all(st.folded[q] for q in range(st.n) if q not in (spot.sb_seat, spot.bb_seat))


def passive_ok(spot, st, p, to, capped):
    """May the actor call or check (street bet-to `to`)? Rules 4-6 of spot_v2.md section 5.3."""
    if not spot.open_limps and is_limp(spot, st, p, to) and not folded_to_sb(spot, st, p):
        return False  # rule 4a: without open_limps the only limp is the SB completing when folded to
    if st.level == 0 and not st.counted(p) \
            and (spot.open_limps or to == st.commit[p] or is_limp(spot, st, p, to)) \
            and entry_after(spot, st, p) > spot.max_post:
        # Rule 4b: a passive entry that, with the seats that can still check, makes too many. Without open limps
        # only limps and checks count (MC3, mc3.md section 3): an all-in call or a call nobody can follow cannot
        # open a flop itself, and whoever could open one later is held by the cap, rules 5-6 or this rule on its
        # own check. With open limps every passive entry counts (MC0's reading), so a short all-in call behind a
        # limp cannot leave the big blind with only a jam (user decision 2026-12-07, mc3.md section 6).
        return False
    if not capped:
        return True
    others = [q for q in st.live() if q != p]
    if st.commit[p] + st.behind[p] > to:
        # Rule 5: a capped call or check that leaves the actor with chips behind is legal only if no other live
        # seat with chips behind has already matched the current bet (else a short all-in would let two deep
        # stacks reach a multiway flop through a side pot). The first deep stack may call; a later one may then
        # only fold or go all-in (user decision, preflop_scope.md section 9.1 #15).
        return not any(st.behind[q] > 0 and st.commit[q] >= st.current_bet for q in others)
    # Rule 6: a capped all-in call is legal only if at most one other live seat that has already matched the
    # current bet keeps chips behind (two would close the betting into a multiway flop with a side pot; seats
    # that still owe chips are capped themselves).
    return sum(1 for q in others if st.behind[q] > 0 and st.commit[q] >= st.current_bet) <= 1


def facing_of(st):
    if st.allin_bet:
        return "allin"
    if st.level >= 1:
        return "raise"
    return "limp" if st.limpers > 0 else "unopened"


def position_in(spot, q, names):
    """Seat q's canonical position is listed (heads-up the SB also answers to BTN)."""
    own = {spot.positions[q]}
    if spot.n == 2 and q == spot.sb_seat:
        own.add("BTN")
    return bool(own & set(names))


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
    if "position" in when and not position_in(spot, p, when["position"]):
        return False
    # MC21a: the positions of the last aggressor and of the opener (the first raise); never at level 0.
    if "aggressor_position" in when and (st.last_aggressor < 0 or
                                         not position_in(spot, st.last_aggressor, when["aggressor_position"])):
        return False
    if "opener_position" in when and (st.opener < 0 or not position_in(spot, st.opener, when["opener_position"])):
        return False
    if "seat" in when and spot.ids[p] not in when["seat"]:
        return False
    if "ip_vs_aggressor" in when:
        if st.last_aggressor < 0:
            return False
        if (p > st.last_aggressor) != when["ip_vs_aggressor"]:
            return False
    after = st.in_pot_after(p)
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


class Menu:
    """The input of the action builder at one decision (spot_v2.md section 5.9): the allowed kinds, the raise sizes
    with their sources, and per allowed kind where it came from. Edits change a menu; they never build actions."""

    def __init__(self, allow, sizes):
        self.allow = set(allow)       # "fold", "check", "call", "raise", "allin"
        self.sizes = list(sizes)      # [(size text, source)]: ("rule", r, j) or ("edit", i, j)
        self.allow_src = -1           # the edit whose set_menu `allow` is the menu's (-1: the base)


RULE_CAP, RULE_DEFAULT = -2, -1


def base_menu(spot, st, p, capped):
    """Step 1 of the menu pipeline: the cap's menu (rule 1, with MC20a's sizes), else the first matching rule,
    else the default (rule 3). Returns (menu, rule index or RULE_CAP / RULE_DEFAULT)."""
    allow, sizes, rule = {"fold", "check", "call"}, [], RULE_DEFAULT  # rule 3: passive options only
    for r, x in enumerate(spot.rules):
        if matches(spot, st, p, x.get("when")):
            # "max" (the largest legal raise) and "allin" are one action kind: under no-limit the all-in,
            # under pot-limit the pot-limit maximum, an all-in only when the stack is at most that maximum.
            allow = {"allin" if a == "max" else a for a in x["allow"]}
            sizes = [(e, ("rule", r, j)) for j, e in enumerate(x.get("raise", []))]
            rule = r
            break
    if capped:
        # Rule 1: fold, check or all-in. With capped_raises "rules" (MC20a) also the raise sizes of the matching
        # rule: a raise never closes the round, so it cannot make a multiway flop; the calls stay capped.
        if spot.capped_raises == "rules" and "raise" in allow:
            allow = {"fold", "check", "allin", "raise"}
        else:
            allow, sizes, rule = {"fold", "check", "allin"}, [], RULE_CAP
    return Menu(allow, sizes), rule


def build_actions(spot, st, p, menu, capped, outcomes=None):
    """[(token, kind, street_to)] in canonical action order (fold, check, call, raises ascending, all-in) from a
    menu: rules 1 and 4-7 and the sizes of section 5.4. `outcomes`, when given, receives per menu size
    (amount or None, clamped_min, clamped_max, dropped); evaluated sizes only."""
    to_call = st.current_bet - st.commit[p]
    allin_to = eff_allin(spot, st, p)
    allow = set(menu.allow)
    if capped:
        allow.discard("call")  # rule 1: a capped seat never calls by its menu (an edit cannot give it one)
    fold_ok = "fold" in allow and to_call > 0
    check_ok = "check" in allow and to_call == 0
    # A call, or an all-in that does not exceed the current bet (the all-in *is* the call).
    # When betting is not reopened for the actor (only incomplete raises since it acted), an allowed all-in
    # degrades to the call as well.
    call_ok = to_call > 0 and ("call" in allow or ("allin" in allow and (allin_to <= st.current_bet or
                                                                        not st.can_raise[p])))
    allin_ok = "allin" in allow and st.can_raise[p] and allin_to > st.current_bet
    to = call_to(spot, st, p)
    pmax = pot_limit_max(spot, st, p)
    # Rules 4-6 remove a passive action; the actor keeps the cap's options: fold facing a bet, else the all-in.
    if check_ok and not passive_ok(spot, st, p, st.commit[p], capped):
        check_ok = False
        allin_ok = st.can_raise[p] and allin_to > st.current_bet
    if call_ok and not passive_ok(spot, st, p, to, capped):
        call_ok = False
        fold_ok = True
    acts = []
    if fold_ok:
        acts.append(("F", "fold", st.commit[p]))
    if check_ok:
        acts.append(("X", "check", st.commit[p]))
    if call_ok:
        acts.append(("C", "call", to))
    raises = set()
    if "raise" in allow and st.can_raise[p] and allin_to > st.current_bet:
        min_to = st.current_bet + st.min_raise_inc
        for expr, _src in menu.sizes:
            kind, v, per_caller = parse_size(expr)
            if kind == "bb":
                r = v * spot.bb
            elif kind == "x":
                r = v * st.current_bet
            else:
                r = v
            r += per_caller * spot.bb * st.callers
            rounded = round_chips(r, spot.unit)
            r = max(rounded, min_to)
            out = [None, rounded < min_to, False, False]
            if pmax is not None and pmax < allin_to:
                out[2] = rounded > pmax
                r = min(r, pmax)  # pot-limit: a size above the maximum plays as the maximum
            elif r >= allin_to:
                out[3] = True
                if outcomes is not None:
                    outcomes.append(tuple(out))
                continue  # the all-in, if allowed, covers it
            out[0] = r
            if outcomes is not None:
                outcomes.append(tuple(out))
            raises.add(r)
    if allin_ok and pmax is not None and pmax < allin_to:
        raises.add(pmax)  # pot-limit "max" below the effective all-in: a raise to the pot-limit maximum
        allin_ok = False
    for r in sorted(raises):
        acts.append(("R%d" % r, "raise", r))
    if allin_ok:
        acts.append(("A%d" % allin_to, "allin", allin_to))  # may be an incomplete raise
    return acts


def legal_actions(spot, st, p):
    """The actions of a decision without edits: the base menu (rule 1, the first matching rule, rule 3) built."""
    capped = st.in_pot_after(p) > spot.max_post
    return build_actions(spot, st, p, base_menu(spot, st, p, capped)[0], capped)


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
            if s.level == 0:
                s.opener = p
            s.level += 1
            s.last_aggressor = p
            s.callers = 0
            s.current_bet = to
            s.allin_bet = kind == "allin"  # the actor's effective all-in, even when it keeps chips behind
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


class TreeError(RuntimeError):
    """A tree the rule layer must not produce: a multiway flop root (pointer /tree, an internal error: section 5.5
    guarantees it cannot happen) or a decision without a legal action (/tree/preflop, the profile offers nothing
    legal there). check_spot reports both as diagnostics (spot_v2.md section 8), never as exceptions."""

    def __init__(self, message, pointer="/tree"):
        super().__init__(message)
        self.pointer = pointer


def diagnostic(err):
    return {"pointer": err.pointer, "severity": "error", "message": str(err)}


class Counts:
    def __init__(self):
        self.decisions = 0
        self.actions = 0
        self.fold_terminals = 0
        self.allin_terminals = {}
        self.flop_roots = 0
        self.flop_roots_by_type = {}
        self.max_actions = 0


def edge_steps(spot, p, acts):
    """Per action of a decision: (kind letter, amount, rank among the raises, raise count, selector step)."""
    nraise = sum(1 for a in acts if a[1] == "raise")
    out, k = [], 0
    for tok, kind, to in acts:
        letter = tok[0]
        if kind == "raise":
            k += 1
            step = "R" if nraise == 1 else "R%dof%d" % (k, nraise)
            out.append((letter, to, k, nraise, spot.ids[p] + ":" + step))
        else:
            out.append((letter, to, 0, nraise, spot.ids[p] + ":" + letter))
    return out


def walk(spot, visit=None):
    """Depth-first enumeration in action order. visit(kind, state, actor, actions) for every node. With tree.edits
    the returned counts carry `edit_report` (EditReport) and `statuses`, `edit_diagnostics` (its finish())."""
    counts = Counts()
    edits = spot.edits
    report = EditReport(len(edits)) if edits else None
    patterns = [i for i, e in enumerate(edits) if e.pattern and e.at is None]

    def rec(st, pending, scope):
        live = st.live()
        path = "/".join(st.path) or "-"
        # Edits whose selector ends here: node edits apply here, anchored patterns from here down.
        done = [i for i, m in pending if m == len(edits[i].at)]
        if done:
            scope = tuple(sorted(set(scope) | {i for i in done if edits[i].pattern}))
        if len(live) == 1:
            counts.fold_terminals += 1
            if visit:
                visit("fold", st, -1, [])
            ends(pending, done)
            return
        p = next_actor(st)
        # Everyone else folded or all-in and the actor already matches: nothing left to decide.
        if p is not None:
            others_with_chips = [q for q in live if q != p and st.behind[q] > 0]
            if not others_with_chips and st.commit[p] >= call_to(spot, st, p):
                p = None
        if p is None:
            ends(pending, done)
            with_chips = [q for q in live if st.behind[q] > 0]
            if len(with_chips) <= 1:
                k = len(live)
                counts.allin_terminals[k] = counts.allin_terminals.get(k, 0) + 1
                if visit:
                    visit("showdown", st, -1, [])
                return
            if len(live) > spot.max_post:
                raise TreeError("multiway flop under the cap: " + "/".join(st.path))
            counts.flop_roots += 1
            t = pot_type(st.level)
            counts.flop_roots_by_type[t] = counts.flop_roots_by_type.get(t, 0) + 1
            if visit:
                visit("flop", st, -1, [])
            return
        if edits:
            capped = st.in_pot_after(p) > spot.max_post
            here = [i for i in patterns + list(scope) if matches(spot, st, p, edits[i].when)]
            here.sort()
            node_edits = [i for i in done if not edits[i].pattern]
            for i in node_edits:
                report.target[i] = path
            acts = edited_actions(spot, st, p, capped, here, node_edits, report, path)[0]
        else:
            acts = legal_actions(spot, st, p)
            if not acts:
                raise TreeError("no legal action at " + path, "/tree/preflop")
        counts.decisions += 1
        counts.actions += len(acts)
        counts.max_actions = max(counts.max_actions, len(acts))
        if visit:
            visit("decision", st, p, acts)
        steps = edge_steps(spot, p, acts)
        moving = [(i, m) for i, m in pending if m < len(edits[i].at)]
        followed = set()
        for a, (letter, to, rank, nraise, sel) in zip(acts, steps):
            nxt = []
            for i, m in moving:
                if edits[i].at[m].matches(spot.ids[p], letter, to, rank, nraise):
                    nxt.append((i, m + 1))
                    followed.add(i)
            s = apply(spot, st, p, a)
            s.to_act = (p + 1) % st.n
            s.sel = st.sel + [sel]
            rec(s, nxt, scope)
        for i, m in moving:
            if i not in followed:
                report.fail_step[i] = m

    def ends(pending, done):
        """A terminal or flop root: selectors that end here name no decision, longer ones step past it."""
        for i in done:
            report.not_decision[i] = True
        for i, m in pending:
            if m < len(edits[i].at):
                report.fail_step[i] = m

    sys.setrecursionlimit(100000)
    rec(spot.initial_state(), [(i, 0) for i, e in enumerate(edits) if e.at is not None], ())
    if report:
        counts.edit_report = report
        counts.statuses, counts.edit_diagnostics = report.finish(spot)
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
    game.update(case.get("game", {}))  # PL3r: case-level game members, e.g. {"limit": "pl"}
    if "ante_bb" in case:
        game["ante"] = {"mode": case.get("ante_mode", "each"), "amount": int(round(case["ante_bb"] * bb))}
    tree = prof["tree"]
    if "max_postflop_players" in case:
        tree = dict(tree, max_postflop_players=case["max_postflop_players"])
    if "capped_raises" in case:  # MC20a
        tree = dict(tree, capped_raises=case["capped_raises"])
    for k in ("open_limps", "edits"):  # MC21a
        if k in case:
            tree = dict(tree, **{k: case[k]})
    return {
        "schema": "gs.spot/2",
        "game": game,
        "seats": seats,
        "start": {"street": "preflop"},
        "tree": tree,
    }


def check(golden_file):
    golden = json.loads(pathlib.Path(golden_file).read_text())
    bad = 0
    for case in golden["cases"]:
        counts = walk(Spot(case_spot(golden, case)))
        got = counts_json(counts)
        exp = case["expect"]
        diff = {k: (v, got.get(k)) for k, v in exp.items() if got.get(k) != v}
        if "expect_edits" in case and [list(x) for x in counts.statuses] != case["expect_edits"]:  # MC21a
            diff["edits"] = (case["expect_edits"], [list(x) for x in counts.statuses])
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
        if spot.edits:  # MC21a: the node's edit selector (node_paths.md section 9)
            v["selector"] = "/".join(st.sel) or "-"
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


# ---------------------------------------------------------------------------------------------------------
# Property check: rules 1 and 4-7 keep every flop root within the cap (spot_v2.md section 5.5); without open_limps
# the only limp is the SB completing when folded to (rule 4a)
# ---------------------------------------------------------------------------------------------------------
def random_spot(r):
    """A random preflop-rooted spot: 2-6 seats, stacks from 0.1bb to 200bb, sb up to bb, antes that can put a
    seat all-in, max_postflop_players 2 or 3, open_limps on or off, and random rule lists. Every rule allows fold
    and check, so an empty decision would be a semantics bug, not a profile that offers nothing."""
    acts = ["fold", "check", "call", "raise", "allin"]

    def rule():
        w = {}
        if r.random() < 0.5:
            w["level"] = r.randint(0, 3)
        if r.random() < 0.3:
            w["facing"] = r.sample(["unopened", "limp", "raise", "allin"], r.randint(1, 2))
        if r.random() < 0.2:
            w["position"] = r.sample(["SB", "BB", "BTN", "CO", "UTG", "HJ"], 2)
        if r.random() < 0.1:
            w["ip_vs_aggressor"] = r.random() < 0.5
        if r.random() < 0.1:
            w["in_pot_after_lte"] = 2
        x = {"allow": sorted(set(r.sample(acts, r.randint(1, 5))) | {"fold", "check"})}
        if w:
            x["when"] = w
        if "raise" in x["allow"]:
            x["raise"] = r.sample(["2bb", "2.5bb", "3x", "4x", "2.2x", "3x+1bb/caller", "1c"], r.randint(1, 2))
        return x

    n = r.choice([2, 3, 3, 4, 4, 5, 6])
    stacks = [0.1, 0.3, 0.5, 0.6, 0.9, 1, 1.2, 1.5, 2, 2.5, 3.5, 6, 12, 40, 100, 100, 200]
    doc = {"schema": "gs.spot/2",
           "game": {"variant": "nlhe", "chip_unit": 1, "bb": 100, "sb": r.choice([50, 50, 100, 40])},
           "seats": [{"id": "s%d" % i, "stack": int(round(r.choice(stacks) * 100))} for i in range(n)],
           "start": {"street": "preflop"},
           "tree": {"kind": "rules", "max_postflop_players": r.choice([2, 2, 3]), "open_limps": r.random() < 0.3,
                    "preflop": [rule() for _ in range(r.randint(1, 4))] + [{"allow": ["call", "check", "fold"]}]}}
    ante = r.choice([None, None, ("each", r.choice([10, 50, 100, 300])), ("bb", r.choice([50, 100, 300]))])
    if ante:
        doc["game"]["ante"] = {"mode": ante[0], "amount": ante[1]}
    return doc


def limp_violation(spot, kind, st, actor, acts):
    """Without open_limps: a limp other than the SB completing when folded to (rule 4a), or a limped flop root
    with a live seat other than the two blinds. None if the node is fine."""
    if spot.open_limps:
        return None
    if kind == "flop" and st.level == 0 and set(st.live()) != {spot.sb_seat, spot.bb_seat}:
        return "limped flop with seats %s at %s" % (st.live(), "/".join(st.path))
    if kind == "decision":
        for tok, k, to in acts:
            if k in ("call", "check") and is_limp(spot, st, actor, to) and not folded_to_sb(spot, st, actor):
                return "limp %s by seat %d at %s" % (tok, actor, "/".join(st.path) or "-")
    return None


def make_pot_limit(doc, r):
    """PL3r: the spot under pot-limit, half of its "allin" spelled "max" (the same action)."""
    doc["game"]["limit"] = "pl"
    if r.random() < 0.5:
        for rule in doc["tree"]["preflop"]:
            rule["allow"] = ["max" if a == "allin" else a for a in rule["allow"]]
    return doc


def pot_limit_violation(spot, kind, st, actor, acts):
    """Under pot-limit: a raise above the maximum, or an all-in above it (plo.md section 5.1)."""
    if spot.limit != "pl" or kind != "decision":
        return None
    pmax = pot_limit_max(spot, st, actor)
    for tok, k, to in acts:
        if k in ("raise", "allin") and to > pmax:
            return "%s above the pot-limit maximum %d at %s" % (tok, pmax, "/".join(st.path) or "-")
    return None


def capped_raise_violation(spot, kind, st, actor, acts):
    """With capped_raises "allin" (rule 1 as before MC20a): a sized raise by a capped actor (under pot-limit
    only the raise to the maximum). Either value: a multiway flop root is a TreeError of walk()."""
    if kind != "decision" or spot.capped_raises != "allin" or st.in_pot_after(actor) <= spot.max_post:
        return None
    pmax = pot_limit_max(spot, st, actor)
    for tok, k, to in acts:
        if k == "raise" and to != pmax:
            return "sized raise %s by a capped seat at %s" % (tok, "/".join(st.path) or "-")
    return None


def variant_failures():
    """The variant checks the compiler's parser makes (rules.cpp validate()): the interpreter refuses an unknown
    or non-string variant and more seats than one deck deals, and defaults the limit by variant."""
    bad = 0

    def spot(variant, seats, limit=None):
        doc = random_spot(random.Random(seats))
        doc["seats"] = [{"id": "S%d" % i, "stack": 10000} for i in range(seats)]
        doc["tree"]["preflop"] = [{"allow": ["fold", "check", "call", "max"]}]
        doc["game"]["variant"] = variant
        if limit:
            doc["game"]["limit"] = limit
        return doc

    for variant, seats, limit, want in (("nlhe", 10, None, "nl"), ("plo4", 10, None, "pl"), ("plo5", 9, None, "pl"),
                                        ("plo6", 7, None, "pl"), ("plo4", 6, "nl", "nl"), ("plo5", 10, None, None),
                                        ("plo6", 8, None, None), ("plo7", 2, None, None), ("PLO4", 2, None, None),
                                        (4, 2, None, None), (None, 2, None, None)):
        try:
            got = Spot(spot(variant, seats, limit)).limit
        except ValueError:
            got = None
        if got != want:
            bad += 1
            print("FAIL variant %r, %d seats, limit %r: got %r, want %r" % (variant, seats, limit, got, want))
    return bad


def draw_capped_raises(doc, r):
    """MC20a: tree.capped_raises "rules" in half the spots, else "allin" or absent (the same trees)."""
    k = r.random()
    if k < 0.5:
        doc["tree"]["capped_raises"] = "rules"
    elif k < 0.75:
        doc["tree"]["capped_raises"] = "allin"
    return doc


def fuzz(seed, count, max_nodes=3000, pot_limit=False):
    r = random.Random(seed)
    rp = random.Random(seed * 7919 + 1)  # a separate stream: the no-limit spots stay those of earlier runs
    rc = random.Random(seed * 7919 + 4)  # MC20a: capped_raises, a stream of its own for the same reason
    bad = variant_failures() if pot_limit else 0
    done = 0
    while done < count:
        doc = random_spot(r)
        if pot_limit:
            make_pot_limit(doc, rp)
        draw_capped_raises(doc, rc)
        spot = Spot(doc)
        seen = [0]

        class Big(Exception):
            pass

        def visit(kind, st, actor, acts):
            seen[0] += 1
            if seen[0] > max_nodes:
                raise Big()
            why = limp_violation(spot, kind, st, actor, acts) or pot_limit_violation(spot, kind, st, actor, acts) \
                or capped_raise_violation(spot, kind, st, actor, acts)
            if why:
                raise TreeError(why, "/tree/preflop")
        try:
            walk(spot, visit)
        except Big:
            continue  # too large to be quick; draw another
        except TreeError as e:
            bad += 1
            print("FAIL %s: %s" % (e, json.dumps(doc, separators=(",", ":"))))
        done += 1
    print("%d random spots, %d failures" % (count, bad))
    return 1 if bad else 0


def main(argv):
    if len(argv) >= 2 and argv[0] == "--check":
        return check(argv[1])
    if len(argv) >= 2 and argv[0] in ("--counts", "--paths"):
        doc = json.loads(pathlib.Path(argv[1]).read_text())
        try:
            if argv[0] == "--counts":
                print(json.dumps(counts_json(walk(Spot(doc))), indent=1))
            else:
                name = argv[3] if len(argv) >= 4 and argv[2] == "--name" else pathlib.Path(argv[1]).stem
                print(json.dumps(path_vectors(Spot(doc), name), separators=(",", ":")))
        except TreeError as e:
            print(json.dumps({"diagnostics": [diagnostic(e)]}))
            return 1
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
    if len(argv) >= 3 and argv[0] == "--fuzz":
        return fuzz(int(argv[1]), int(argv[2]), pot_limit="--pl" in argv[3:])
    if len(argv) >= 3 and argv[0] == "--spot":
        golden = json.loads(pathlib.Path(argv[1]).read_text())
        case = next(c for c in golden["cases"] if c["name"] == argv[2])
        print(json.dumps(case_spot(golden, case), indent=1))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
