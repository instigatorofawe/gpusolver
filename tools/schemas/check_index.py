#!/usr/bin/env python3
"""Checks the C11 library index schema (schemas/gs.index.v1.sql, docs/design/gui_contracts.md section 4.6).

Usage: python3 tools/schemas/check_index.py
Loads the DDL into an in-memory SQLite (Python's stdlib sqlite3; exits 77 = skipped without it), then checks
the version, the tables and their key columns, and the relational rules the Store (E7b) relies on: a file
row needs its solution, deleting a solution cascades to its files, seats and nodes but keeps its tags, one
solution can have several files, and tags compare case-insensitively. E7b embeds the same file.
"""
import json
import pathlib
import sys

try:
    import sqlite3
except ImportError:
    print("sqlite3 module not available: SKIPPED")
    sys.exit(77)

ROOT = pathlib.Path(__file__).resolve().parents[2]
DDL = (ROOT / "schemas" / "gs.index.v1.sql").read_text()

EXPECTED = {
    "meta": {"key", "value"},
    "spots": {"spot_id", "spot_key", "spot_key_v", "variant", "street", "board", "board_ranks", "pot", "eff_stack", "bb",
              "seat_ids", "rake_pct", "family_key", "spot_json"},
    "solutions": {"solution_id", "spot_id", "parent_id", "save_mode", "engine", "engine_version", "backend",
                  "created", "iterations", "wall_s", "primary_metric", "primary_value", "exploitability_pct",
                  "exploitability_chips", "isomorphism", "tree_fingerprint", "tree_nodes", "title", "header_json"},
    "files": {"path", "relative", "solution_id", "bytes", "mtime_ns", "missing", "indexed_at"},
    "solution_seats": {"solution_id", "seat", "seat_id", "role", "ev", "equity", "mes"},
    "nodes": {"solution_id", "path", "source", "street", "kind", "actor", "pot", "line_freq", "actions",
              "action_freq", "action_ev", "seat_ev", "seat_equity", "seat_eqr"},
    "tags": {"solution_id", "tag"},
    "documents": {"path", "relative", "spot_key", "title", "bytes", "mtime_ns", "indexed_at"},
    "scan_errors": {"path", "bytes", "mtime_ns", "code", "message", "indexed_at"},
}

failures = 0


def check(cond, what):
    global failures
    if not cond:
        print("FAILED:", what)
        failures += 1


db = sqlite3.connect(":memory:")
db.executescript(DDL)
db.execute("PRAGMA foreign_keys = ON")
check(db.execute("PRAGMA user_version").fetchone()[0] == 3, "user_version 3")
tables = {r[0] for r in db.execute("SELECT name FROM sqlite_master WHERE type = 'table'")}
check(tables == set(EXPECTED), f"tables {sorted(tables)}")
for t, cols in EXPECTED.items():
    got = {r[1] for r in db.execute(f"PRAGMA table_info({t})")}
    check(got == cols, f"{t} columns: missing {sorted(cols - got)}, extra {sorted(got - cols)}")

# Rows for the store example (tests/fixtures/store/list_example.json).
lst = json.loads((ROOT / "tests" / "fixtures" / "store" / "list_example.json").read_text())
db.execute("INSERT INTO meta VALUES ('schema', 'gs.index/1'), ('spot_key_v', '3')")
r0, r1 = lst["records"]
SPOT_ID = "0" * 64
db.execute("INSERT INTO spots VALUES (?, ?, 3, 'nlhe', 'flop', 'QsJh2h', 'QJ2', 55, 975, 10, 'BB,BTN', 0, '3f:fam0', '{}')",
           (SPOT_ID, r0["spot_key"]))
# A suit-isomorphic spot: the same spot_key (a group), its own row, board and spot.
db.execute("INSERT INTO spots VALUES (?, ?, 3, 'nlhe', 'flop', 'QhJs2s', 'QJ2', 55, 975, 10, 'BB,BTN', 0, '3f:fam0', '{}')",
           ("1" * 64, r0["spot_key"]))
check(db.execute("SELECT count(*) FROM spots WHERE spot_key = ?", (r0["spot_key"],)).fetchone()[0] == 2,
      "suit-isomorphic spots share a spot_key, not a row")
for r in (r0, r1):
    db.execute("INSERT INTO solutions (solution_id, spot_id, parent_id, save_mode, engine, created, iterations,"
               " tree_fingerprint, tree_nodes, title, header_json) VALUES (?, ?, ?, ?, ?, ?, ?, 'fnv1a64:0', 9, ?, '{}')",
               (r["solution_id"], SPOT_ID, r.get("parent_id"), r["save_mode"], r["engine"], r["created"],
                r["iterations"], r["title"]))
    for s in r["seats"]:
        db.execute("INSERT INTO solution_seats (solution_id, seat, seat_id) VALUES (?, ?, ?)",
                   (r["solution_id"], s["index"], s["id"]))
    db.execute("INSERT INTO nodes (solution_id, path, source, street, kind, actor, pot) "
               "VALUES (?, '-', 'summary/root', 'flop', 'decision', 0, 55)", (r["solution_id"],))
# One solution, two files (a copy keeps the SolutionID).
db.execute("INSERT INTO files VALUES ('/a/x.isol', 'Solutions/x.isol', ?, 1, 1, 0, 't')", (r0["solution_id"],))
db.execute("INSERT INTO files VALUES ('/b/x copy.isol', NULL, ?, 1, 1, 0, 't')", (r0["solution_id"],))
check(db.execute("SELECT count(*) FROM files WHERE solution_id = ?", (r0["solution_id"],)).fetchone()[0] == 2,
      "two files per solution")
try:
    db.execute("INSERT INTO files VALUES ('/c.isol', NULL, 'no-such-id', 1, 1, 0, 't')")
    check(False, "a file row without its solution is rejected")
except sqlite3.IntegrityError:
    pass
db.execute("INSERT INTO tags VALUES (?, 'SRP')", (r0["solution_id"],))
try:
    db.execute("INSERT INTO tags VALUES (?, 'srp')", (r0["solution_id"],))
    check(False, "tags are unique case-insensitively")
except sqlite3.IntegrityError:
    pass
check(db.execute("SELECT count(*) FROM tags WHERE tag = 'srp'").fetchone()[0] == 1, "tag lookup ignores case")
db.execute("DELETE FROM solutions WHERE solution_id = ?", (r0["solution_id"],))
for t in ("files", "solution_seats", "nodes"):
    n = db.execute(f"SELECT count(*) FROM {t} WHERE solution_id = ?", (r0["solution_id"],)).fetchone()[0]
    check(n == 0, f"deleting a solution cascades to {t}")
check(db.execute("SELECT count(*) FROM tags").fetchone()[0] == 1, "tags survive their solution (tags.json is the truth)")
check(db.execute("PRAGMA foreign_key_check").fetchall() == [], "foreign keys consistent")
print("index schema:", "FAILED" if failures else "ok")
sys.exit(1 if failures else 0)
