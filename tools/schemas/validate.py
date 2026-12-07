#!/usr/bin/env python3
"""Validates the C2 golden examples against schemas/gs.spotdoc.v1.json (and gs.spot.v1.json), the reserved
tree edits (W1), the C11 Store JSON examples (tests/fixtures/store) against schemas/gs.store.v1.json, gs.locks/1
documents (E10) and the gs.sol/1 tree_provenance section (E8b), and checks that sets of deliberately broken
variants are rejected.

Usage: python3 tools/schemas/validate.py            (needs the `jsonschema` package; without it, exits
                                                     77, which CTest reports as "Skipped", not "Passed")
"""
import copy
import json
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCHEMAS = ROOT / "schemas"

try:
    import jsonschema
    from referencing import Registry, Resource
except ImportError:
    print("jsonschema not installed: SKIPPED, nothing validated (pip install jsonschema, or configure with "
          "-DPython3_EXECUTABLE=<a venv python that has it>)")
    sys.exit(77)


def load(p):
    return json.loads(pathlib.Path(p).read_text())


spot = load(SCHEMAS / "gs.spot.v1.json")
doc = load(SCHEMAS / "gs.spotdoc.v1.json")
registry = Registry().with_resources([
    ("gs.spot.v1.json", Resource.from_contents(spot)),
    (spot["$id"], Resource.from_contents(spot)),
])
jsonschema.Draft202012Validator.check_schema(spot)
jsonschema.Draft202012Validator.check_schema(doc)
v_doc = jsonschema.Draft202012Validator(doc, registry=registry)
v_spot = jsonschema.Draft202012Validator(spot, registry=registry)

failures = 0
examples = sorted((SCHEMAS / "examples").glob("*.ispot"))
for p in examples:
    errs = list(v_doc.iter_errors(load(p)))
    for e in errs:
        print(f"{p.name}: {e.json_path}: {e.message}")
    failures += bool(errs)
    print(f"{p.name}: {'ok' if not errs else 'INVALID'}")

# Mutations that must be rejected (pointer -> value), applied to the first example's spot.
base = load(examples[0])["spot"]
bad = [
    (["schema"], "gs.spot/2"),
    (["game", "variant"], "plo"),
    (["start", "board"], "QsJh2"),
    (["start", "pot"], 0),
    (["players"], [{"id": "BB", "stack": 975}]),
    (["tree", "kind"], "tree"),
    (["tree", "force_flop"], "always"),
    (["tree", "raise_cap"], [1, 2, 3, 4]),
    (["tree", "allin_threshold_pct_stack"], 150),
    (["game", "rake", "pct"], -1),
    (["tree", "unknown_option"], True),
]
for path, value in bad:
    s = copy.deepcopy(base)
    node = s
    for k in path[:-1]:
        node = node[k]
    node[path[-1]] = value
    if v_spot.is_valid(s):
        print(f"NOT REJECTED: /{'/'.join(path)} = {value!r}")
        failures += 1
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
# The reserved rules kind validates.
s = copy.deepcopy(base)
s["tree"] = {"kind": "rules", "rules": [{"when": {"players_in_pot_gte": 3, "street": "preflop"}, "allow": ["fold", "allin"]}]}
if not v_spot.is_valid(s):
    print("rules tree rejected")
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

# E8b (gui_contracts.md section 4.11.1): the gs.sol/1 tree_provenance section.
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
