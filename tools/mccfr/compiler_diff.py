#!/usr/bin/env python3
"""Node-for-node comparison of the C++ rule compiler with the reference interpreter (MC3, docs/design/mc3.md).

Random preflop-rooted spots, half from the compiler's generator (`mccfr_rules --emit`: 2..SEATS seats, caps
2..CAP, more predicates) and half from rules_tree.py's own `random_spot` (2-6 seats, caps 2-3), are expanded by
both: tools/mccfr/rules_tree.py (the arbiter of the rule semantics, spot_v2.md section 5) and
`mccfr_rules --batch`. Every spot must give the same outcome: the same tree (counts, and every node's path,
kind, pot, commitments, stacks, live seats, actor, action tokens and pot type, in node-id order), the same
diagnostic pointer (a /tree or /tree/preflop error), or "too large" for both (more than --max-nodes nodes).
--pl-pct percent of the spots are made pot-limit (game.limit "pl", half of them spelling "allin" as "max"; PL3r).
--capped-rules-pct percent of the spots get tree.capped_raises "rules" (MC20a: a capped seat may raise its rule's
sizes), the others "allin" or no member (the same trees), so the compiler is compared under both values.
In --broken-pct percent of the spots the final catch-all rule allows one random action only, so profiles that
offer nothing legal somewhere (the /tree/preflop diagnostic) are compared too. --wide-pct percent of the spots
come from a third generator, `wide_spot`, instead: odd blinds (bb 2 to 250, sb anywhere from 0 to bb or left
out), chip units 1 to 100, integer stacks from 1 chip to 300bb, every predicate, `facing` as a string or a
list, 2-10 seats, caps 2-10 and postflop entries.

Usage: compiler_diff.py --compiler build/<preset>/mccfr_rules [--seed 1] [--spots 3000] [--max-seats 10]
                        [--max-cap 5] [--max-nodes 3000] [--broken-pct 10] [--wide-pct 0] [--pl-pct 0]
                        [--capped-rules-pct 50]
Standard library only. Exit 0 = every spot agrees.
"""
import argparse
import importlib.util
import json
import pathlib
import random
import subprocess
import sys
import tempfile


def load_rules_tree():
    path = pathlib.Path(__file__).resolve().with_name("rules_tree.py")
    spec = importlib.util.spec_from_file_location("rules_tree", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


POSITIONS = ["SB", "BB", "BTN", "CO", "HJ", "LJ", "UTG", "UTG+1", "UTG+2", "UTG+3"]


def wide_spot(r):
    """A random spot off the other generators' grid: odd big blinds, small blinds and chip units, arbitrary
    integer stacks, every predicate of spot_v2.md section 5.2, 2-10 seats, caps 2-10, tree.postflop entries."""
    def size():
        s = r.choice(["1", "2", "2.5", "3", "0.5", "2.2", "4", "7", "33", "150", "999", "1.5", "0.1"])
        s += r.choice(["bb", "x", "c"])
        if r.random() < 0.2:
            s += "+" + r.choice(["1", "0.5", "2.5"]) + "bb/caller"
        return s

    def rule(ids):
        w = {}
        if r.random() < 0.3:
            w["level"] = r.randint(0, 4)
        if r.random() < 0.15:
            w["level_gte"] = r.randint(0, 4)
        if r.random() < 0.15:
            w["level_lte"] = r.randint(0, 4)
        if r.random() < 0.3:
            f = r.sample(["unopened", "limp", "raise", "allin"], r.randint(1, 3))
            w["facing"] = f if r.random() < 0.8 else f[0]
        if r.random() < 0.25:
            w["position"] = r.sample(POSITIONS, r.randint(1, 4))
        if r.random() < 0.1:
            w["seat"] = r.sample(ids, r.randint(1, min(3, len(ids))))
        if r.random() < 0.15:
            w["ip_vs_aggressor"] = r.random() < 0.5
        for key in ("in_pot_after_lte", "in_pot_after_gte"):
            if r.random() < 0.1:
                w[key] = r.randint(1, 5)
        for key in ("limpers_gte", "callers_gte"):
            if r.random() < 0.1:
                w[key] = r.randint(0, 3)
        for key in ("eff_bb_lte", "eff_bb_gte"):
            if r.random() < 0.1:
                w[key] = r.choice([0, 1, 2.5, 10, 13.37, 40, 100])
        allow = set(r.sample(["fold", "check", "call", "raise", "allin"], r.randint(1, 5)))
        if r.random() < 0.7:
            allow |= {"fold", "check"}
        x = {"allow": sorted(allow)}
        if w:
            x["when"] = w
        if "raise" in allow:
            x["raise"] = list(dict.fromkeys(size() for _ in range(r.randint(1, 3))))
        return x

    n = r.choice(list(range(2, 11)) + [2, 3, 3, 4])
    ids = ["P%d" % k for k in range(n)]
    unit = r.choice([1, 1, 1, 2, 3, 5, 10, 25, 50, 100])
    bb = r.choice([100, 100, 2, 3, 7, 10, 40, 50, 200, 250])
    g = {"variant": "nlhe", "bb": bb}
    if unit != 1:
        g["chip_unit"] = unit
    if r.random() < 0.6:
        g["sb"] = r.choice([bb // 2, bb, 0, bb // 3, r.randint(0, bb)])
    if r.random() < 0.3:
        mode = r.choice(["each", "bb", "none"])
        g["ante"] = {"mode": mode}
        if mode != "none":
            g["ante"]["amount"] = r.choice([0, 1, bb // 10, bb // 2, bb, 3 * bb, r.randint(0, 4 * bb)])

    def stack():
        k = r.random()
        if k < 0.25:
            return r.randint(1, 2 * bb)
        if k < 0.6:
            return r.randint(1, 30 * bb)
        return r.choice([100, 40, 200, 300, 25, 10, 13]) * bb + r.randint(0, 3 * unit)

    pre = [rule(ids) for _ in range(r.randint(1, 5))]
    if r.random() < 0.9:
        pre.append({"allow": ["fold", "check", "call"] + (["allin"] if r.random() < 0.3 else [])})
    tree = {"kind": "rules", "preflop": pre}
    if r.random() < 0.8:
        tree["max_postflop_players"] = r.choice([2, 2, 3, 3, 4, 5, 10])
    if r.random() < 0.7:
        tree["open_limps"] = r.random() < 0.5
    if r.random() < 0.2:
        sizes = {"kind": "sizes", "sizes": {}}
        tree["postflop"] = [{"when": {"pot_type": ["srp", "3bp"], "players": 2}, "tree": sizes}, {"tree": sizes}]
    return {"schema": "gs.spot/2", "game": g, "seats": [{"id": i, "stack": stack()} for i in ids],
            "start": {"street": "preflop"}, "tree": tree}


class TooLarge(Exception):
    pass


def interpret(rt, doc, max_nodes):
    """The interpreter's outcome: {"too_large"}, {"error": pointer} or {"counts", "vectors"} (path_vectors' nodes)."""
    spot = rt.Spot(doc)
    nodes = []
    kinds = {"decision": "N", "fold": "F", "showdown": "S", "flop": "D"}

    def visit(kind, st, actor, acts):
        if len(nodes) >= max_nodes:
            raise TooLarge()
        v = {"path": "/".join(st.path) if st.path else "-", "kind": kinds[kind], "pot": st.pot(),
             "committed": [st.commit[q] + st.dead[q] for q in range(st.n)], "stacks": list(st.behind),
             "live": [0 if f else 1 for f in st.folded]}
        if kind == "decision":
            v["actor"] = actor
            v["actions"] = [a[0] for a in acts]
        if kind == "flop":
            v["pot_type"] = rt.pot_type(st.level)
        nodes.append(v)

    try:
        counts = rt.walk(spot, visit)
    except TooLarge:
        return {"too_large": True}
    except rt.TreeError as e:
        return {"error": e.pointer}
    return {"counts": rt.counts_json(counts), "vectors": nodes}


def compiled_outcome(line):
    out = json.loads(line)
    if out.get("too_large"):
        return {"too_large": True}
    if "diagnostics" in out:
        errors = [d["pointer"] for d in out["diagnostics"] if d["severity"] == "error"]
        return {"error": errors[0] if errors else "?"}
    return {"counts": out["counts"], "vectors": out["vectors"]}


def first_difference(a, b):
    if set(a) != set(b):
        return "outcome %s vs %s" % (sorted(a), sorted(b))
    if "error" in a:
        return None if a["error"] == b["error"] else "error %s vs %s" % (a["error"], b["error"])
    if "too_large" in a:
        return None
    if a["counts"] != b["counts"]:
        return "counts %s vs %s" % (a["counts"], b["counts"])
    if len(a["vectors"]) != len(b["vectors"]):
        return "%d vs %d nodes" % (len(a["vectors"]), len(b["vectors"]))
    for x, y in zip(a["vectors"], b["vectors"]):
        if x != y:
            return "node %s: %s vs %s" % (x["path"], json.dumps(x), json.dumps(y))
    return None


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--compiler", required=True)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--spots", type=int, default=3000)
    ap.add_argument("--max-seats", type=int, default=10)
    ap.add_argument("--max-cap", type=int, default=5)
    ap.add_argument("--max-nodes", type=int, default=3000)
    ap.add_argument("--broken-pct", type=float, default=10)
    ap.add_argument("--wide-pct", type=float, default=0)
    ap.add_argument("--pl-pct", type=float, default=0)
    ap.add_argument("--capped-rules-pct", type=float, default=50)
    args = ap.parse_args(argv)
    rt = load_rules_tree()

    wide = round(args.spots * args.wide_pct / 100)
    half = (args.spots - wide) // 2
    emitted = subprocess.run([args.compiler, "--emit", str(args.seed), str(half), str(args.max_seats),
                              str(args.max_cap)], check=True, capture_output=True, text=True).stdout
    docs = [json.loads(x) for x in emitted.splitlines() if x.strip()]
    r = random.Random(args.seed)
    docs += [rt.random_spot(r) for _ in range(args.spots - wide - half)]
    docs += [wide_spot(r) for _ in range(wide)]
    for d in docs:
        if r.random() * 100 < args.broken_pct:
            d["tree"]["preflop"][-1] = {"allow": [r.choice(rt.ACTIONS)]}
    if args.pl_pct > 0:  # PL3r: a separate stream, so the spots of runs without --pl-pct stay the same
        rp = random.Random(args.seed * 7919 + 2)
        for d in docs:
            if rp.random() * 100 < args.pl_pct:
                rt.make_pot_limit(d, rp)
    if args.capped_rules_pct > 0:  # MC20a: a stream of its own as well
        rc = random.Random(args.seed * 7919 + 3)
        for d in docs:
            if rc.random() * 100 < args.capped_rules_pct:
                d["tree"]["capped_raises"] = "rules"
            elif rc.random() < 0.5:
                d["tree"]["capped_raises"] = "allin"

    with tempfile.TemporaryDirectory() as tmp:
        spots = pathlib.Path(tmp) / "spots.jsonl"
        spots.write_text("".join(json.dumps(d, separators=(",", ":")) + "\n" for d in docs))
        lines = subprocess.run([args.compiler, "--batch", str(spots), str(args.max_nodes)], check=True,
                               capture_output=True, text=True).stdout.splitlines()
    if len(lines) != len(docs):
        print("the compiler answered %d of %d spots" % (len(lines), len(docs)))
        return 1

    bad = large = errors = nodes = rules = 0
    for doc, line in zip(docs, lines):
        rules += doc["tree"].get("capped_raises") == "rules"
        want = interpret(rt, doc, args.max_nodes)
        got = compiled_outcome(line)
        why = first_difference(want, got)
        if why:
            bad += 1
            if bad <= 5:
                print("MISMATCH %s\n  spot %s" % (why, json.dumps(doc, separators=(",", ":"))))
            continue
        large += "too_large" in want
        errors += "error" in want
        nodes += len(want.get("vectors", []))
    print("%d random spots (%d with capped_raises rules, %d too large for both, %d diagnostics in both), %d nodes "
          "compared: %d mismatches" % (len(docs), rules, large, errors, nodes, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
