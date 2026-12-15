# TR1 + TR3 Design: Practice Engine (`gs::practice`) and Scoring / AIVAT

Status: active design, 2026-12-14. Implements packages **TR1** and **TR3** of `docs/design/trainer.md`
(including exact 3-way postflop `mw3_postflop` and 3-way blueprint projection from `mw3.md` / `bp3_flop.md`,
which landed after `trainer.md`).

## 1. Library Layering & Boundaries

- **`gpusolver_practice`** (`src/practice/`, namespace `gs::practice`): static library built inside
  `cmake/GpusolverAPI.cmake` right below `gpusolver_api`. Links `gpusolver_session`, `gpusolver_spot`,
  `gpusolver_gsol`, `gpusolver_nav`, `gpusolver_hu`, `gpusolver_mccfr`, `gpusolver_mw3`, `gs_mccfr_rules`,
  `gs_abs`, `gs_equity`, `gs_poker`, `gs_platform`. Never links `gpusolver_api` (no cycles).
- **Public facade** (`include/gpusolver/api/practice.hpp`, `src/api/practice_api.cpp`, plus `Solution::hand_row`
  in `include/gpusolver/api/engine.hpp` / `types.hpp` / `src/api/facade.cpp`):
  - Pure std + `gpusolver/api/*.hpp` headers (verified by `gpusolver_api_header_check_practice`).
  - Every function/method is `noexcept` (verified by `gpusolver_api_noexcept_check`).
- **CLI** (`tools/isolver/cmd_practice.cpp`): consumes only `include/gpusolver/api/practice.hpp` and
  `engine.hpp` (`isolver practice --solution F [--postflop DIR] --hands N --hero solver|random|fold`).

## 2. TR1 Components (`src/practice/`)

1. **`Solution::hand_row(path, combo, want_values)`**:
   - Default implementation on `SolveBackend::hand_row` slices `node()`.
   - Fast overrides on `PreflopBackend`, `Flop3Backend`, `HuBackend`, `LoadedSolution`, `Mw3Backend` avoid
     1,326-wide scatter and return a single combo's strategy row (plus optional EV/action EV and SE).
2. **Dealer (`src/practice/dealer.{hpp,cpp}`)**:
   - Seeded Philox (`gs::mccfr::RngStream`, deterministic per `(session_seed, hand_index)` or `hand_seed`).
   - Full-deck partial Fisher-Yates or weighted-range Walker alias sampling with card removal.
   - Flop-set drawing using `gs::api::flop_weights` (natural frequency renormalised) or uniform.
   - Exact marginal combo probabilities for hole-card AIVAT baselines (`seat_marginal_probs`).
3. **Strategy Sources (`src/practice/source.{hpp,cpp}`)**:
   - Unified `gs::practice::Source` interface over all six engine/source types:
     `kPreflop`, `kPushfold`, `kBlueprintPostflop`, `kExactHu`, `kExactMw3`, `kAbstractMw3` (plus
     `kEquitySettlement`).
   - Fast cached-tree `SolutionSource` over `Solution::hand_row` + `SolveBackend` queries, plus optional
     direct fast-path snapshot (`PreflopPracticeSnapshot`) from `PreflopBackend` so 100k-hand hero=solver
     simulations run in seconds.
4. **Table State Machine (`src/practice/table.{hpp,cpp}`)**:
   - Supports `kPostflopDrill`, `kPreflopDrill`, and `kEndToEnd` with `kFixed` or `kRotating` hero seats.
   - Walks the solution's exact tree (`legal` = children; hero picks an index; bots sample from `probs`).
   - In `kEndToEnd`, switches at flop roots via `Solution::project` + canonical `spot_key` (with
     `spot_suit_map` permutation) → exact HU / exact 3-way / abstracted 3-way → blueprint postflop fallback →
     equity settlement.
   - Always labels every decision with its source (`"exact"`, `"blueprint"`, `"preflop"`, `"pushfold"`,
     `"3-way, exact"`, `"3-way, abstracted"`, `"settled at equity"`).
5. **Hand Records & Exports (`src/practice/format.{hpp,cpp}`)**:
   - Canonical JSON record (`gs.hand/1`), replayable from seed.
   - Generic online-poker plain-text hand history export (zero third-party product names).

## 3. TR3 Scoring & AIVAT (`src/practice/scoring.{hpp,cpp}`)

1. **Actual**: exact chips won via `gs::settle_pots` (side pots, odd chips, rake), or exact equity /
   blueprint leaf value at preflop-drill flop roots.
2. **All-in adjusted**: when all remaining live seats are all-in before the river, enumerates all
   `C(52 - used, 5 - board_cards)` completions and averages exact `settle_pots` payoffs.
3. **AIVAT (unbiased control variate)**:
   - Hole-card baseline (when exact marginal dealing weights and exact root EVs are available):
     `V_root(hero_combo) - E_deal[V_root]`.
   - Every chance node (flop/turn/river deal, all-in runout): `V(after) - E_cards[V(x)]`, using the exact
     same deterministic value estimator `V` on actual and counterfactual outcomes.
   - Every bot decision: `V(chosen) - sum_a sigma_bot(a) * V(a)` (exact bot probabilities).
   - **No correction on hero decisions**: hero's EV loss stays in the result.
   - On river nodes: exact known-hands subtree walk under the source's strategies; on earlier streets:
     exact check-down completion value + one-step lookahead (matching MC12b's `aivat.cpp`).
4. **EV loss per hero decision**: `ev_strategy - ev_chosen` (exact on `hu_postflop`/`mw3_postflop`, sampled
   with SE on MCCFR sources).
5. **Session aggregates**: streaming Welford mean/variance (`bb/100`, 95% CI, `aivat_variance_factor`) and
   breakdowns by seat, pot type, street, and source.
