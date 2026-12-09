# C7 fixtures: JSON seeds of the C1 value types

These files let UI work (the Slint app core's tests and previews, docs/design/gui.md "Revision 3") run
without the engine. They are the C1 structs (`include/gpusolver/api/types.hpp`) written field by field as
JSON. They lived in `apps/mac/Fixtures` until the SwiftUI app was removed (2026-12-05).

| File | C1 type | Content |
|---|---|---|
| `engines.json` | `EngineInfo` | the `hu_postflop` registry entry (capabilities, metric definitions) |
| `progress_ready.json` | `Progress` | after Build, state `ready`, the build log |
| `progress_running.json` | `Progress` | mid-solve at iteration 40: metrics, trace, ETA |
| `progress_finished.json` | `Progress` | finished at iteration 370 (accuracy reached), stop reason, value pass done |
| `nav_root_ready.json` | `NavResult` | root at iteration 0 (uniform strategy, no values) |
| `nav_root.json` | `NavResult` | root after the solve, all fields (`kStrategy`…`kEquity`); since UA1 every node also carries `flags` and `live_seats` [0, 1] (gui_contracts.md §4.15) |
| `nav_X_B18.json` | `NavResult` | OOP facing a bet (fold / call), line of 2 |
| `nav_X_B18_C_D8d.json` | `NavResult` | first turn decision through an isomorphic card: `resolved_path` `X/B18/C/D8c`; the data are D8c's node in the display suits (clubs and diamonds swapped), as the engine serves it (the stub does so since the L2 + L4 integration, which regenerated the D8d and runout seeds) |
| `chance_X_B18_C.json` | `ChanceView` | the turn chance node: 52 cards, 3 dead, isomorphic cards with representatives; `postflop` `none` (UA1) |
| `line_X_B18_C_D8d_X.json` | `LineResult` | headers from the root to a turn node, `taken` filled |
| `nav_error_not_found.json` | `NavResult` | an unknown path: `status.code` `not_found`, `location` = the bad token |
| `category_defs.json` | `CategoryDefs` | v0.2 (W1): the hand category table (made categories, draw flags, draw classes; gui_contracts.md §4.2) |
| `v02_runouts_X_B18_C_Dstar_X.json` | `RunoutReport` | v0.2 seed: every turn card after `X/B18/C`, target OOP's check; strategy, values, equity |
| `v02_outline_root_d3.json` | `TreeOutline` | v0.2 seed: the template outline from the root, 3 levels (`D*` chance steps) |
| `v02_nav_line_freq_X_B18_C_D8d_X.json` | `NavResult` | v0.2 seed: `kLineFreq`, `line_freq` on every header |
| `v02_nav_categories_X_B18_C_D8d.json` | `NavResult` | v0.2 (E6, real classifier): `kCategories` at the turn node `X/B18/C/D8d` (`made_category`, `draw_flags` per combo, display suits) |

The `v02_*` seeds were **composed** by W1 from v0.1 queries on the stub (`tools/dump_fixtures/compose_v02.cpp`:
one `navigate` per card or line node), in the shapes E9's `runouts()`, `outline()` and `kLineFreq` return
(gui_contracts.md §4.3–§4.4). Since E9, `dump_fixtures` writes them from `Solution::runouts`, `outline` and
`navigate(kLineFreq)` and they are byte-identical to the compositions (`dump_fixtures --composed DIR` still
writes the compositions; `tests/api/test_api_e9.cpp` compares the two on the stub and the real engine).
`engines.json` has `caps.runouts: true` since E9. Since W1 every header carries `line_freq` (-1 = not
computed). Related
hand-written v0.2 fixtures: `tests/fixtures/categories/vectors.json` (E6's board suite) and
`tests/fixtures/store/` (the Store's JSON, validated against `schemas/gs.store.v1.json`).

## JSON form

- Keys are the C++ field names (snake_case).
- Enums are lower-case strings of the C++ enumerator without the `k`: `JobState::kRunning` → `"running"`,
  `NodeKind::kTerminalFold` → `"terminal_fold"`, `Code::kInvalidArgument` → `"invalid_argument"`,
  `Performance` → `"background"|"balanced"|"max"`.
- `Status` is always present: `{"code": "ok", "message": "", "location": ""}`.
- Vectors are JSON arrays in C++ order: per-hand data is `rows × 1326` row-major in the engine's combo order
  (`{2c,2d}` = 0 … `{Ah,As}` = 1325); `present` is 0/1 bytes; cards are indices `4 × rank + suit`
  (`2c` = 0, `As` = 51). Empty vectors mean "not requested" (docs/design/nodeview.md).
- `Capabilities.save_modes` is the bitmask `1 << SaveMode`.
- Sentinels are kept: `actor`, `taken` and `representative` are -1 when absent, `eta_s` is -1 when unknown,
  `line_freq` is -1 when not computed, a runout report's `average.card` is -1.

## Provenance and regeneration

W0 seeds come from the synthetic stub backend (`src/api/stub`): an S3-shaped tree on QsJh2h (33% flop
bet, no flop raise; 75% turn/river bet, 3x raise), hash-based strategies that converge with the iteration
count, and synthetic but self-consistent values. The **shapes and semantics** are the contract; the
numbers are not solver output. E5 regenerates the files from the real engine with the same tool:

```
cmake --build build --target dump_fixtures
./build/dump_fixtures tests/fixtures/api            # stub or real, whichever gpusolver_api links
```

The dump is **byte-reproducible**: the default engine id `hu_postflop_fixtures` runs fixed 10-iteration
batches with simulated time (8 ms per iteration; `JobCoreOptions::fixed_batch` /
`simulated_ms_per_iteration`), so iterations, strategies, timings and log lines do not depend on the machine
load, and a rerun leaves `git diff` empty. The running snapshot is taken at exactly iteration 40; if the
poller misses it the tool exits 1 instead of writing another iteration. Range-level values in the nav
fixtures use the matchup weights of docs/design/nodeview.md §5.
