#!/usr/bin/env python3
"""Node-for-node comparison of the C++ rule compiler with the reference interpreter (MC3, docs/design/mc3.md).

Random preflop-rooted spots, half from the compiler's generator (`mccfr_rules --emit`: 2..SEATS seats, caps
2..CAP, more predicates) and half from rules_tree.py's own `random_spot` (2-6 seats, caps 2-3), are expanded by
both: tools/mccfr/rules_tree.py (the arbiter of the rule semantics, spot_v2.md section 5) and
`mccfr_rules --batch`. Every spot must give the same outcome: the same tree (counts, and every node's path,
kind, pot, commitments, stacks, live seats, actor, action tokens and pot type, in node-id order), the same
diagnostic pointer (a /tree or /tree/preflop error), or "too large" for both (more than --max-nodes nodes).
In --broken-pct percent of the spots the final catch-all rule allows one random action only, so profiles that
offer nothing legal somewhere (the /tree/preflop diagnostic) are compared too.

Usage: compiler_diff.py --compiler build/<preset>/mccfr_rules [--seed 1] [--spots 3000] [--max-seats 10]
                        [--max-cap 5] [--max-nodes 3000] [--broken-pct 10]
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
    args = ap.parse_args(argv)
    rt = load_rules_tree()

    half = args.spots // 2
    emitted = subprocess.run([args.compiler, "--emit", str(args.seed), str(half), str(args.max_seats),
                              str(args.max_cap)], check=True, capture_output=True, text=True).stdout
    docs = [json.loads(x) for x in emitted.splitlines() if x.strip()]
    r = random.Random(args.seed)
    docs += [rt.random_spot(r) for _ in range(args.spots - half)]
    for d in docs:
        if r.random() * 100 < args.broken_pct:
            d["tree"]["preflop"][-1] = {"allow": [r.choice(rt.ACTIONS)]}

    with tempfile.TemporaryDirectory() as tmp:
        spots = pathlib.Path(tmp) / "spots.jsonl"
        spots.write_text("".join(json.dumps(d, separators=(",", ":")) + "\n" for d in docs))
        lines = subprocess.run([args.compiler, "--batch", str(spots), str(args.max_nodes)], check=True,
                               capture_output=True, text=True).stdout.splitlines()
    if len(lines) != len(docs):
        print("the compiler answered %d of %d spots" % (len(lines), len(docs)))
        return 1

    bad = large = errors = nodes = 0
    for doc, line in zip(docs, lines):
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
    print("%d random spots (%d too large for both, %d diagnostics in both), %d nodes compared: %d mismatches"
          % (len(docs), large, errors, nodes, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
