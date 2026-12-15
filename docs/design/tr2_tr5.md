# TR2 + TR5 Design: Flop-Set Families, Lean Reader, Prefetcher, Trainer Persistence & iSolver GUI

Status: active design, 2026-12-14. Implements packages **TR2** and **TR5** of `docs/design/trainer.md`.

## 1. TR2: Flop-Set Families, Lean Strategy-Only Reader, and Prefetching Loader

### 1.1 Flop-Set Families (`family_key` in `Store`)
- `gs::spot::spot_family_key(spot_json)` (`src/spot/spot_key.{hpp,cpp}`) and `gs::api::spot_family_key(spot_json)`
  (`include/gpusolver/api/poker.hpp`, `src/api/spot_api.cpp`):
  - Parses normalized `gs.spot/2` JSON (pre-board-strip!), blanks `start.board = ""`, canonicalizes NLHE ranges
    lexicographically across all 24 permutations of $S_4$ without a board, and returns `"3f:" + sha256_hex(canonical)[:32]`.
- `schemas/gs.index.v1.sql`:
  - Bumps `PRAGMA user_version = 3`, adds `family_key TEXT NOT NULL DEFAULT ''` and `CREATE INDEX spots_by_family ON spots (family_key)` on `spots`.
  - `Library::index_solution` also indexes `nlhe_preflop`, `nlhe_blueprint`, and `nlhe_postflop3` `.isol` files cleanly so the Trainer New Session dialog can discover preflop/blueprint solutions from the Library.
  - `Store::families_json()` (`Library::families_json()`) returns `gs.store.families/1` grouping solved postflop spots by `family_key` with human-readable family name (e.g. `"BB vs BTN · SRP · 100bb (95 of 1,755 flops)"`), flop count, natural isomorphic coverage out of 22,100 flops (1,755 canonical), and member solution records.
  - `gs.store.query/1` supports `"family_key"` filter and `family:` text search token.

### 1.2 Lean Strategy-Only Reader (`src/practice/lean_reader.{hpp,cpp}`)
- `gs::practice::open_lean_source(const std::string& file, api::Status& out)` reads `hu_postflop`, `mw3_postflop`,
  and `nlhe_postflop3` `.isol` files **without allocating any solver arena or rank index and without running a value pass**:
  - Reads container header, `tree` / `tree/mw`, `hands`, `boards`, `summary/root`, and only the 16 B head + 32 B/chunk
    index tables of `strategy/{flop,turn,river}` (and `values/{flop,turn}` when present in `hu_postflop`).
  - `query_row(path, combo, want_values)` walks the lightweight tree with suit isomorphism, binary-searches the chunk
    table by `first_record`, decompresses ONLY that ≤ 1 MiB chunk through a bounded LRU chunk cache (32 chunks), and
    extracts that single hand's probabilities (and optional flop/turn `values/*`).
  - River values for AIVAT are computed on demand by TR3's exact known-hands river subtree walk.

### 1.3 Prefetching Loader (`src/practice/prefetch.{hpp,cpp}`)
- `gs::practice::PrefetchLoader`: single background loader thread + bounded LRU cache (default 4 sources) for flop-set
  postflop drills and end-to-end exact flop lookups (`prefetch(path)`, `get(path, out)`, `stats()`).
- Exposed via `gs::api::practice_open_files(primary_file, postflop_files, opts, out)` in `include/gpusolver/api/practice.hpp`
  (uses `open_lean_source` for postflop `.isol` files, falling back to `solution_open(..., kLoadBrowseOnly)` for preflop/blueprint/pfref files).

## 2. TR5: Persistence (`trainer.sqlite`), App Core (`TrainerModel`), and iSolver GUI (`TrainerWindow`)

### 2.1 Persistence (`schemas/gs.trainer.v1.sql`, `gs::api::TrainerStore`)
- `schemas/gs.trainer.v1.sql` (`PRAGMA user_version = 1`, WAL, `foreign_keys = ON`, non-destructive migrations) embedded
  at configure time into `gpusolver_practice` (linking `PRIVATE gpusolver_sqlite` so `src/app/` stays SQLite-free).
- Tables: `sessions` (session metadata + running totals) and `hands` (per-hand summary columns + full `gs.hand/1` JSON).
- Exposed via ref-counted `noexcept` `gs::api::TrainerStore` (`trainer_store_open`, `save_session`, `append_hand`,
  `list_sessions`, `load_hands`, `delete_session`, `export_jsonl`, `export_hh`).

### 2.2 Toolkit-Free App Core (`src/app/trainer_model.{hpp,cpp}`)
- `gs::app::TrainerModel` sits strictly on `gpusolver/api/practice.hpp`, `engine.hpp`, and `app/*`:
  - Supports Practice mode (immediate solver probs + EV loss + "Show range" after every hero decision) and Play mode
    (feedback revealed after hand/session).
  - Produces view models for the Table, Action Bar (`1-9`, `F`, `C`, `K`), 3-line cumulative SVG graph (Actual /
    All-in Adj / AIVAT), session totals + 95% CIs + breakdowns, newest-first hand list, and Hand Replayer (step-by-step
    replay with solver strategy row, EV loss, and `"Open in Browser"` `(solution_path, node_path)` target).
  - Auto-persists sessions and hands into `<library_root>/trainer.sqlite` via `TrainerStore`.

### 2.3 iSolver Slint GUI (`apps/isolver/ui/trainer_window.slint`, `trainer_controller.{hpp,cpp}`, `gate_tr5.cpp`)
- `TrainerWindow` exported from `apps/isolver/ui/app.slint`, using strictly `tokens.slint` + `ThemeSync {}` (zero raw
  colors, fonts, or `layout_px` literals — passes `isolver_token_lint --strict` cleanly).
- Menu entry: `Analysis ▸ Trainer…` (`analysis.trainer`, `Feature::kTrainer = true`, no `Ctrl+T` shortcut).
- Self-registering GUI gate: `apps/isolver/gate_tr5.cpp` (`GateStepRegistration(2700, "tr5", add_tr5_steps)`).
