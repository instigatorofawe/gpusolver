-- gs.index/1: the solution library index (contract C11, docs/design/gui_contracts.md §4.6).
--
-- File: <library root>/.index/index.sqlite, owned by gs::api::Store (E7b). The index is a CACHE: every row
-- is rebuilt from files (the .isol headers and summary sections, the .ispot documents, <root>/tags.json), so
-- deleting index.sqlite loses nothing. Hence the schema evolves by version, never by migration: a reader
-- that finds another `PRAGMA user_version` (or meta.schema) deletes the file and rescans.
--
-- Conventions: SolutionID = the gs.sol/2 header's solution_id (UUIDv7, lowercase); spot_key = "<v>:<hex>"
-- (schemas/README.md §4); spot_id = the 64 lowercase hex digits of SHA-256 over the canonical normalized
-- spot (exact identity: suit-isomorphic spots share a spot_key but not a spot_id); paths are absolute with
-- '/' separators; times are RFC 3339 UTC text, file mtimes integer nanoseconds; JSON columns hold canonical
-- JSON (schemas/README.md §3). Seats are rows or arrays, never "OOP"/"IP" columns. Favorites are NOT here:
-- they live in <root>/favorites.json (app core) and hold SolutionIDs (D36), resolved through solutions/files.
--
-- Opened with: PRAGMA journal_mode = WAL; PRAGMA foreign_keys = ON; PRAGMA busy_timeout = 5000.

-- user_version 3 (TR2): spots adds family_key (board-free spot key for flop-set families) + spots_by_family index.
PRAGMA user_version = 3;

-- Key-value facts about this index: schema ('gs.index/1'), spot_key_v (the spot key version the rows use),
-- library_root, built_at, writer (engine version that built it).
CREATE TABLE meta (
  key   TEXT PRIMARY KEY NOT NULL,
  value TEXT NOT NULL
) WITHOUT ROWID;

-- One row per distinct spot (normalized gs.spot/2, exact: spot_id). Several solutions may share a spot (D21:
-- grouped in the Library). spot_key groups suit-isomorphic spots (spot key version 3 is suit-canonical, E14),
-- so several rows may share it; board and spot_json are always the row's own. spot_key and spot_key_v are
-- plain columns: a new key version is a rescan, nothing outside the index stores a key (D36).
CREATE TABLE spots (
  spot_id     TEXT PRIMARY KEY NOT NULL,  -- SHA-256 hex of spot_json
  spot_key    TEXT NOT NULL,              -- "<v>:<hex>"; shared by suit-isomorphic spots
  spot_key_v  INTEGER NOT NULL,           -- the <v> part: 3 = gs.spot/2 key (spot_v2.md §7; MC0b)
  variant     TEXT NOT NULL,              -- game.variant: "nlhe"
  street      TEXT NOT NULL,              -- start.street: "flop" | "turn" | "river"
  board       TEXT NOT NULL,              -- start.board as normalized ("QsJh2h"), this spot's own suits
  board_ranks TEXT NOT NULL,              -- ranks only, high to low ("QJ2"), for "board:" searches
  pot         REAL NOT NULL,              -- start.pot, chips
  eff_stack   REAL NOT NULL,              -- smallest stack of the seats in hand, chips
  bb          REAL NOT NULL,              -- game.bb
  seat_ids    TEXT NOT NULL,              -- seat ids in table order, comma-separated ("BB,BTN")
  rake_pct    REAL NOT NULL DEFAULT 0,
  family_key  TEXT NOT NULL DEFAULT '',   -- TR2: "3f:<hex>" board-free flop-set family key
  spot_json   TEXT NOT NULL               -- the normalized gs.spot/2, canonical
) WITHOUT ROWID;
CREATE INDEX spots_by_key ON spots (spot_key);
CREATE INDEX spots_by_family ON spots (family_key);
CREATE INDEX spots_by_board ON spots (board_ranks);

-- One row per SolutionID. Job::save draws a fresh SolutionID for every save, and a copied file keeps it, so
-- one solution may have several files (table files).
CREATE TABLE solutions (
  solution_id         TEXT PRIMARY KEY NOT NULL,
  spot_id             TEXT NOT NULL REFERENCES spots (spot_id),
  parent_id           TEXT,                     -- provenance.parent_solution_id when present (a re-save or
                                                -- continuation of another solution); not a foreign key
  save_mode           TEXT NOT NULL,            -- "standard" | "full" | "lean" | "no_rivers" | "no_turns" | "preflop_only"
  engine              TEXT NOT NULL,            -- provenance.engine ("hu_postflop")
  engine_version      TEXT NOT NULL DEFAULT '',
  backend             TEXT NOT NULL DEFAULT '', -- provenance.backend ("hybrid" | "cpu")
  created             TEXT NOT NULL,            -- provenance.created
  iterations          INTEGER NOT NULL DEFAULT 0,
  wall_s              REAL,
  primary_metric      TEXT,                     -- engine's MetricDef id ("exploitability_pct")
  primary_value       REAL,
  exploitability_pct  REAL,                     -- summary/root (NULL for engines without exploitability)
  exploitability_chips REAL,
  isomorphism         INTEGER NOT NULL DEFAULT 0,
  tree_fingerprint    TEXT NOT NULL,            -- header tree.fingerprint
  tree_nodes          INTEGER NOT NULL,
  title               TEXT NOT NULL,            -- generated: "BB vs BTN · QsJh2h · 100bb" (gui_contracts.md §4.6)
  header_json         TEXT NOT NULL             -- the gs.sol/2 header without `spot` (provenance, layout, sections)
) WITHOUT ROWID;
CREATE INDEX solutions_by_spot ON solutions (spot_id);
CREATE INDEX solutions_by_created ON solutions (created);

-- Files holding a solution. A file outside the library root is kept (it was saved or opened there) and
-- flagged missing when it disappears; a file inside the root whose disappearance a root rescan notices is
-- dropped (and its solution when no file is left).
CREATE TABLE files (
  path        TEXT PRIMARY KEY NOT NULL,
  relative    TEXT,                       -- relative to the library root; NULL outside it
  solution_id TEXT NOT NULL REFERENCES solutions (solution_id) ON DELETE CASCADE,
  bytes       INTEGER NOT NULL,
  mtime_ns    INTEGER NOT NULL,
  missing     INTEGER NOT NULL DEFAULT 0,
  indexed_at  TEXT NOT NULL
) WITHOUT ROWID;
CREATE INDEX files_by_solution ON files (solution_id);

-- Root values per seat (summary/root): one row per seat index.
CREATE TABLE solution_seats (
  solution_id TEXT NOT NULL REFERENCES solutions (solution_id) ON DELETE CASCADE,
  seat        INTEGER NOT NULL,           -- 0-based seat index (seats order)
  seat_id     TEXT NOT NULL,              -- "BB"
  role        TEXT NOT NULL DEFAULT '',   -- display label from the spot ("OOP"), may be empty
  ev          REAL,                       -- chips, pot share (gsol_format.md §4.5)
  equity      REAL,
  mes         REAL,
  PRIMARY KEY (solution_id, seat)
) WITHOUT ROWID;

-- Node summaries for reports and the Library inspector (summary/root, summary/nodes, summary/turns of
-- gs.sol/2; every file has at least its root row). Per-action and per-seat values are canonical JSON arrays
-- in the node's action / seat order (NodeView semantics, nodeview.md).
CREATE TABLE nodes (
  solution_id TEXT NOT NULL REFERENCES solutions (solution_id) ON DELETE CASCADE,
  path        TEXT NOT NULL,              -- canonical display path ("-" = root)
  source      TEXT NOT NULL,              -- the section: "summary/root" | "summary/nodes" | "summary/turns"
  street      TEXT NOT NULL,
  kind        TEXT NOT NULL,              -- "decision" | "chance" | "terminal_fold" | "terminal_showdown"
  actor       INTEGER NOT NULL DEFAULT -1,
  pot         INTEGER NOT NULL,
  line_freq   REAL,                       -- NodeHeader.line_freq when stored
  actions     TEXT NOT NULL DEFAULT '[]', -- canonical action tokens: ["X","B18"]
  action_freq TEXT NOT NULL DEFAULT '[]',
  action_ev   TEXT NOT NULL DEFAULT '[]', -- action_ev_avg
  seat_ev     TEXT NOT NULL DEFAULT '[]',
  seat_equity TEXT NOT NULL DEFAULT '[]',
  seat_eqr    TEXT NOT NULL DEFAULT '[]',
  PRIMARY KEY (solution_id, path)
) WITHOUT ROWID;

-- Tags: the index copy of <root>/tags.json (gs.tags/1, the source of truth; Store::set_tags writes both).
-- Not a foreign key: tags of a solution whose file is gone are kept, so it gets them back when it returns.
CREATE TABLE tags (
  solution_id TEXT NOT NULL,
  tag         TEXT NOT NULL COLLATE NOCASE,
  PRIMARY KEY (solution_id, tag)
) WITHOUT ROWID;
CREATE INDEX tags_by_tag ON tags (tag);

-- Spot documents (.ispot) under <root>/Trees: the Library's "Spots without solution".
CREATE TABLE documents (
  path       TEXT PRIMARY KEY NOT NULL,
  relative   TEXT,
  spot_key   TEXT,                        -- NULL when the document's spot does not check
  title      TEXT NOT NULL,               -- file stem
  bytes      INTEGER NOT NULL,
  mtime_ns   INTEGER NOT NULL,
  indexed_at TEXT NOT NULL
) WITHOUT ROWID;
CREATE INDEX documents_by_spot ON documents (spot_key);

-- Files that could not be indexed, so an unchanged broken file is not read again and the Library can list
-- it. Cleared for a path when it indexes.
CREATE TABLE scan_errors (
  path       TEXT PRIMARY KEY NOT NULL,
  bytes      INTEGER NOT NULL,
  mtime_ns   INTEGER NOT NULL,
  code       TEXT NOT NULL,               -- gs::api::Code name ("format", "io", "unsupported")
  message    TEXT NOT NULL,
  indexed_at TEXT NOT NULL
) WITHOUT ROWID;
