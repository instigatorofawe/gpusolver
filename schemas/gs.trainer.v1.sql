-- gs.trainer/1: persistent trainer sessions and hand records (TR5, docs/design/trainer.md §8, Decision 9).
--
-- File: <library_root>/trainer.sqlite (next to the library index). Unlike index.sqlite, trainer.sqlite holds
-- user session and hand history and is NEVER deleted and rebuilt on version bumps; future versions migrate in place.
-- Opened with: PRAGMA journal_mode = WAL; PRAGMA foreign_keys = ON; PRAGMA busy_timeout = 5000.

CREATE TABLE IF NOT EXISTS sessions (
  session_id          TEXT PRIMARY KEY NOT NULL,
  created             TEXT NOT NULL,
  name                TEXT NOT NULL DEFAULT '',
  mode                INTEGER NOT NULL DEFAULT 1,   -- PracticeMode (0 postflop, 1 preflop, 2 e2e)
  primary_path        TEXT NOT NULL DEFAULT '',
  postflop_paths_json TEXT NOT NULL DEFAULT '[]',
  start_path          TEXT NOT NULL DEFAULT '-',
  rotation            INTEGER NOT NULL DEFAULT 0,   -- SeatRotation (0 fixed, 1 rotating)
  hero_seat           INTEGER NOT NULL DEFAULT 0,
  seed                INTEGER NOT NULL DEFAULT 1,
  feedback_mode       TEXT NOT NULL DEFAULT 'practice',  -- 'practice' | 'play'
  flop_draw           INTEGER NOT NULL DEFAULT 0,   -- FlopDrawMode (0 natural, 1 uniform)
  hands               INTEGER NOT NULL DEFAULT 0,
  actual_bb           REAL NOT NULL DEFAULT 0,
  allin_adj_bb        REAL NOT NULL DEFAULT 0,
  aivat_bb            REAL NOT NULL DEFAULT 0,
  ev_loss_bb          REAL NOT NULL DEFAULT 0
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS sessions_by_created ON sessions (created DESC);

CREATE TABLE IF NOT EXISTS hands (
  session_id   TEXT NOT NULL REFERENCES sessions (session_id) ON DELETE CASCADE,
  hand_index   INTEGER NOT NULL,
  seed         INTEGER NOT NULL,
  played_at    TEXT NOT NULL,
  hero_seat    INTEGER NOT NULL,
  seat_id      TEXT NOT NULL DEFAULT '',
  pot_type     TEXT NOT NULL DEFAULT '',
  final_street TEXT NOT NULL DEFAULT '',
  source_label TEXT NOT NULL DEFAULT '',
  actual_bb    REAL NOT NULL DEFAULT 0,
  allin_adj_bb REAL NOT NULL DEFAULT 0,
  aivat_bb     REAL NOT NULL DEFAULT 0,
  ev_loss_bb   REAL NOT NULL DEFAULT 0,
  record_json  TEXT NOT NULL,
  PRIMARY KEY (session_id, hand_index)
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS hands_by_session ON hands (session_id, hand_index DESC);

PRAGMA user_version = 1;
