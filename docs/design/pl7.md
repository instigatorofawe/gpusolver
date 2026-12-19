# PL6x + PL7: PLO GUI Implementation Notes

This document summarizes the implementation of **PL6x** (API & backend query extensions) and **PL7a–d** (PLO Setup, Browser Hand Views, Filters/Explorer/Graph, and PLO Range Editor), following `docs/design/plo_ui.md` (with all §10.1 recommendations accepted).

## 1. Architecture & Invariants

- **Capability & `HandSpace`-driven detection**: All PLO UI switches read `Solution::hand_space()`, `NodeView::hand_space`, and `Capabilities` (`hand_tables`, `card_abstraction`, `runouts`, `node_locking`, `variants`, `limits`) rather than engine IDs.
- **NLHE invariance**: Hold'em documents render identically to before—no Game/Limit row on NLHE Setup, no Classes / Top two / Made × draw tab strip on NLHE Browser, no label strips on NLHE `StrategyGrid`, and unchanged NLHE `HandFilter` / `RangeSheet`.
- **Clean boundaries**: `src/app/` includes only standard headers, `gpusolver/api/*`, `nlohmann/json`, and `app/*` (`gpusolver_app_include_check`); all Slint UI files use design tokens exclusively (`isolver_token_lint`); all `gs::api` functions remain `noexcept` (`gpusolver_api_noexcept_check`).

## 2. PL6x API & Backend Additions

| Area | Files | Key Additions & Fixes |
|---|---|---|
| Public API headers | `include/gpusolver/api/types.hpp`, `engine.hpp`, `poker.hpp`, `hand_query.hpp` | `Solution::hand_space()`, `NodeView::hand_space`; `HandTableField` leaf bits (`kFeatures`, `kNutRank`, `kStraightOuts`, `kBlocks`); `HandTableRow` leaf fields (`order2`, `made_category`, `draw_class`, `draw_flags`, `nut_rank`, `straight_outs`, `blocks`, `blocks_per_seat`); `HandFilterSpec` / `HandTableQuery::filter_spec`; `range_macros(variant)`; `preflop_class_of_hand(variant)` (Waugh `RoundIndexer({4})` order); `pot_limit_max` (`__int128` overflow-safe). |
| Query engine | `src/api/hand_query.cpp`, `src/api/plo_poker.cpp`, `src/api/facade.cpp` | Leaf feature/nut-rank/straight-outs/blocker computation; per-`(node, iteration)` `eqq:<n>` bin cache in `HandQueryCache`; lossless 64-bit `order` / `order2` & `leaf` propagation for `flatten = true`; `iso_board` `"×N"` multiplicity labels; `"action_reach:<i>"` sibling re-sort key; quoted `"custom group"` filter references; `Code::kNotFound` for stale `custom:`/`custom1:` `within` tokens; shortest round-trip `fmt_edge` and `±infinity` sentinels in `parse_value_range` (handles fractional, scientific, and near-equal edges without `llround` UB). |
| Solver backends | `src/session/omaha_backend.cpp`, `src/mccfr_engine/variant_backend.cpp`, `src/mccfr_engine/preflop_backend.cpp`, `src/spot/spot.cpp`, `src/spot/omaha_engine.cpp` | Active-key-only value/category triggering and `opp_total_reach`/`values_key` in `OmahaBackend`; board-local unique-bucket scanning and zero-reach filtering for preflop-folded seats in `VariantBackend::query_hands`; `nlhe_mccfr` advertises `caps.hand_tables = true`; full `seats[].range_weights` (`iso_f32_b64`, 16,432 Waugh-order float32s) validation & loading in `check_spot` / `HuSpot` / `omaha_hand_sets`. |
| Stub engines & fixtures | `src/api/stub/omaha_stub.{hpp,cpp}`, `src/api/registry.cpp`, `tools/dump_fixtures/*`, `tests/fixtures/plo/api/*` | Deterministic `hu_postflop_omaha_stub` and `hu_postflop_omaha_stub_blueprint` engines using PL2 `HandSet`, `OmahaBoardClassifier`, and `gs::query_hands`; generated C7 fixtures `category_defs_plo1.json`, `capabilities_omaha.json`, `query_hands_plo4_blueprint.json`. |

## 3. PL7a–d App-Core & GUI Views

- **PL7a — Game Chooser & Setup (`src/app/game_chooser.*`, `spot_setup.*`, `tree_tab_model.*`, `preflop_tab_model.*`, `workspace.*`, `app_model_exact.cpp`, `apps/isolver/tree_tab.*`, `ui/tree/tree_overlays.slint`)**:
  - PLO4 / PLO5 / PLO6 postflop and PLO4 blueprint game kinds, Game/Limit rows, pot-limit preview (`pot_limit_max`), PL betting-cap radio & `cap_mode`, state-4 info diagnostics, pot-limit presets.
  - Off-thread 150 ms debounced `QueryWorker` range counting with 300 ms `"counting…"` indicator and instant parse-only diagnostics (`SpotSetup::check_fast` + UTF-8 error-span back-mapping).
  - SRP-flop refusal and `0.8×` available-RAM guard enforced consistently across `TreeTabModel`, `Workspace::can("solver.go")` / `go()`, and `AppModel::link_bar()` / `solve_flop_exactly()`.
  - `PreflopTabModel` hides NLHE 2-card card abstractions on PLO4 blueprints and uses pot-limit wording in `postflop_note()` and `cap_line()`.
- **PL7b — Browser Hand Views (`src/app/browser_model.*`, `grid_model.*`, `hand_table_model.*`, `plo_browser.*`, `apps/isolver/browser_views.*`, `plo_hand_table_model.*`, `document.cpp`, `ui/browser/plo_hand_views.slint`, `views.slint`, `views_state.slint`)**:
  - Three hand layouts: **Classes** (virtualized `ListView` `HandClassTable` with fixed row height, zero nested repeaters, 20,000-row expand-all cap, default strongest-first sibling sort, action-filter `action_reach:<i>` re-sort, frozen sort while solving with unfreeze on finish/Refresh, stale `root_within` / `pinned_key_` `kNotFound` recovery), **Top two** (13×13 `StrategyGrid`), and **Made × draw** (`StrategyGrid` with row/column label strips).
  - Paged **Hands** tab (`ComboDetail` with `"hand"` column, Key / Nut rank / Outs columns, blueprint `"Hands in a bucket share a strategy (≈)"` caption, `EV·<action>` sorting), K-card hover tiles with Key chips, `"Removes X.X% of <opp>'s range"` blocker readout, and `"Frequencies vs one hand"` `TopFreqBox`.
  - Full PLO support for all 8 `ViewMode`s (including `kRange` mean weight, `kCompareEv` action A/B selector, `HeatLegend`, `values_estimated` `~` + greying), Double Grid (`⌥⌘G`) on Top two / Made × draw, PLO-specific context menus for grids & `HandClassTable`, off-thread Copy Range, CSV/TSV export, and disabled-command reasons (`analysis.compare_nodes`, `analysis.compare_blueprint`, `analysis.runouts`, `analysis.node_locking`).
  - Lifetime & async safety: `BrowserModel::query_hands_async` stamps navigation epochs (eliminating `QueryQueue` watermark collisions) and cancels superseded lane tasks before execution; `BrowserViews::detach()` and `~BrowserViews()` detach `PloHandTableSlintModel` before `PloBrowserState` teardown and guard all callbacks on `ws_`.
- **PL7c — Browser Filter, Range Explorer & Distribution Graph (`src/app/filter_set.*`, `range_explorer.*`, `range_graph.*`, `ui/browser/range_explorer.slint`)**:
  - Unified PL2 + category filter grammar (`combine_plo_filters`, variant-aware `plo_filter_display_expression` & `plo_picks_expression`, suit-class chips with all-active reset, UTF-8 suit normalization, `LiveFilterEditor::commit()` error/draft clearing, synced dual PLO filter fields).
  - Multi-seat narrowing via `panel_seats(node)` in both PLO Range Explorer and DistributionGraph; Flags group filtered strictly to `group == "flag"`.
- **PL7d — PLO Range Editor (`src/app/plo_range_sheet.*`, `apps/isolver/ui/tree/tree_overlays.slint`)**:
  - Top two 13×13 paintable grid + expandable Pairs → Suits Class tree (fixed `TouchArea` Z-order for disclosure triangles, variant-specific PLO4/5/6 patterns), Top-X% / From–To rankings (all ranking inputs disabled when unavailable on PLO5/6), debounced off-thread counting, `invert()` handling `@0` erased terms, read-only node weight `changed()` tracking, and `Store as weights` (`iso_f32_b64` in Waugh `RoundIndexer({4})` order) round-tripping through `TreeTabModel::close_sheet(true)` (preserving swapped seats) and `check_spot()`.

## 4. Verification & Test Coverage

- **API & Backend (`gpusolver_tests`, `gpusolver_mccfr_tests`)**: `tests/test_plo_query.cpp` (`pl6x_api_edge_cases_and_spec_additions`) and `tests/mccfr_engine/test_pl6x_variant_query.cpp` (`pl6x_variant_preflop_query_hands`, `pl6x_variant_blueprint_postflop_query_hands`, `pl6x_variant_three_seat_folded_seat_and_plo5`).
- **App-Core (`gpusolver_app_tests`)**: `tests/app/test_app_pl6_filter.cpp`, `test_app_pl6_hand_table.cpp`, `test_app_pl7_setup.cpp`, `test_app_pl7_views.cpp`, `test_app_pl7_filter_range.cpp`, and `test_app_pl7_fixes.cpp` (covering all 17 regression & edge-case scenarios including `.ispot`/`.gsol` round-trips).
- **Components, Shell & Gate (`isolver_components`, `isolver_shell_tests`, `isolver_token_tests`, `isolver_gui`)**:
  - Gallery page 8 (`"PLO hand views"`) in `apps/isolver/ui/gallery.slint` & `apps/isolver/component_gallery.cpp`.
  - Headless input-path tests (`isolver_components_input`) for `StrategyGrid` label strips and `HandClassTable` pointer/treegrid keyboard navigation.
  - Self-registered GUI gate `apps/isolver/gate_pl7.cpp` (order key `2600`, all 11 `pl7-*` checks).
  - Static checks: `isolver_token_lint`, `gpusolver_app_include_check`, `gpusolver_api_header_check_*`, `gpusolver_api_noexcept_check`.

## 5. Remaining PL7e Deferrals

Per `docs/design/plo_ui.md §10`, the following items are intentionally deferred to PL7e / later milestones:
- **Key cards** grid layout (postflop board-card interaction grid).
- **Runouts** group-focused hotness breakdown on PLO nodes.
- **Compare Nodes** side-by-side diff on `HandClassTable`: done in PL7e-3 (pl7e.md §4) as Compare with Blueprint for PLO (`analysis.compare_blueprint` with an exact link); `analysis.compare_nodes` stays off on PLO with "Compare Nodes compares a node before and after node locks; this engine does not support node locks."
- **PLO Node Locking** (exact-solve & blueprint lock editor over PLO hand classes; currently capability-gated).
- **PLO5 / PLO6 preflop hand rankings** (Top-X% controls remain disabled with explanatory message when `rankings(variant)` is empty).
- **Postflop category tokens inside PL2 syntax** (`#top_set`).
