#!/usr/bin/env python3
"""Validates the C2 golden examples against schemas/gs.spotdoc.v1.json (and gs.spot.v1.json), and checks
that a set of deliberately broken variants is rejected.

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
# The reserved rules kind validates.
s = copy.deepcopy(base)
s["tree"] = {"kind": "rules", "rules": [{"when": {"players_in_pot_gte": 3, "street": "preflop"}, "allow": ["fold", "allin"]}]}
if not v_spot.is_valid(s):
    print("rules tree rejected")
    failures += 1
print("schema checks:", "FAILED" if failures else "ok")
sys.exit(1 if failures else 0)
