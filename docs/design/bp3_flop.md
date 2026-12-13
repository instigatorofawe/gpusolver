# 3-Way Blueprint Flop Workflow: Projection, Evaluation, and Linked Exact Solves

Extends the heads-up blueprint-to-exact bridge (MC11, `docs/design/mc11.md`; UA2, `docs/design/ua2.md`) and three-way abstracted postflop blueprints (MC14, `docs/design/mc14.md`; UA4, `docs/design/ua4.md`) to **three-way flop roots** of `nlhe_mccfr` blueprints, connecting them end-to-end with the exact 3-way postflop engine (`mw3_postflop` / `Mw3Solver`), library indexing (`gs::api::Store`), sampled + exact quality measures (`mc14_threeway blueprint-eval`, `isolver eval`, `Solution::evaluate_flop`), and the GUI's linked "Solve This Flop Exactly" workflow (`AppModel`, `Workspace`, link bar, and Compare with Blueprint).

## 1. Where the code is

| Layer | Component | Files |
|---|---|---|
| Spot & keys | `postflop_root_spot_n()` optional custom tree + tiered rake; version-3 suit-canonical 3-seat `spot_key_of(MultiwaySpot)` & `spot_suit_map()` | `src/spot/spot.{hpp,cpp}`, `src/spot/spot_key.{hpp,cpp}`, `include/gpusolver/api/poker.hpp`, `src/api/bridge.cpp` |
| Store & container | `Store::index_solution()` for `mw3_postflop` `.isol` (`tree/mw`, 3-seat `OOP`/`MID`/`IP` roles, `summary/root.metrics`) & 3-way `.ispot`; `solfile::read_info()` hint | `src/store/library.cpp`, `src/gsol/gsol.cpp` |
| Blueprint backend | `TemplateNodeMeta` & 3-way `AbstractRootPolicy`; `PreflopBackend::project()`, `projected_node_mw()`, `abstract_policy()` | `src/session/solve_backend.hpp`, `src/mccfr_engine/preflop_backend_impl.hpp`, `src/mccfr_engine/preflop_backend_bridge.cpp` |
| Exact 3-way backend | Minimal `"derived_from"` JSON object option & provenance persistence in `mw3_postflop` | `src/mw3/mw3_backend.{hpp,cpp}` |
| Evaluators | Bucket-callback `FlopGame` constructor; sampled 3-way evaluator (`evaluate_sampled_flop3`, `check_mw3_policy_parity`); exact `Mw3Solver` T1/T3 + sampled evaluator (`evaluate_flop_mw3`) | `src/mccfr_engine/flop_game.{hpp,cpp}`, `src/mccfr_engine/bp3_eval.{hpp,cpp}`, `src/api/flop_eval.{hpp,cpp}`, `src/api/flop_eval3.cpp`, `cmake/GpusolverAPI.cmake` |
| CLI tools | `mc14_threeway blueprint-eval` (alias `blueprint`); `isolver eval` & `--project` 3-way support | `tools/mccfr/mc14_threeway.cpp`, `cmake/GpusolverMccfr.cmake`, `tools/isolver/cmd_eval.cpp` |
| App core | `three_seat_pot_view()`, 3-way `exact_solve_applies()`, `ExactLinkInfo::is_three_way()`, `library_exact_solves(..., seat_count)`, 3-seat `RootValues`, `AppModel` linked 3-way exact solve + `c16` preflight + Compare with Blueprint | `src/app/live_seats.{hpp,cpp}`, `src/app/exact_solves.{hpp,cpp}`, `src/app/app_model.hpp`, `src/app/app_model_exact.cpp` |
| GUI shell | Remove `analysis.solve_exact` from heads-up-only menu gating & UA4 gate | `apps/isolver/document.cpp`, `apps/isolver/gate_ua4.cpp` |
| Tests | Engine/API/Store/Evaluator tests & App-core end-to-end linked workflow tests | `tests/mccfr_engine/test_bp3_flop.cpp`, `tests/mccfr_engine/test_mc14_blueprint.cpp`, `tests/app/test_app_bp3.cpp`, `tests/app/test_app_ua2.cpp`, `tests/app/test_app_ua4.cpp` |

> **Scope boundary on `src/mw3/`:** A sibling workflow owns full `src/mw3/` enhancements. Only `src/mw3/mw3_backend.{hpp,cpp}` were touched here, solely to accept the optional `"derived_from"` object in engine options and write it into live and saved `provenance.derived_from`.

---

## 2. API Projection, Suit-Canonical Keys, Path Translation, and Store Indexing

### 2.1 Projecting a 3-way flop root (`Solution::project`)

`PreflopBackend::project(const ProjectQuery& q)` accepts any flop decision `<preflop line>/D<flop>` (or a postflop node below it) whose flop root has **2 or 3 live seats** (4+ live seats still return `Code::kUnsupported`). For a 3-way flop root:

1. **Ranges (`[OOP, MID, IP]`):** Reads the three live seats' preflop reaching ranges at the flop root in postflop seat order, strips combos colliding with the dealt flop, and formats them into the projected 3-seat spot. As in MC11, preflop-folded players' card-removal effects are ignored; each seat's `combos[i]` reports its post-blocker combo sum.
2. **Stacks, pot, and rake (`spot::postflop_root_spot_n`):** Each live seat gets its chips behind capped at the largest other live seat's stack (`min(own_behind, max_other_behind)`), its preflop commitment (plus antes), and the line's starting pot. Tiered rake (`game.rake.cap_tiers`) is resolved for the 3-player flop (`saw_flop == 3`) into a flat `game.rake.cap` so `check_multiway()` sees an exact single cap.
3. **Tree selection:**
   - When `ProjectQuery::tree_json` is empty, uses the root's `tree.postflop` entry (explicit `when.players == 3` sizes, or `spot::kCoarseThreeWayTree` when matched by a player-agnostic entry). If the root has no `tree.postflop` entry (`nd.postflop < 0`), projection fails unless `tree_json` is supplied.
   - When `ProjectQuery::tree_json` is non-empty, projects using that custom 3-way sizes tree even if `nd.postflop < 0`, setting `blueprint_tree = false` and `derived_from.tree = "chosen"`.
4. **Suffix validation (`PreflopBackend::projected_node_mw`):** If `q.path` extends below `<preflop line>/D<flop>`, the postflop suffix is validated step-by-step against the compiled `spot::MultiwayTree` (checking chance cards against board collisions, seat prefixes against the acting seat, and action tokens against legal children) and canonicalized into `Projection::projected_path` (or `"-"` at the flop root).
5. **Provenance (`derived_from`):** Emits the `gsol_format.md §3.1` provenance object with:
   - `"kind": "mw3_flop_projection"`
   - `"seats"` (blueprint seat indices) and `"seat_ids"` (`[OOP, MID, IP]`)
   - `"path"` (canonical `<preflop line>/D<flop>` with sorted flop), `"root"`, `"board"`
   - `"solution_id"`, `"source_spot_key"`, `"engine"`, `"iteration"`, `"abstraction"`, `"tree"` (`"blueprint"` or `"chosen"`)
   - `"translation": {"prefix": "<root_path>", "suit_map": [0, 1, 2, 3]}`

### 2.2 Suit-canonical 3-seat `spot_key` and `spot_suit_map`

Previously (MC14 §3.1), 3-seat postflop spots hashed their normalized JSON directly without suit canonicalization, so isomorphic flops (e.g., `QsJh2h` vs `QdJc2c`) produced distinct keys and could not share cached exact solves.

`spot::spot_key_of(const MultiwaySpot&, const std::string& normalized_json)` now canonicalizes 3-seat spots using the same version-3 scheme as heads-up spots:

1. Strips dead board combos from all three seats' ranges.
2. Computes `canon::canonicalize_board(mw.board, /*ordered_streets=*/false)` and its `board_stabilizer`.
3. Over every permutation `stab[i] ∘ cb.suit_perm` in the board stabilizer, selects the permutation minimizing the 3-tuple of permuted live ranges lexicographically (`range_vec_less`).
4. Substitutes the canonical board and minimal range strings into the normalized spot JSON and hashes `"3:" + sha256_hex(canonical_json).substr(0, 32)`.

`spot::check_multiway()` and `spot::spot_key()` both compute this suit-canonical key, and `gs::api::spot_suit_map(from, to)` now works seamlessly for 3-seat spots (returning the suit permutation mapping `from`'s board and all three ranges onto `to`, or `kInvalidArgument` if keys differ). `to_projected_path()` and `to_blueprint_path()` require no changes to handle 3-way paths because action tokens match node-for-node and deal cards pass through `suit_map`.

### 2.3 Store indexing and `mw3_postflop` provenance

* **`mw3_postflop` engine (`src/mw3/mw3_backend.{hpp,cpp}`):** Accepts optional `"derived_from"` (JSON object) in `EngineOptions::engine_json` (validated in `parse_mw3_engine_json` and published in `mw3_engine_info().options_schema_json`), persists it as top-level `provenance.derived_from` in both live `provenance_json()` and saved `.isol` files (without duplicating it under `provenance.options`).
* **Library indexing (`src/store/library.cpp`):** `Store::index_solution()` now indexes `game == "mw3_postflop"` `.isol` containers (3 seats, required sections `tree/mw`, `hands`, `summary/root`), assigning seat roles `OOP` / `MID` / `IP`, reading root node metadata from `tree/mw`, and falling back to `summary/root.metrics` for `exploitability_pct` and `exploitability_chips`. 3-seat `.ispot` files are also keyed via `check_multiway()`.

---

## 3. Blueprint Quality Measures: Sampled + Exact `Mw3Solver` Lift

### 3.1 Exporting the 3-way abstract policy

`session::AbstractRootPolicy` (`src/session/solve_backend.hpp`) was extended with:
- `int players = 2`
- `std::vector<TemplateNodeMeta> mw_nodes` (lightweight mirror of `spot::MwNode` — kind, street, player, num_children, parent, action, and 3-seat commitments — avoiding a `session -> spot` dependency cycle)
- `single_bucket` callback `(int street_slot, Hole, const Card* board) -> uint16_t`
- `num_actions(uint32_t node)` helper

`PreflopBackend::abstract_policy()` exports 3-way flop roots by copying the `MultiwayTree` template metadata and every decision node's per-bucket average strategy rows under the backend lock. `mccfr::nlhe::check_mw3_policy_parity(tree, policy)` verifies node-for-node equality (size, kind, street, player, child count, parent, action, and all 3 commitments) before evaluation.

### 3.2 Sampled abstract-game evaluator (`bp3_eval`)

`mccfr::nlhe::evaluate_sampled_flop3(const spot::MultiwaySpot&, const session::AbstractRootPolicy&, SampledEval3Options)` evaluates any 3-way `AbstractRootPolicy` on its projected spot without needing an exact solver in RAM:

1. Constructs `FlopGame` using its new bucket-callback constructor (reusing the blueprint's live bucket function without reloading a `gs.abs/1` file).
2. Verifies tree/policy parity via `check_mw3_policy_parity()`.
3. Wraps `FlopGame` in `SampledFlopGame(game, opts.deals, opts.seed)` and runs `mccfr::evaluate_exact()` on the blueprint's average strategy.
4. Returns deterministic per-seat EVs (`value[3]`), sampled best-response values (`best_response[3]`), per-seat gains (`gain[3]`, `gain_pct[3]`), `nash_conv`, `nash_conv_pct`, and `mean_gain_pct = nash_conv_pct / 3.0`.

Because best responses are computed per `(node, bucket)` over a finite sample of deals, sampled gains are upward-biased and shrink as `deals` increases; reports always include `deals` and `seed`. This evaluator runs in milliseconds on arbitrary tree and range sizes, serving both as a fast companion measurement and as the OOM fallback when `Mw3Solver` exceeds RAM.

### 3.3 Exact 3-way evaluator (`evaluate_flop_mw3` via `Solution::evaluate_flop`)

When `Solution::evaluate_flop(FlopEvalQuery)` encounters a 3-way blueprint root (`pol.players == 3`), `src/api/flop_eval.cpp` dispatches to `gs::api::detail::evaluate_flop_mw3()` (`src/api/flop_eval3.cpp`), producing a `gs.flop_eval/1` report:

1. **3-player bucket suit-isomorphism check (`iso_bucket_mismatch_3p`):** Before enabling suit isomorphism in `Mw3Solver`, checks that `pol.board_buckets` is invariant under every turn and river suit swap produced by `mw3::next_card_outcomes_3p()`. If a bucket map is not suit-invariant (e.g., `synthetic:mod`), isomorphism is automatically disabled and `projection.isomorphism_note` explains why.
2. **Memory preflight & automatic `c16` / OOM fallback:** Estimates `f32` and `c16` arena sizes via `mw3::estimate_mw3_memory()` plus river hand-rank table overhead (`boards[2] * sum(num_hands) * 4`).
   - If `f32_bytes <= avail`: solves in `f32`.
   - Else if `c16_bytes <= avail`: automatically enables `compressed_16bit = true`.
   - Else (`c16_bytes > avail`): skips exact solve (`exact`, `t1`, `t2`, `t3` set to `null`, `exact_skipped_reason` populated) and returns a 16,384-deal `sampled` report (`blueprint_exploitability_pct = sampled.mean_gain_pct`).
3. **Exact solve:** Builds `Mw3Solver` with the projected spot's resolved `RakeRule`, `use_isomorphism`, `compressed_16bit`, and `num_threads`, and iterates DCFR in steps of `clamp(iters / 4, 5, 50)` until `mean_gain_pct <= target_pct` or `max_iterations`. Records `exact` (`exploitability_pct` = mean gain % pot, `nash_conv_pct`, per-seat `value`, `br`, `game_value`, convergence `trace`).
4. **T1 — zero-bias lifted blueprint evaluation & exact 3-way L1:**
   - `Lift3` lazily caches per-(street, board) bucket arrays and expands each template node's bucketed strategy to all unabstracted hands in `Mw3Solver`.
   - `T1Walk3` traverses every `(node, board)` instance of `MultiwayTree × Mw3Layout` (weighting isomorphic board representatives by multiplicity). At each decision node, before overwriting the solver's strategy, it computes exact 3-way compatible opponent-pair weights per hero hand via 52-card inclusion-exclusion (`joint_compat_3p`) and accumulates reach-weighted L1 distance `Σ_a |blueprint - exact|` per street (`flop`, `turn`, `river`, `all`) under the exact profile.
   - Calls `solver.set_average_strategy(n, b, bp)` for every decision instance, then invokes `solver.evaluate()` and `solver.root_values()` to obtain exact, unabstracted, zero-bias 3-way EVs, per-seat best-response gains (`gain_chips`, `gain_pct`), exact `nash_conv_pct`, and `exploitability_pct = nash_conv_pct / 3.0`.
5. **T2 & T3 & sampled companion:**
   - `t2` is `null` with `t2_note: "richer best responder (T2) is heads-up only"`.
   - `t3.seats` reports per-hand-class root EV differences (`ev_blueprint_bb - ev_exact_bb`) for all 3 seats, weighted by each hand's 3-way compatible reach (`wp[i] * joint_compat_3p(...)`), including `mean_diff_bb`, `mean_abs_diff_bb`, `max_abs_diff_bb`, and `max_class`.
   - `sampled` includes a companion 4,096-deal abstract-game measurement (`evaluate_sampled_flop3`).

### 3.4 CLI entrypoints

* **`mc14_threeway blueprint-eval` (alias `blueprint`):**
  ```
  mc14_threeway blueprint-eval --solution FILE --path P [--sample N] [--seed S]
                               [--exact] [--target PCT] [--max-iters N]
                               [--threads T] [--abstraction FILE] [--no-isomorphism]
  ```
  Always prints the sampled 3-way evaluation; with `--exact`, also runs `Solution::evaluate_flop` and prints exact solve metrics, T1 lifted blueprint gains/NashConv/L1, and T3 per-seat EV diffs (or the OOM skip reason).
* **`isolver eval`:**
  - `--project` emits a `gs.spotdoc/2` with `"engine_id": "mw3_postflop"` and `"derived_from"` (`"kind": "mw3_flop_projection"`) for 3-way flop paths.
  - Default evaluation prints `exact` (mean gain + NashConv), `T1` (mean gain, mbb, NashConv, 3-seat gains, L1), `T3` (3 seats), and `sampled` lines (or JSON `gs.flop_evals/1`).

---

## 4. GUI Linked 3-Way Flop Solve Workflow

The app-core (`src/app/`) and shell (`apps/isolver/`) generalize UA2's linked exact solve workflow to 3-way blueprint pots while preserving the strict `gpusolver_app_include_check` boundary (only std, `gs::api`, `nlohmann/json`, and `app/*` headers in `src/app/`):

1. **Applicability & menu gating:**
   - `exact_solve_applies(const NodeView&)` (`src/app/exact_solves.cpp`) returns `true` for any answered postflop node of a preflop-rooted solution with `pot_players == 2` or `pot_players == 3` (flop, turn, river, post-fold 2-live nodes, fold terminals, and showdown terminals) that has a `/D<flop>` step on its path. Standalone 3-way solves (no `/D<flop>` step) and 4+ way pots remain excluded.
   - `apps/isolver/document.cpp` and `apps/isolver/gate_ua4.cpp` remove `analysis.solve_exact` from `heads_up_only_why()`, `menu_state()`'s HU-only suffix, and `UA4::heads_up_only_off()`. Runouts, the runout strip, and Node Locking remain heads-up-only.
2. **3-seat pot slicing (`three_seat_pot_view`):**
   - `src/app/live_seats.{hpp,cpp}` adds `three_seat_pot_view(const NodeView&)`, which extracts the 3 seats in `pot_seats` (in `[OOP, MID, IP]` order) from any N-seat blueprint node (e.g., 6-max) into a 3-seat `NodeView` at indices `{0, 1, 2}`: slicing per-seat 1326-combo arrays (`present`, `reach`, `ev`, `ev_se`, `equity`, `eqr`, `matchups`), per-seat summary vectors (`seat_combos`, `seat_ev`, `seat_equity`, `seat_eqr`, `stacks`, `committed`), and remapping `actor`, action seats, `live_seats`, and `pot_seats`.
3. **Linked solve lifecycle (`AppModel`, `src/app/app_model_exact.cpp`):**
   - **Off-thread lookup (`exact_lookup`):** Projects the blueprint path, reads the blueprint flop decision's root EVs, queries `library_exact_solves(store, spot_key, seat_count)` (filtering for `"mw3_postflop"` when `seat_count == 3`), and for 3-way projections runs `mw3_prefers_c16(spot_json)` via `gs::api::estimate()` to detect when `f32` exceeds available RAM while `c16` (`arena_c16_bytes + rank_bytes`) fits.
   - **New solve (`start_exact_solve`):** Routes 3-way projections (`is_three_way_spot(spot_json)`) to `engine_id = "mw3_postflop"` with `{"isomorphism": true, "derived_from": {...}}` (plus `"compressed_16bit": true` when `prefer_c16`), applies Settings' targets (`d.targets = settings_.current().targets()`), opens a new linked Browser window at `proj.projected_path`, enables autosave to the library's `Solutions` folder, and builds + starts solving automatically.
   - **Cache hits & suit-isomorphic relinking:** Session hits (open window first, then least exploitable saved file) and library hits by version-3 `spot_key` reopen without re-solving. For suit-isomorphic flops (`QdJc2c` hitting a saved `QsJh2h` solve), `spot_suit_map()` provides the permutation and `relink()` updates `ExactLink::link_json` so `to_projected_path()` and `to_blueprint_path()` translate both ways with the correct suits.
   - **Link bar & 3-seat root values:** `RootValues`, `set_blueprint_root()`, `set_exact_root()`, and `root_values_text()` support both 2-seat and 3-seat roots (`Root EV, blueprint (≈) → exact: SB x → y · BB ... · BTN ...`). `AppModel::link_bar()` surfaces 3-way copy and tooltips on both blueprint and exact windows.
   - **From Blueprint & Compare with Blueprint:** `open_blueprint_of()` translates the exact path back to the blueprint window. `compare_with_blueprint()` slices 3-way blueprint nodes with `three_seat_pot_view()` and permutes the exact node back to the blueprint's suits with `permute_node_suits(..., inverse_suits(suit_map))` (all 3 seat rows moved), aligning `[OOP, MID, IP]` for `CompareNodesModel`.
   - **Solve Further:** When a library hit is above Settings' `target_pct`, `solve_further()` continues a Full save in place or starts a fresh linked `mw3_postflop` solve for a Standard save (preserving or re-checking `compressed_16bit`).

---

## 5. Verification

### 5.1 Build & header/include checks

Built cleanly with **zero compiler warnings** (`-Wall -Wextra -Wshadow -Wundef`):
```
cmake --build build --target gpusolver_mccfr_tests gpusolver_mw3_tests gpusolver_app_tests mc14_threeway isolver dump_fixtures -j6
```
`gpusolver_app_include_check`: **Passed** (0.04 s) — no internal solver headers leaked into `src/app/`.

### 5.2 Automated test results

* **`gpusolver_app_tests app_bp3 ua2 ua4`:** **13/13 passed** (including `app_bp3_exact_solve_applies_and_pot_view`, `app_bp3_link_info_root_values_and_permute`, and end-to-end `app_bp3_three_way_linked_exact_solve`).
* **`gpusolver_mccfr_tests bp3 mc14`:** **27/27 passed** (5 new `bp3_*` tests + 22 `mc14_*` tests).
* **`gpusolver_tests api_spot api_store api_gsol`:** **20/20 passed**.
* **`ctest --test-dir build -R "mw3|app|mccfr|header_check|schema" --output-on-failure`:**
  - **61/61 runnable tests passed, 0 failed** (11 optional/data-gated tests skipped; #26 `gpusolver_mccfr_fixtures_reproduce` verified passing in 3.47 s after building `dump_fixtures`), including:
    - `gpusolver_mw3_tests` (Passed, 13.54 s)
    - `gpusolver_app_tests` (Passed, 61.07 s)
    - `gpusolver_app_include_check` (Passed, 0.04 s)
    - `gpusolver_mccfr_tests` (Passed, 305.56 s)
    - `gs_mccfr_tests` (Passed, 1.85 s) & `gs_mccfr_hu_tests` (Passed, 23.47 s)
    - All `gpusolver_api_header_check_*` and `gs_core_header_check_*` tests (Passed)

### 5.3 Smoke run (`mc14_threeway blueprint-eval` and `isolver eval`)

Fixture: 3-handed 500-chip blueprint (`SB`: `AA,KK,QQ,AKs`, `BB`: `QQ,JJ,TT,AQs`, `BTN`: `JJ,TT,99,KQs`, `6max_100bb` preflop rules, all-in 3-way postflop tree, `synthetic:mod:4,4,4`, 4 deterministic MCCFR rounds of 2,048 traversals, seed 7), evaluated at `R250/C/C/DQsJh2h` (pot 750, min stack 250):

**`mc14_threeway blueprint-eval --solution /tmp/bp3_smoke/bp3_smoke.isol --path R250/C/C/DQsJh2h --sample 4096 --seed 1 --exact --target 1.0 --max-iters 25 --threads 4`:**
```text
blueprint 3-way root R250/C/C/DQsJh2h  pot 750  min_stack 250  seats SB (2.3) / BB (2.9) / BTN (0.1) combos
sampled (4096 deals, seed 1, 0.01s): NashConv 311.81 chips (41.575% pot), mean gain 13.858% pot
  EV    (SB / BB / BTN):   729.61 /    57.38 /   -36.99 chips
  gain  (SB / BB / BTN):    70.08 /   195.59 /    46.15 chips (9.343% / 26.079% / 6.153% pot)
exact (25 iters, 0.44s, f32): mean gain 0.8331% pot, NashConv 2.4992% pot; EV 452.10 / 268.30 / 29.59
T1 lifted blueprint (0.15s): mean gain 19.6907% pot, NashConv 59.0720% pot; gains 12.2188% / 35.0354% / 11.8179% pot
  lifted EV: 725.07 / 66.94 / -42.01; L1 all 0.9379 (flop 0.9543, turn 0.8597, river 0.8109)
  T3 SB     mean_diff +2.7297 bb, mean_|diff| 2.7426 bb, max_|diff| 3.8601 bb (AA)
  T3 BB     mean_diff -2.0137 bb, mean_|diff| 2.0137 bb, max_|diff| 4.7440 bb (QQ)
  T3 BTN    mean_diff -0.7161 bb, mean_|diff| 0.7161 bb, max_|diff| 0.8545 bb (JJ)
```

**`isolver eval /tmp/bp3_smoke/bp3_smoke.isol --path R250/C/C/DQsJh2h --target 1.0 --max-iters 25 --threads 4`:**
```text
R250/C/C/DQsJh2h
  exact      0.8331 % pot (NashConv 2.4992 % pot) after 25 iterations (0.4 s)
  T1         blueprint exploitability 19.6907 % pot (1476.8 mbb), NashConv 59.0720 % pot; gains 12.2188 / 35.0354 / 11.8179 % pot; L1 0.9379
  T3 SB      mean EV difference +2.7297 bb, mean |difference| 2.7426 bb, largest 3.8601 bb (AA)
  T3 BB      mean EV difference -2.0137 bb, mean |difference| 2.0137 bb, largest 4.7440 bb (QQ)
  T3 BTN     mean EV difference -0.7161 bb, mean |difference| 0.7161 bb, largest 0.8545 bb (JJ)
  sampled    mean gain 13.8583 % pot, NashConv 41.5749 % pot; gains 9.3435 / 26.0786 / 6.1529 % pot (4096 deals, 0.01 s)
```

Consistency checks verified on the smoke output:
- Unraked 3-seat EVs sum to the 750-chip starting pot across all three evaluators (`sampled`: `729.61 + 57.38 - 36.99 = 750.00`; `exact`: `452.10 + 268.30 + 29.59 = 749.99`; `T1 lifted`: `725.07 + 66.94 - 42.01 = 750.00`).
- T3 per-seat `mean_diff` matches `(lifted_EV - exact_EV) / bb` (`+2.7297`, `-2.0137`, `-0.7161` bb, summing to `0.000`).
- `isolver eval --project` emits `gs.spotdoc/2` with `"engine_id": "mw3_postflop"` and `"derived_from.kind": "mw3_flop_projection"`.
