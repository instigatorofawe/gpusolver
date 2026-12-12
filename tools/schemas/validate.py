#!/usr/bin/env python3
"""Validates the gs.spot/2 contract (docs/design/spot_v2.md): the HU templates (schemas/examples/*.ispot) and the v2
goldens (schemas/examples/v2/*.ispot) against schemas/gs.spotdoc.v2.json and gs.spot.v2.json, every golden rule
profile of tests/fixtures/mccfr/tree_counts.json and every spot embedded in the preflop path vectors
(tests/fixtures/path/preflop), and checks that deliberately broken variants are rejected; then the reserved tree
edits (W1), the C11 Store JSON examples (tests/fixtures/store) against schemas/gs.store.v1.json, gs.locks/1
documents (E10) and the gs.sol tree_provenance section (E8b). gs.spot/1 was deleted in MC0b.

Usage: python3 tools/schemas/validate.py   (needs the `jsonschema` package; without it, exits 77, which CTest
                                            reports as "Skipped", not "Passed")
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
# The app's HU templates (GUI Tree tab) are gs.spotdoc/2 too.
templates = sorted((SCHEMAS / "examples").glob("*.ispot"))
if len(templates) < 3:
    print("expected at least 3 HU templates")
    failures += 1
for p in templates:
    expect_valid("template " + p.name, load(p), v_doc)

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
    (SIX, ["tree", "capped_raises"], "sizes"),         # MC20a: allin or rules
    (SIX, ["tree", "capped_raises"], True),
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
    (SIX, ["tree", "leaf_model"], {"kind": "eqr", "params": {"ip": 1.05}}),             # MC8: tables by pot type
    (SIX, ["tree", "leaf_model"], {"kind": "eqr", "params": {"heads_up": {"srp": [0.9]}}}),
    (SIX, ["tree", "leaf_model"], {"kind": "eqr", "params": {"heads_up": {"6bp": [1, 1]}}}),
    (SIX, ["tree", "leaf_model"], {"kind": "eqr", "params": {"three_way": {"srp": [1, 0, 1]}}}),
    (SIX, ["tree", "max_postflop_players"], 4),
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
    (SIX, ["tree", "leaf_model"], {"kind": "eqr", "params": {"heads_up": {"srp": [0.9, 1.1]},
                                                              "three_way": {"5bp+": [1, 1, 1]}}}),
    (SIX, ["tree", "max_postflop_players"], 3),
    (SIX, ["tree", "open_limps"], True),
    (SIX, ["tree", "capped_raises"], "rules"),
    (SIX, ["tree", "capped_raises"], "allin"),
    (HU, ["tree", "edits"], [{"op": "add_size", "at": "X/B18", "size": "120c"}]),
]
for name, path, value in good:
    s = copy.deepcopy(by_name[name])
    node = s
    for k in path[:-1]:
        node = node[k]
    node[path[-1]] = value
    expect_valid(f"variant {name} /{'/'.join(map(str, path))}", s)

# The edit checks below use the HU template's spot.
base = by_name[HU]
# Reserved tree edits (W1 contract for E8, gui_contracts.md section 4.7): every op validates ...
EDITS = [
    {"op": "add_size", "at": "X/B18", "size": "120c"},
    {"op": "remove_action", "at": "X/B18", "action": "A975", "note": "no flop jam"},
    {"op": "replace_sizes", "at": "X/B18/C/D*", "bet": "50,100", "seat": "BB", "streets": ["turn"], "scope": "subtree"},
    {"op": "replace_sizes", "at": "-", "raise": "3x", "scope": "node"},
    {"op": "raise_cap", "at": "X/X/D*/X/B41", "cap": 0},
    {"op": "add_size", "at": "BB:X/BTN:B18", "size": "a"},
]
s = copy.deepcopy(base)
s["tree"]["edits"] = EDITS
for e in v_spot.iter_errors(s):
    print(f"edits example: {e.json_path}: {e.message}")
    failures += 1
# ... and malformed edits are rejected.
bad_edits = [
    {"op": "insert", "at": "X"},                                    # unknown op
    {"op": "add_size", "size": "75"},                               # no `at`
    {"op": "add_size", "at": "X/B18/C/D8d", "size": "75"},          # a concrete card: templates use D*
    {"op": "add_size", "at": "X/b18", "size": "75"},                # not canonical
    {"op": "add_size", "at": "X", "size": ""},                      # empty size
    {"op": "remove_action", "at": "X", "action": "X"},              # only bets / raises / all-ins
    {"op": "replace_sizes", "at": "X"},                             # neither bet nor raise
    {"op": "replace_sizes", "at": "X", "bet": "50", "scope": "all"},
    {"op": "replace_sizes", "at": "X", "bet": "50", "streets": ["preflop"]},
    {"op": "raise_cap", "at": "X", "cap": -1},
    {"op": "raise_cap", "at": "X", "cap": 1, "extra": True},        # unknown member
]
for e in bad_edits:
    s = copy.deepcopy(base)
    s["tree"]["edits"] = [e]
    if v_spot.is_valid(s):
        print(f"NOT REJECTED: edit {e!r}")
        failures += 1
# MC21a (spot_v2.md section 5.9): preflop tree edits on a rules tree validate ...
PREFLOP_EDITS = [
    {"op": "set_menu", "at": "UTG:F/HJ:F/CO:F/BTN:R", "allow": ["fold", "call", "raise"], "raise": ["11bb"],
     "note": "no jam", "hint": "UTG:F/HJ:F/CO:F/BTN:R250"},
    {"op": "add_size", "at": "F/F/F/R250/SB:F", "size": "3.5x"},
    {"op": "remove_action", "at": "UTG:F/HJ:F/CO:F/BTN:R/SB:F/BB:R", "action": "R2of2"},
    {"op": "remove_action", "at": "-", "action": "A"},
    {"op": "set_menu", "when": {"level": 2, "aggressor_position": ["BB"], "opener_position": ["BTN", "CO"]},
     "raise": []},
    {"op": "add_size", "at": "UTG:R", "when": {"level": 2}, "size": "2.2x"},
    {"op": "set_menu", "at": "-", "allow": ["fold", "max"]},
]
s = copy.deepcopy(by_name[SIX])
s["tree"]["edits"] = PREFLOP_EDITS
expect_valid("preflop edits example", s)
s["tree"]["edits"] = []
expect_valid("preflop edits: an empty list", s)
for e in PREFLOP_EDITS:
    s["tree"]["preflop"][0]["when"] = e.get("when", {"level": 0})
    expect_valid(f"preflop rule when {json.dumps(s['tree']['preflop'][0]['when'])[:60]}", s)
s = copy.deepcopy(by_name[SIX])
# ... and malformed ones are rejected.
bad_preflop_edits = [
    {"op": "add_size", "size": "3x"},                                  # neither `at` nor `when`
    {"op": "add_size", "at": "-"},                                     # no size
    {"op": "add_size", "at": "-", "size": "3"},                        # a unit is required
    {"op": "add_size", "at": "-", "size": "3x+1bb"},
    {"op": "set_menu", "at": "-"},                                     # neither allow nor raise
    {"op": "set_menu", "at": "-", "allow": []},
    {"op": "set_menu", "at": "-", "allow": ["limp"]},
    {"op": "set_menu", "at": "-", "raise": ["%dbb" % k for k in range(2, 11)]},  # at most 8 sizes
    {"op": "set_menu", "at": "-", "raise": ["3x"], "size": "2x"},      # add_size's member
    {"op": "remove_action", "at": "-"},                                # no action
    {"op": "remove_action", "at": "-", "action": "R250"},              # chip steps are paths, not actions
    {"op": "remove_action", "at": "-", "action": "R3of2x"},
    {"op": "remove_action", "at": "-", "action": "R1of1"},             # R alone
    {"op": "remove_action", "at": "-", "action": "BTN:F"},
    {"op": "replace_sizes", "at": "-", "raise": "3x"},                 # an HU op
    {"op": "add_size", "at": "UTG:F/", "size": "3x"},                  # an empty step
    {"op": "add_size", "at": "UTG:Q", "size": "3x"},
    {"op": "add_size", "at": "UTG:R1of1", "size": "3x"},
    {"op": "add_size", "at": "D*", "size": "3x"},                      # no chance steps preflop
    {"op": "add_size", "when": {"aggressor_position": ["MP"]}, "size": "3x"},
    {"op": "add_size", "when": {"opener_position": []}, "size": "3x"},
    {"op": "add_size", "at": "-", "size": "3x", "extra": 1},
]
for e in bad_preflop_edits:
    s["tree"]["edits"] = [e]
    if v_spot.is_valid(s):
        print(f"NOT REJECTED: preflop edit {e!r}")
        failures += 1
s["tree"]["edits"] = [{"op": "add_size", "at": "-", "size": "3x"}] * 1025
if v_spot.is_valid(s):
    print("NOT REJECTED: 1025 preflop edits")
    failures += 1
# C11 (gui_contracts.md section 4.6): the Store JSON examples validate against gs.store.v1.json ...
store = load(SCHEMAS / "gs.store.v1.json")
jsonschema.Draft202012Validator.check_schema(store)
v_store = jsonschema.Draft202012Validator(store)
STORE = ROOT / "tests" / "fixtures" / "store"
store_docs = []
for p in sorted(STORE.glob("*.json")):
    d = load(p)
    file_errs = 0
    for i, doc in enumerate(d if isinstance(d, list) else [d]):
        store_docs.append(doc)
        errs = list(v_store.iter_errors(doc))
        for e in errs:
            print(f"{p.name}[{i}]: {e.json_path}: {e.message}")
        file_errs += bool(errs)
    failures += file_errs
    print(f"{p.name}: {'ok' if not file_errs else 'INVALID'}")
# ... and broken variants are rejected.
lst = load(STORE / "list_example.json")
bad_store = [
    {"schema": "gs.store.query/1", "where": "x"},                       # unknown member
    {"schema": "gs.store.query/1", "solution_id": "0193A1B2-C3D4-7E5F-8A6B-7C8D9E0F1A2B"},  # upper case
    {"schema": "gs.store.query/1", "limit": 0},
    {"schema": "gs.store.list/1", "status": {"code": "ok", "message": "", "location": ""}, "records": []},  # no total
    {"schema": "gs.tags/1", "tags": {"not-a-uuid": ["x"]}},
    {"schema": "gs.tags/1", "tags": {"0193a1b2-c3d4-7e5f-8a6b-7c8d9e0f1a2b": ["a,b"]}},
]
r = copy.deepcopy(lst)
r["records"][0]["files"] = []
bad_store.append(r)
r = copy.deepcopy(lst)
del r["records"][0]["solution_id"]
bad_store.append(r)
r = copy.deepcopy(lst)
r["records"][0]["seats"][0]["role_oop"] = True
bad_store.append(r)
for doc in bad_store:
    if v_store.is_valid(doc):
        print(f"NOT REJECTED (store): {json.dumps(doc)[:120]}")
        failures += 1
# E10 / E10b (gui_contracts.md section 4.13): gs.locks/1 documents validate, broken ones are rejected.
locks_schema = load(SCHEMAS / "gs.locks.v1.json")
jsonschema.Draft202012Validator.check_schema(locks_schema)
v_locks = jsonschema.Draft202012Validator(locks_schema)
row0, row1 = [0.0] * 1326, [1.0] * 1326
good_locks = [
    {"schema": "gs.locks/1", "locks": []},
    {"schema": "gs.locks/1", "isomorphism": "apply_to_class",
     "locks": [{"path": "X/X/D*", "all_runouts": True, "actions": ["X", "B75"], "strategy": [row1, row0]},
               {"path": "X/X/D8c", "lock": False, "strategy": [row0, row1], "combos": [1] * 1326}]},
]
for i, d in enumerate(good_locks):
    for e in v_locks.iter_errors(d):
        print(f"locks example {i}: {e.json_path}: {e.message}")
        failures += 1
bad_locks = [
    {"schema": "gs.locks/2", "locks": []},
    {"schema": "gs.locks/1"},
    {"schema": "gs.locks/1", "isomorphism": "ignore", "locks": []},
    {"schema": "gs.locks/1", "locks": [{"strategy": [row1]}]},
    {"schema": "gs.locks/1", "locks": [{"path": "-", "strategy": [row1[:10]]}]},
    {"schema": "gs.locks/1", "locks": [{"path": "-", "strategy": [[-1.0] * 1326]}]},
    {"schema": "gs.locks/1", "locks": [{"path": "-", "lock": "no", "strategy": [row1]}]},
    {"schema": "gs.locks/1", "locks": [{"path": "-", "strategy": [row1], "combos": [2] * 1326}]},
]
for d in bad_locks:
    if v_locks.is_valid(d):
        print(f"NOT REJECTED (locks): {json.dumps(d)[:120]}")
        failures += 1

# E8b (gui_contracts.md section 4.11.1): the gs.sol tree_provenance section.
prov_schema = load(SCHEMAS / "gs.tree_provenance.v1.json")
jsonschema.Draft202012Validator.check_schema(prov_schema)
v_prov = jsonschema.Draft202012Validator(prov_schema)
good_prov = {"schema": "gs.tree_provenance/1", "nodes": [-1, -1, 0, 1, -1], "pool": [
    {"merging_threshold": 0.1, "sources": [{"expr": "50", "kind": "config_bet", "seat": 0, "street": "flop"},
                                           {"expr": "52", "kind": "config_bet", "merged": True, "original_amount": 52, "seat": 0, "street": "flop"}]},
    {"sources": [{"kind": "allin_threshold", "original_amount": 180, "seat": 1, "street": "turn"},
                 {"edit_index": 0, "expr": "a", "kind": "edit_add_size", "street": "turn"}]}]}
for e in v_prov.iter_errors(good_prov):
    print(f"tree_provenance example: {e.json_path}: {e.message}")
    failures += 1
bad_prov = []
for mutate in (lambda d: d.update(schema="gs.tree_provenance/2"),
               lambda d: d["nodes"].append(-2),
               lambda d: d["pool"][0]["sources"][0].update(kind="config_check"),
               lambda d: d["pool"][0]["sources"][0].update(street="preflop"),
               lambda d: d["pool"][0]["sources"][0].update(seat=2),
               lambda d: d["pool"][0].update(extra=1)):
    d = copy.deepcopy(good_prov)
    mutate(d)
    bad_prov.append(d)
for d in bad_prov:
    if v_prov.is_valid(d):
        print(f"NOT REJECTED (tree_provenance): {json.dumps(d)[:120]}")
        failures += 1

print("schema checks:", "FAILED" if failures else "ok")
sys.exit(1 if failures else 0)
