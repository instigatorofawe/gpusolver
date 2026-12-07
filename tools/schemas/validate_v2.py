#!/usr/bin/env python3
"""Validates the gs.spot/2 contract (docs/design/spot_v2.md): the v2 goldens (schemas/examples/v2/*.ispot) against
schemas/gs.spotdoc.v2.json and gs.spot.v2.json, every golden rule profile of tests/fixtures/mccfr/tree_counts.json
and every spot embedded in the preflop path vectors (tests/fixtures/path/preflop), and checks that deliberately
broken variants are rejected. MC0b merges this into validate.py when gs.spot/1 is deleted.

Usage: python3 tools/schemas/validate_v2.py   (needs `jsonschema`; without it exits 77, which CTest reports as
                                               "Skipped", not "Passed")
"""
import copy
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCHEMAS = ROOT / "schemas"
sys.path.insert(0, str(ROOT / "tools" / "mccfr"))

try:
    import jsonschema
    from referencing import Registry, Resource
except ImportError:
    print("jsonschema not installed: SKIPPED, nothing validated (pip install jsonschema)")
    sys.exit(77)

import rules_tree  # noqa: E402  (stdlib only)


def load(p):
    return json.loads(pathlib.Path(p).read_text())


spot = load(SCHEMAS / "gs.spot.v2.json")
doc = load(SCHEMAS / "gs.spotdoc.v2.json")
registry = Registry().with_resources([
    ("gs.spot.v2.json", Resource.from_contents(spot)),
    (spot["$id"], Resource.from_contents(spot)),
])
jsonschema.Draft202012Validator.check_schema(spot)
jsonschema.Draft202012Validator.check_schema(doc)
v_doc = jsonschema.Draft202012Validator(doc, registry=registry)
v_spot = jsonschema.Draft202012Validator(spot, registry=registry)

failures = 0


def expect_valid(name, value, validator=v_spot):
    global failures
    errs = list(validator.iter_errors(value))
    for e in errs[:5]:
        print(f"{name}: {e.json_path}: {e.message[:200]}")
    failures += bool(errs)
    print(f"{name}: {'ok' if not errs else 'INVALID'}")


examples = sorted((SCHEMAS / "examples" / "v2").glob("*.ispot"))
if len(examples) < 4:
    print("expected at least 4 v2 examples")
    failures += 1
for p in examples:
    expect_valid(p.name, load(p), v_doc)

golden = load(ROOT / "tests" / "fixtures" / "mccfr" / "tree_counts.json")
for case in golden["cases"]:
    expect_valid("tree_counts/" + case["name"], rules_tree.case_spot(golden, case))
for p in sorted((ROOT / "tests" / "fixtures" / "path" / "preflop").glob("*.json")):
    expect_valid("path/preflop/" + p.name, load(p)["spot"])

# Mutations that must be rejected: (example, pointer, value). None deletes the member.
by_name = {p.name: load(p)["spot"] for p in examples}
HU, SIX, BP = "S3_QsJh2h.ispot", "6max_100bb.ispot", "hu_100bb_blueprint.ispot"
bad = [
    (HU, ["schema"], "gs.spot/1"),
    (HU, ["game", "variant"], "plo"),
    (HU, ["start", "board"], "QsJh2"),
    (HU, ["start", "board"], ""),                      # a postflop spot needs a board
    (HU, ["start", "pot"], 0),
    (HU, ["seats"], [{"id": "BB", "stack": 975, "range": "AA"}]),       # one seat
    (HU, ["seats", 0, "range"], None),                 # postflop spots need ranges
    (HU, ["seats", 0, "role"], "OOP"),                 # roles are derived from the seat order
    (HU, ["players"], []),                             # gs.spot/1 members are gone
    (HU, ["ranges"], {}),
    (HU, ["start", "to_act"], "BB"),
    (HU, ["tree", "kind"], "rules"),                   # postflop-rooted spots use a sizes tree
    (HU, ["tree", "sizes", "flop", 0, "role"], "OOP"),  # seat and role together
    (HU, ["tree", "raise_cap"], [1, 2, 3, 4]),
    (HU, ["game", "rake", "pct"], -1),
    (HU, ["game", "ante"], 0),                         # gs.spot/1's number form
    (SIX, ["tree", "kind"], "sizes"),                  # preflop-rooted spots use rules
    (SIX, ["start", "pot"], 150),                      # derived from the blinds
    (SIX, ["seats"], [{"id": "S%d" % i, "stack": 100} for i in range(11)]),
    (SIX, ["tree", "preflop"], []),
    (SIX, ["tree", "max_postflop_players"], 4),
    (SIX, ["tree", "open_limps"], "yes"),
    (SIX, ["tree", "preflop", 0, "allow"], ["limp"]),
    (SIX, ["tree", "preflop", 0, "allow"], []),
    (SIX, ["tree", "preflop", 0, "raise"], ["2.5"]),   # a unit is required
    (SIX, ["tree", "preflop", 0, "raise"], ["33%"]),
    (SIX, ["tree", "preflop", 0, "raise"], ["3x+1bb"]),
    (SIX, ["tree", "preflop", 0, "raise"], ["0bb"]),     # sizes are positive
    (SIX, ["tree", "preflop", 0, "raise"], ["3x+0bb/caller"]),
    (SIX, ["tree", "preflop", 0, "raise"], ["%dbb" % k for k in range(2, 11)]),  # at most 8 sizes
    (SIX, ["seats", 0, "stack"], 10000.5),             # preflop-rooted: integer chips
    (SIX, ["game", "chip_unit"], 0.5),
    (SIX, ["game", "bb"], 100.5),
    (SIX, ["game", "ante"], {"mode": "each", "amount": 12.5}),
    (SIX, ["seats", 0, "committed"], 50),              # postflop-rooted only
    (SIX, ["tree", "preflop", 0, "when", "position"], ["MP"]),
    (SIX, ["tree", "preflop", 0, "when", "facing"], "bet"),
    (SIX, ["tree", "preflop", 0, "when", "players_in_pot_gte"], 3),  # gs.spot/1's reserved predicate
    (SIX, ["game", "ante", "mode"], "straddle"),
    (SIX, ["game", "rake", "cap_tiers"], {"by": "dealt", "tiers": [{"players_gte": 1, "cap": 50}]}),
    (BP, ["tree", "postflop", 0, "tree", "sizes", "flop", 0, "role"], "BTN"),
    (BP, ["tree", "postflop", 0, "when", "pot_type"], ["6bp"]),
    (BP, ["tree", "leaf_model"], {"kind": "solver"}),
]
for name, path, value in bad:
    s = copy.deepcopy(by_name[name])
    node = s
    for k in path[:-1]:
        node = node[k]
    if value is None:
        del node[path[-1]]
    else:
        node[path[-1]] = value
    if v_spot.is_valid(s):
        print(f"NOT REJECTED: {name} /{'/'.join(map(str, path))} = {value!r}")
        failures += 1

# Valid variants that must be accepted.
good = [
    (SIX, ["tree", "preflop", 0, "raise"], ["3x+1bb/caller", "2.25bb", "250c"]),
    (SIX, ["tree", "preflop", 0, "when", "facing"], ["limp", "raise"]),
    (SIX, ["game", "ante"], {"mode": "bb", "amount": 100}),
    (SIX, ["game", "rake"], {"pct": 5, "cap": 300, "no_flop_no_drop": True,
                             "cap_tiers": {"by": "dealt", "tiers": [{"players_gte": 2, "cap": 50}, {"players_gte": 5, "cap": 300}]}}),
    (SIX, ["tree", "leaf_model"], {"kind": "eqr", "params": {"ip": 1.05}}),
    (SIX, ["tree", "open_limps"], True),
    (HU, ["tree", "edits"], [{"op": "add_size", "at": "X/B18", "size": "120c"}]),
]
for name, path, value in good:
    s = copy.deepcopy(by_name[name])
    node = s
    for k in path[:-1]:
        node = node[k]
    node[path[-1]] = value
    expect_valid(f"variant {name} /{'/'.join(map(str, path))}", s)

print("FAILED" if failures else "all ok")
sys.exit(1 if failures else 0)
