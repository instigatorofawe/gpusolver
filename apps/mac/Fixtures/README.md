# C7 fixtures: JSON seeds of the C1 value types

These files feed SwiftUI previews, `MockEngine` (SuiteCoreTesting) and the Swift tests without the
engine. They are the C1 structs (`include/gpusolver/api/types.hpp`) written field by field as JSON.

| File | C1 type | Content |
|---|---|---|
| `api/engines.json` | `EngineInfo` | the `hu_postflop` registry entry (capabilities, metric definitions) |
| `api/progress_ready.json` | `Progress` | after Build, state `ready`, the build log |
| `api/progress_running.json` | `Progress` | mid-solve at iteration 40: metrics, trace, ETA |
| `api/progress_finished.json` | `Progress` | finished at iteration 370 (accuracy reached), stop reason, value pass done |
| `api/nav_root_ready.json` | `NavResult` | root at iteration 0 (uniform strategy, no values) |
| `api/nav_root.json` | `NavResult` | root after the solve, all fields (`kStrategy`…`kEquity`) |
| `api/nav_X_B18.json` | `NavResult` | OOP facing a bet (fold / call), line of 2 |
| `api/nav_X_B18_C_D8d.json` | `NavResult` | first turn decision through an isomorphic card: `resolved_path` `X/B18/C/D8c` |
| `api/chance_X_B18_C.json` | `ChanceView` | the turn chance node: 52 cards, 3 dead, isomorphic cards with representatives |
| `api/line_X_B18_C_D8d_X.json` | `LineResult` | headers from the root to a turn node, `taken` filled |
| `api/nav_error_not_found.json` | `NavResult` | an unknown path: `status.code` `not_found`, `location` = the bad token |

## JSON form

- Keys are the C++ field names (snake_case). Swift decodes them with `.convertFromSnakeCase`
  (`FixtureCodec.Wire*` mirrors each struct one to one).
- Enums are lower-case strings of the C++ enumerator without the `k`: `JobState::kRunning` → `"running"`,
  `NodeKind::kTerminalFold` → `"terminal_fold"`, `Code::kInvalidArgument` → `"invalid_argument"`,
  `Performance` → `"background"|"balanced"|"max"`.
- `Status` is always present: `{"code": "ok", "message": "", "location": ""}`.
- Vectors are JSON arrays in C++ order: per-hand data is `rows × 1326` row-major in the engine's combo order
  (`{2c,2d}` = 0 … `{Ah,As}` = 1325); `present` is 0/1 bytes; cards are indices `4 × rank + suit`
  (`2c` = 0, `As` = 51). Empty vectors mean "not requested" (docs/design/nodeview.md).
- `Capabilities.save_modes` is the bitmask `1 << SaveMode`.
- Sentinels are kept: `actor`, `taken` and `representative` are -1 when absent, `eta_s` is -1 when unknown.
  `FixtureCodec` turns them into Swift optionals.

## Provenance and regeneration

W0 seeds come from the synthetic stub backend (`src/api/stub`): an S3-shaped tree on QsJh2h (33% flop
bet, no flop raise; 75% turn/river bet, 3x raise), hash-based strategies that converge with the iteration
count, and synthetic but self-consistent values. The **shapes and semantics** are the contract; the
numbers are not solver output. E5 regenerates the files from the real engine with the same tool:

```
cmake --build build --target dump_fixtures
./build/dump_fixtures apps/mac/Fixtures/api            # stub or real, whichever gpusolver_api links
```

The dump is **byte-reproducible**: the default engine id `hu_postflop_fixtures` runs fixed 10-iteration
batches with simulated time (8 ms per iteration; `JobCoreOptions::fixed_batch` /
`simulated_ms_per_iteration`), so iterations, strategies, timings and log lines do not depend on the machine
load, and a rerun leaves `git diff` empty. The running snapshot is taken at exactly iteration 40; if the
poller misses it the tool exits 1 instead of writing another iteration. Range-level values in the nav
fixtures use the matchup weights of docs/design/nodeview.md §5.

`apps/mac/Packages/SuiteKit/Sources/SuiteCoreTesting/Fixtures` is a symlink to this directory, bundled as a
resource (`Fixtures.directory`). SuiteCoreTests `FixtureTests.decodeAll` decodes every file.
