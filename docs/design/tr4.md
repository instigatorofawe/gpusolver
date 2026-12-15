# TR4 Design: Flop-Set Solving, Lean Saves (`SaveMode::kLean`), and Preset Subsets

Status: active design, 2026-12-14. Implements package **TR4** of `docs/design/trainer.md` (§7.4, §10, Decision 10)
and establishes the first slice of the resumable Job Queue.

## 1. Lean Saves (`SaveMode::kLean`)

- Additive `SaveMode::kLean` (`"lean"`) in `include/gpusolver/api/types.hpp`.
- **`hu_postflop`** (`src/gsol/gsol.{hpp,cpp}`, `src/gsol/hu_solution.cpp`, `src/session/hu_backend.cpp`):
  - Writes `strategy/{flop,turn,river}` quantized to **8-bit (`kind = 2`, largest-remainder summing to 255)**,
    `layout.quant = "u8"`, `save_mode = "lean"`, and required sections only (`tree`, `hands`, `boards`,
    `summary/root`), omitting heavy optional sections (`values/*`, `summary/nodes`, `summary/turns`).
  - Readable by both `LoadedSolution` (`solution_open`) and TR2's arena-free `LeanPostflopSource`.
- **`mw3_postflop`** (`src/mw3/mw3_backend.cpp`):
  - Writes `strategy/{flop,turn,river}` as dense 8-bit (`kind = 2`, `k` `uint8_t`s summing to 255 per hand),
    `layout.quant = "u8"`, `save_mode = "lean"`.
  - Readable by both `Mw3Backend::load` and TR2's `LeanPostflopSource`.
- **`Store`** (`src/store/library.cpp`, `src/store/search.cpp`): indexes `"lean"` files cleanly and supports
  `mode:lean` in search queries.

## 2. Preset Flop Subsets (`25`, `49`, `95`, `184`, `all`)

- `src/practice/flop_subsets.{hpp,cpp}`, exposed via `gs::api::flop_subset_presets()` and
  `gs::api::flop_subset_preset(id, out)` in `include/gpusolver/api/practice.hpp`.
- Deterministically generated over all 1,755 Waugh-canonical flops (`gs::poker` / `S_4` canonicalization) by
  texture stratification (`Pairedness × Suitedness × HighCardClass × Connectedness`) with exact stratum weights
  summing to `1.0` (matching the 22,100-flop natural texture distribution without any third-party tables).

## 3. Resumable Flop-Set Batch Runner (`gs::api::FlopSetJob`)

- Implemented in `src/api/flopset_api.cpp` (in `gpusolver_api`, orchestrating `Job`, `Solution::project`,
  `Job::save`, and optional `Store::add_file`).
- Solves either:
  1. A postflop spot template (`FlopSetRequest::spot_json`) with `start.board` substituted per flop, OR
  2. A blueprint flop root (`blueprint_file` + `blueprint_path` + optional `blueprint_tree_json`) projected per
     flop via `Solution::project` (supporting both 2-way `hu_postflop` and 3-way `mw3_postflop`).
- Persists `<out_dir>/flopset.json` (`schema: "gs.flopset/1"`) atomically after every flop; `--resume` skips
  every `"done"` flop whose `.isol` exists on disk and continues from the remaining flops.
- `stop()` halts the active `Job` cleanly at the next batch boundary and writes the manifest so progress is never
  lost.

## 4. CLI (`isolver batch`)

- `tools/isolver/cmd_batch.cpp` (public `gpusolver/api/*.hpp` headers only):
  - `isolver batch --spot SPOT.json [--subset 25|49|95|184|all|@FILE] -o DIR [options]`
  - `isolver batch --blueprint BP.isol --path PATH [--tree TREE.json] [--subset ...] -o DIR [options]`
  - `isolver batch --resume DIR [options]`
  - Graceful Ctrl-C cancellation + manifest persistence + `--json` summary output.
