# PL7e: Key cards, PLO runouts with group focus, and Compare with Blueprint for PLO

Status: done, 2026-12-19 (merged to main; CI and the full sanitizer run green); every §6 recommendation accepted by the user the same day. Refines the PL7e row of `plo_ui.md` §10.2 against the code on
main (`1c9074dd`). Builds on PL7a-d (`pl7.md`).

## 1. What plo_ui.md planned, and what the code says now

`plo_ui.md` §10.2 lists five items for PL7e. Checked against main:

| Item | Assumed | Found | Here |
|---|---|---|---|
| Key cards tab (§4.7) | a `holds` group key and a 13 × 4 tab | no `holds` key in `query_hands` (`src/api/hand_query.cpp` lists 18 keys) | §2, as planned |
| Runouts group focus (§4.8) | the Runouts window works for PLO; only "Focus" is missing | **the whole Runouts window is off for PLO.** `Solution::capabilities()` sets `runouts` for hold'em only (`src/api/facade.cpp:288`), because `detail::runout_report` reads 1,326-combo node views (`src/api/v02_queries.cpp:109`). `hu_postflop_omaha` node views have none. | §3: make the report hand-space aware first, then add focus |
| Compare Nodes on HandClassTable (§4.8) | before / after / diff per group row | Compare Nodes' only source is the snapshot taken before locks apply (`Workspace::apply_locks`). `hu_postflop_omaha` has `node_locking = false`, so a PLO document never has a "before". The other source is **Compare with Blueprint** (PLO4 blueprint ↔ exact flop solve), disabled for PLO in `document.cpp:695`. | §4: Compare with Blueprint for PLO; Compare Nodes keeps a clearer reason |
| Solve-dialog estimates from the real engine | the stub's estimate is shown | already real: `estimate_omaha` (`src/spot/omaha_engine.cpp:263`) gives bytes, and `plo_exact_solve_block_reason` uses them. No engine fills `Estimate::est_ms_per_iteration`, hold'em included. | §5: closed, time estimate moves to the engine follow-ups |
| PLO group locks "if an engine adds them" | | no engine does | out of scope |

## 2. Key cards (PL7e-1)

**API (additive, `hand_query.hpp` / `hand_query.cpp`).**
- New group key **`holds`**: one row per card of the deck not on the board, multi-membership (`overlapping =
  true`, as `flag`), row key `holds:Ah`, label "A♥", order = card index. A row's hands are the seat's hands
  holding that card; aggregates (reach-weighted strategy, EV, Eq, EQR, %range, hand count) as for any group row.
- Valid at every node with a hand space, hold'em included (NLHE combos are 2-card hands); dead board cards give
  no row. `holds` may only be the single level of a chain (as `flag`); `within` accepts `holds:Ah` so Hover /
  pin can list the hands.
- Cost (the open `plo_ui.md` §10.3 item): one pass over the seat's hands adding each hand's aggregates to its 4
  (or 5 / 6) card rows: about 4 × 211,876 adds on a PLO4 flop. Target ≤ 16 ms per query on the real engine;
  measured in the test that adds the key (Mac and box CPU), reported, not gated.
  *Measured (PL7e-1, `pl7e_holds_cost`, box CPU, one run each, the box shared with other builds):* 211,876 hands,
  10.2 ms with the Key cards tab's fields (freq + EV) and 14.4 ms with all fields; 15.2 / 18.2 ms under a
  concurrent GUI build. The Mac was not measured (no Mac runs during PL7e).

**App core (`src/app/key_cards.{hpp,cpp}`, new, toolkit-free).**
- `KeyCardsModel` builds a 13 × 4 grid (`GridModel`, ranks A→2 across, suits ♠♥♦♣ down, the Runouts window's
  matrix) from one `query_hands` call with `group_by = ["holds"]` under the hand view's filter.
- Cell: the StrategyCell bands of the hands holding that card (or the heat of the active value mode); board cards
  are dead (card glyph, `GridColors.blocked`); a card no hand of the seat holds after the filter is "not in range".
- Corner: the **change against the whole range** of the chosen action's frequency, in points ("+12", "−4"); the
  chosen action is the action filter's if one is set, else the most aggressive action. In value modes (EV, Eq,
  EQR) the corner shows the change of the mean instead (in the mode's unit).
  *As built (PL7e-1):* Strategy+EV shows the change of the mean EV, not the action's frequency: that mode's
  other grids put EV in the corner, and with the frequency it would draw the same grid as Strategy. Range and
  Compare EV are value modes here too (the change of the mean weight in points, of the EV difference in the
  number format's unit). A seat that does not act shows its share of the range, as the Top two grid does. The
  action filter is the Browser's chips: Esc, Clear and navigation drop it, and the corner goes back to the most
  aggressive action, in both grids of Double Grid.
- Built variant-neutral: nothing reads `plo/1` or 4-card hands, so the NLHE Blockers view (`kBlockersView`,
  gui.md §2.9) can use it later. **NLHE stays unchanged in PL7e** (decision 4).

**GUI.** A fourth tab "Key cards" in the PLO hand view's `PkTab` strip and `View ▸ Hand Layout` (⌃⌘4, re-checked
against the command catalog), postflop nodes only (at preflop every card is held by about the same share, so the
tab is hidden). StrategyGrid as is: 52 cells, so no new component; label strips (PL7b) for ranks and suits.
- Hover: the tiles and Hands tab list the card's hands (`within = holds:Ah`), as for a Classes row.
- Click: pins; **⌘-click adds `Ah` to the filter** as the PL2 hand text `{Ah***}` (plo_ui.md says "click adds";
  a plain click pins everywhere else, so the filter action moves to ⌘-click and the context menu: decision 5).
  ⇧-click is a plain click here (the hand views keep no multi-selection).
- Context menu: Filter to hands holding A♥ · Filter to hands without A♥ · Copy row (TSV); all three only on a
  card some hand of the seat holds under the filter (not on board cards or "not in range" cards).
- Double Grid: Key cards may be either side (as built: both grids show Key cards, one per seat, as Top two and
  Made × draw do). Cells are at most 1.4 × as tall as wide and the suit strip is one control wide, so the
  13 × 4 grid stays readable in narrow halves.

## 3. PLO runouts and group focus (PL7e-2)

**Engine-side report (`src/api/v02_queries.cpp`).** `runout_report` gains a hand-space path used when the node
views carry no 1,326-combo arrays:
- per next card `c`, the child `NodeView`'s range-level aggregates (action freqs, action EV averages, seat EV, Eq,
  EQR and the seat hand counts), which PLO node views already have (ActionSummary uses them);
- the row weight = the chance node's reach without the hands holding `c`, from one `query_hands` call per seat at
  the chance node with `group_by = ["holds"]` (§2): reach(all) − reach(holds:c), per seat, without per-hand
  arrays on the API (as built the weight is the product of the two seats' marginals, which leaves out the card
  collisions between the seats' hands: see the as-built notes).
- `Solution::capabilities()` then sets `runouts` for heads-up postflop backends whose `hand_tables` is set
  (exact PLO); the PLO4 blueprint's postflop nodes keep it off (sampled, bucketed; `variant_backend.cpp:444`).
- No isomorphism in `hu_postflop_omaha` (`caps.isomorphism = false`), so every card is its own child; a "No
  rivers" save has no river children and the report says so with the existing per-row unavailable state.

**App and GUI.** With the capability on, the Runouts window (⇧⌘H) and the runout strip work for PLO as they are
(`RunoutsModel`, the 13 × 4 matrix, per-card metrics). `plo_runouts_disabled_reason` stays for the blueprint.
- **Group focus** ("Focus: <pinned row>"): when a HandClassTable row, Top two or Made × draw cell, or Key cards
  cell is pinned, the Runouts window offers "Focus: Top set · Nut FD". Each next card then shows that group's
  metrics: one `query_hands` per next card at the child node with `within` = the pinned row's key and
  `group_by = []` (one aggregate row): 48 calls of about ≤ 16 ms each, filled progressively under the progress
  bar, cancelled on navigation (`QueryQueue` epochs, as PL7b).
- A group's hands change with the card (hands holding the card drop out), so the focus row also shows "N hands"
  per card. Its tooltip says so.
- Focus is available for NLHE too, with the same code: NLHE's pin is a grid cell (a class), whose `within` is the
  class key. No NLHE change otherwise (decision 3).

*As built (PL7e-2):*
- The row weight is the product of the two seats' marginals, (reach₀ − holds₀(c)) × (reach₁ − holds₁(c)), from
  the `holds` rows. It ignores card collisions between the two seats' hands, as the per-seat reach does. The
  target frequency of a path past the deal (`X/X/D*/X`) is the same product ratio at the target, capped at 1.
- `hu_postflop_omaha` node views carry seat EV only at the root, so the report takes a target's EV, equity and
  action EVs from `query_hands` totals (one call per seat) whenever the view lacks them, and only when both seats
  answer. A card whose navigate says `kNotFound` / `kUnsupported` (a "No rivers" save) is an unavailable row.
- The capability rule is in `Solution::capabilities()` (`!preflop`, ≤ 2 seats, `hand_tables`, not
  `card_abstraction`, not `sampled`): the exact stub (`hu_postflop_omaha_stub`) gets runouts too (the gate uses
  it); the engine catalog's own caps (`capabilities_omaha.json`) are unchanged.
- `runouts_plo4.json` comes from the real `hu_postflop_omaha` (the pl5 turn spot, 20 iterations).
- The NLHE focus reads the class's combos from each target's 1,326-combo `NodeView` (`kReach | kStrategy`, plus
  values / equity), because the hold'em engine serves no `query_hands`; one query per card as for PLO.
- The focus query carries the Browser's filter and custom groups; the focus is latched when turned on (the PLO
  pin clears on navigation, a click on a runout card included) and stays until the chip turns it off or the
  solution changes; the queries stop while the window has no report and restart when it has one again. The
  focus column is "Hands" for PLO and "Combos" for NLHE.
- *Review fix (membership):* "within = the pinned key at the child node" re-read board-dependent keys (made,
  draw, flag, equity / EV buckets, a board-relative filter) on every card's board, so a turn draw had 0 hands
  on every river and made classes grew. `HandTableQuery` gains **`within_at`** (additive): `within`, the filter
  and the custom groups select the hands at that node, and the rows aggregate the selected hands still present
  at `path`. The focus sets `within_at` = the node the row was pinned at (the Browser's), so a group is the
  pinned hands less the ones holding the card, as the tooltip says, for every key. A pin made past the deal (at
  a river root) is that node's group: its hands never hold the Browser's own card. `hu_postflop_omaha` and the
  exact stub serve it (both views index one hand list); the blueprint answers kUnsupported at `"within_at"`.
- *Review fix (preempted cards):* each card's query takes the solution's watermark when it starts, so a
  navigation (or a live solve's Browser refresh) preempts only the card in flight. A preempted card is sent again
  (up to 8 times in a row); it is never shown as an answer: past that it stays loading ("47 / 48 cards") until
  the next request of the same focus (a new report, the offer, the chip) sends it again.
- *Review fix (a seat that does not act):* focusing a group of the seat that does not act at the target (Double
  Grid's second grid, or the seat rows) keeps the acting seat's whole-range action frequencies and action EVs
  (weighted by the group's cards), shows the group's EV / equity in its own seat's column, and the caption adds
  "the focused seat does not act here: actions are the acting seat's whole range".
- *Review fix (offer):* a click's label and seat only name that click's pin; a drill-in pin (double-click,
  Drill into, the Filter-row fallback) uses the hand view's row label and seat. The Runouts table keeps its sort
  column when the focus column comes or goes (sorted by the focus column: back to the default).

## 4. Compare with Blueprint for PLO (PL7e-3)

- Enable `analysis.compare_blueprint` for PLO4 when the document has an exact link (PLO4 blueprint → exact flop,
  PL7a's "Solve this flop exactly"; single-raised-pot flops are refused for exact PLO, so in practice 3-bet-pot
  flops and turn roots). `analysis.compare_nodes` stays off for PLO with the reason **"Compare Nodes
  compares a node before and after node locks; this engine does not support node locks."** instead of "not
  available for this game".
- **Compare table on HandClassTable** (app core `src/app/plo_compare.{hpp,cpp}`, GUI in the Compare window): both
  sides answer `query_hands` with the same chain and filter; rows are joined by group key. Columns per row: Hand ·
  %Rng (before / after) · per-action freq before → after (Δ in points) · EV before / after / Δ. The Δ columns use
  the diverging heat of `CompareMode::kEvDiff`. Default sort: largest absolute strategy shift first (the NLHE
  `kStrategyDiff` meaning, per group row).
- The blueprint side is bucketed: its group rows are reach-weighted averages over buckets, so the caption "The
  blueprint's hands in a bucket share a strategy (≈)" shows (the existing wording).
- The seat-level and action-level deltas (`seat_deltas`, `action_deltas`) are range-level and work for PLO as
  they are; only the per-combo grids (`before_grid`, `after_grid`, `diff_grid`) are replaced by the table.
- As built (PL7e-3): the table shows up to 6 action columns (the band order's first six; Copy's TSV has all) and a
  Shift column (the row's largest absolute frequency change, the default sort); the Strategy / EV / Diff mode
  buttons are hidden in the PLO form. A seat change queries both sides again off the UI thread (gate step
  `pl7e-compare-seat`); closing the window releases both solutions, and a seat change after the blueprint window
  closed is refused with "open the blueprint first".
- PLO4 blueprints serve hand tables but no node views postflop (`navigate` is `kUnsupported` there). The blueprint
  side's range-level node is then built from `query_hands` totals (`plo_range_node`): per seat over the whole range
  (no filter, no drill-down scope, as `navigate`'s node), for the blueprint's own seat numbers (the link's
  `seat_ids` looked up in the blueprint's spot seats, `plo_blueprint_seats`), with seat EV / equity only when the
  tables carry them (else "–").
- The filter (and custom group expressions) is in the exact solve's suits; the blueprint side gets it with every
  suit named in a PL2 part carried through the inverse of the link's suit map (`plo_filter_in_suits`), so
  `Ah***` selects the same hands on both sides of a canonical-suit blueprint.
- Each side is one page of at most 5,000 top-level rows by reach. When a page is cut (`total_rows` larger), rows
  the other side's page lacks are left out rather than shown one-sided, and the heading reads "N of M groups (the
  first 5,000 by reach of each side)".
- The gate step lives in `apps/isolver/gate_pl7e_compare.cpp` (key 2680, its own registration), so PL7e-1's
  `gate_pl7e.cpp` does not conflict.

## 5. Solve-dialog estimates

Closed for PLO: the memory figure and the 0.8 × RAM refusal already come from `estimate_omaha`. A **time**
estimate is missing for every engine (`est_ms_per_iteration` is never set). That belongs with the engine
follow-ups, calibrated from the PL4g / PL4k timing runs on the box once the GPU is free, not with PL7e.

## 6. Decisions (each recommendation accepted by the user, 2026-12-19)

1. **Runouts for PLO.** Make `runout_report` hand-space aware so the Runouts window and strip work for exact PLO
   (needed before group focus means anything). *Recommended:* yes, in PL7e. Alternative: drop runouts from PL7e.
2. **Compare for PLO.** Compare with Blueprint (PLO4 blueprint vs exact flop) on HandClassTable; Compare Nodes
   stays off with a reason naming node locks. *Recommended:* yes.
3. **Group focus for NLHE too**, since it is the same code. *Recommended:* yes.
4. **Key cards for NLHE (the Blockers view).** *Recommended:* not in PL7e; the component is ready for it.
5. **Key cards click.** Plain click pins (as every other cell); ⌘-click and the context menu filter. plo_ui.md
   said "click adds `Ah` to the filter". *Recommended:* pin on click.
6. **Solve-dialog estimates.** *Recommended:* close the item (memory is real already); time estimates become an
   engine follow-up after the box timing runs.

## 7. Packages, tests and order

| Package | Content | Size | Depends |
|---|---|---:|---|
| PL7e-1 Key cards | `holds` key + cost test; `KeyCardsModel`; tab, menu, ⌃⌘4, hover / pin / ⌘-click / menu; gallery page 8 entry; gate `pl7e-key-cards` | 0.25 | — |
| PL7e-2 PLO runouts + focus | hand-space `runout_report`, capability; group focus (PLO and NLHE); C7 fixture `runouts_plo4.json` from the stub's real successor; gates `pl7e-runouts-focus`, `pl7e-runouts-focus-pins` (review) | 0.3 | PL7e-1's `holds` |
| PL7e-3 Compare with Blueprint | gating and reasons; `PloCompareModel`; compare table; gate `pl7e-compare-blueprint` | 0.15 | — |

Total **0.7 cycles** (plo_ui.md had 0.6, before the runout report was known to be missing).

- App-core tests in `tests/app/test_app_pl7e_*.cpp` (`TEST(app_pl7e_<what>)`); API tests next to
  `pl6x_api_edge_cases_and_spec_additions`; all on the stub engines plus one real `hu_postflop_omaha` turn spot
  small enough for CI (≤ 300 MB: the RAM lesson of fix/ci-red).
- The gate steps register in a new `apps/isolver/gate_pl7e.cpp` (self-registered, order key after `gate_pl7`).
- NLHE invariance as in PL7: NLHE grids, tabs and the Runouts window pixel-identical except the focus control.
- Order: PL7e-1 first (PL7e-2 uses `holds`), PL7e-3 in parallel with both. Run as one workflow (implement →
  review → fix per package), then integrate and merge after CI (box CPU + CUDA ctest, Mac GUI gate).
