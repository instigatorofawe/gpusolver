#!/usr/bin/env python3
"""Canonical JSON for gs.spot/1 and gs.spotdoc/1 (schemas/README.md section 3).

  canonicalize.py <in.json> [out.json]

Rules: object members whose value is null are dropped (null == absent; nulls inside arrays stay); keys are
sorted by code point; no insignificant whitespace; strings escape only '"', '\\' and control characters
(\\b \\t \\n \\f \\r, else \\u00xx), everything else is literal UTF-8; a number with an integral value and
magnitude below 2^53 is written as an integer (27.0 -> 27), any other number in its shortest round-trip
form (Python repr: 0.15, 27.5). No trailing newline.
"""
import json
import sys


def drop_nulls(v):
    if isinstance(v, dict):
        return {k: drop_nulls(x) for k, x in v.items() if x is not None}
    if isinstance(v, list):
        return [drop_nulls(x) for x in v]
    return v


def num(v):
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if v == int(v) and abs(v) < 2 ** 53:
        return str(int(v))
    return repr(v)


def dump(v):
    if v is None:
        return "null"
    if isinstance(v, (bool, int, float)):
        return num(v)
    if isinstance(v, str):
        return json.dumps(v, ensure_ascii=False)
    if isinstance(v, list):
        return "[" + ",".join(dump(x) for x in v) + "]"
    return "{" + ",".join(json.dumps(k, ensure_ascii=False) + ":" + dump(v[k]) for k in sorted(v)) + "}"


def canonical(text):
    return dump(drop_nulls(json.loads(text)))


if __name__ == "__main__":
    out = canonical(open(sys.argv[1], encoding="utf-8").read())
    if len(sys.argv) > 2:
        open(sys.argv[2], "w", encoding="utf-8").write(out)
    else:
        sys.stdout.write(out)
