# NodeView semantics (contract C5, text part)

Status: **text frozen in W0**; E2 pins the numbers in tests against a brute-force evaluator on small spots
solved by `RefSolver` / `CpuSolver` (tests/api/test_node_values.cpp); the JSON fixture with those numbers for
`HandMath` / U4 comes with E5's real-engine fixtures (gui.md Appendix E, E2-5). Applies to `gs::api::NodeView`, `NavResult`, `ChanceView`, `LineResult`
(include/gpusolver/api/types.hpp) and their Swift mirrors (`NodeSnapshot`, …) from every source: live job,
loaded file, later the database. Consumers: U4a, U4b, E7a, `HandMath`, the fixtures (C7).

## 1. Units

- **Chips**, as doubles/floats, in the spot's chip unit (`game.chip_unit`, default 1). Amounts in
  headers (`pot`, `stacks`, `committed`, `Action.street_to`, `Action.total_commit`) are integers.
- All amounts are **relative to the spot root**: `pot` = the spot's starting pot (`start.pot`, which
  already contains the pre-spot money) plus everything put in since the root. `committed[s]` is what seat
  `s` has put in since the root plus its share of `start.committed` (rounded to chip units in headers);
  `stacks[s]` is what seat `s` has behind.
- Percentages are fractions in [0, 1] in data (`action_freq` 0.4467 = 44.67%); the UI formats them.
- `Action.pot_fraction`: a bet is size / pot before the bet; a raise is raise-to / pot after calling
  (gui.md §2.13). Colour and size bucket derive from (kind, pot_fraction), never from the list position.
- **Rake** (E15): EVs are after rake when the spot has rake; ranges' EVs then sum to the pot minus the
  expected rake. Without rake (v0.1 default) they sum to the pot.

## 2. Hand order and shapes

- Per-hand arrays are **1326 combos in the engine's order**: lexicographic by (lower card, higher card) with
  card index `4 × rank + suit` (2c = 0 … As = 51), so `{2c,2d}` = 0 … `{Ah,As}` = 1325 (combos.hpp).
  This differs from Pio's UPI order (`2d2c 2h2c 2h2d …`); converters (export, UPI) map it.
- Matrices are row-major `rows × 1326`: `reach`, `ev`, `equity`, `eqr`, `matchups` have one row per seat
  (`seats.size()`); `strategy` and `action_ev` have one row per action of the actor (`header.actions`).
- Arrays are in **display suits** even when the node resolved through an isomorphic card (node_paths.md
  §2); `resolved_path` names the solved instance.
- An **empty** vector means "not requested or not available" (fields bitmask, decision vs non-decision node);
  it is never a zero-filled stand-in.

## 3. `present` and blocked hands

- `present[s × 1326 + c]` = 1 if combo `c` is in seat `s`'s range at this node with non-zero reach **and**
  does not conflict with the board (display cards). 0 otherwise.
- Values of non-present combos are unspecified (the grid shows "not in range" or the board-blocked hatch;
  HandMath never sums them). `reach` is exactly 0 for blocked combos.
- `reach[s][c]` = initial range weight × the product of seat `s`'s own strategy probabilities along the path
  (no chance probabilities, no opponent strategy). `seat_combos[s]` = Σ reach over present combos (weighted
  combos, a 0.5 weight counts half).

## 4. Strategy and frequencies

- `strategy[a][c]`: the **average** strategy of the actor for combo `c` and action `a`; rows sum to 1 for
  present combos. At iteration 0 it is uniform.
- `action_freq[a]` (combo frequency, Pio's default): reach-weighted share of the actor's combos taking
  action `a` = Σ_c reach·strategy / Σ_c reach. This is also `NodeHeader.action_freq` in line headers.
  It deliberately uses **reach alone**, not the matchup weights of §5 that the value aggregates use.
- `action_freq_real[a]` (real frequency, v0.2 / E2b): the same, weighted additionally by each combo's
  opponent matchups (`matchups[actor][c]`: opponent reach compatible with the combo, i.e. card removal).
  Filled from v0.1 by the engine navigator (E3; the matchup weights are computed anyway for the values), empty
  from sources without matchups. The UI labels which one is shown.
- `action_combos[a]` = Σ_c reach·strategy (weighted combos taking the action).
- `iteration` = the iteration of the strategy snapshot (the job's iteration when the query was served).

## 5. Values: EV, per-action EV, equity, EQR

- **EV convention** (Pio's [Pio S4]): `ev[s][c]` = chips combo `c` of seat `s` expects to **win from the pot
  as it stands at this node**, counting future bets and calls by both players; folding = 0. Money already in
  the pot is not "own money": a hand that checks down a 100-chip pot with 60% equity has EV 60.
  E2 pins inner nodes, including the **uncalled-bet** case: at a node where seat `s` faces a bet, the bet is
  in `pot`, and the bettor's EV includes getting it back when the opponent folds.
- **Range-level weights** (the normalization of postflop-solver and `RootValues`): every range-level
  value aggregate weights combo `c` of seat `s` by
  `w[s][c] = reach[s][c] × matchups[s][c]`, where `matchups[s][c]` = Σ of the opponent's reach over the
  opponent combos compatible with `c` and the board (card removal). Both seats' weights then describe the
  same joint distribution of hand pairs (Σ_c w[0][c] = Σ_c w[1][c]), so the range averages are consistent.
  Plain reach weighting is **wrong** for values: on the C9 golden river spot it gives seat EVs 72.55 +
  26.44 = 98.99 for a 100-chip pot (card removal), while the matchup weights give 74.08 + 25.92 = 100.
  (`matchups` as a per-hand output field is v0.2 / E2b; the weights are computed internally from v0.1. The
  E2 HU backend already fills it when `kMatchups` is requested.)
- `action_ev[a][c]` (actor only): EV of combo `c` if it takes action `a` here and follows the average
  strategy afterwards; Σ_a strategy·action_ev = ev[actor][c]. Fold = 0.
- `action_ev_avg[a]`: average of `action_ev[a]` over the actor's present combos **taking the action**,
  weighted by `w[actor][c] × strategy[a][c]`. Then Σ_a f_a · action_ev_avg[a] = seat_ev[actor] with
  f_a = Σ_c w·strategy[a] / Σ_c w (the matchup-weighted frequency, `action_freq_real` from v0.2). 0 when no
  combo takes the action.
- `equity[s][c]`: showdown share against the opponent's range **at this node** (reach-weighted, card removal
  applied), board as dealt so far, all runouts equally likely; in [0, 1]. Ties count half.
- `eqr[s][c]` = ev / (equity × pot); undefined (NaN-free: 0) when equity = 0. v0.2 (E2b).
- `seat_ev[s]` = Σ_c w[s][c]·ev[s][c] / Σ_c w[s][c]; `seat_equity[s]` likewise with `equity`;
  `seat_eqr[s]` = seat_ev[s] / (seat_equity[s] × pot) (0 when the equity is 0). With these weights
  Σ_s seat_ev[s] equals the pot at the node (with rake: the pot minus the expected rake), and at the root `seat_ev` equals
  `RootValues.game_value` (solver.hpp) exactly, up to float summation order. v0.1 acceptance ("Root EVs
  equal root_values()") checks this identity.
- **MES and exploitability** are progress metrics (`Progress.metrics`), not per-node fields. They use the
  same pot-share convention as `seat_ev`: `ev_seat<s>` = `RootValues.game_value[s]`, `mes_seat<s>` =
  `Solver::best_response_values()[s] + starting pot / 2` (the engine's best-response values are relative to
  half the starting pot), so `mes_seat<s>` ≥ `ev_seat<s>` and `exploitability_chips` =
  `Solver::exploitability()` = ((mes_seat0 − ev_seat0) + (mes_seat1 − ev_seat1)) / 2, postflop-solver's
  definition, the mean best-response gain. Without rake Σ_s ev_seat = starting pot, so this equals
  (mes_seat0 + mes_seat1 − starting pot) / 2; **with rake** (E15) Σ_s ev_seat = starting pot − expected rake
  and that shorter form would be too low by half the expected rake (negative near equilibrium), so producers
  must use `Solver::exploitability()` (docs/design/rake.md §1). gs.sol/1 `summary/root` stores the same
  numbers (gsol_format.md §4.5).

- **Implementation (E2, `include/gpusolver/node_values.hpp`).** `ValueEvaluator` turns the engine's
  counterfactual values into these units: `ev[c] = cfv[c] / matchups[c] + starting pot / 2 + commit[s]`
  at the node, where `cfv` is in chips × opponent reach (the engine's payoff / N and the 1/K chance factors
  undone) and `matchups[c]` uses the opponent's reach at the node. `action_ev` uses the same base, so
  Σ_a strategy·action_ev = ev holds per hand. Flop and turn nodes are captured in one average-profile
  traversal per player (`Solver::average_cfv`, cpu / hybrid; ref uses a generic recursion), then converted
  at pass time into EV rows and weight rows `w` (reach × matchups of the **pass's** profile), so a stale
  read returns exactly the pass's `ev`, `action_ev`, `seat_ev` and `action_ev_avg` (§6), with seat EVs
  summing to the pot; river nodes are
  evaluated on demand per board from the current average strategy (their `values_iteration` is the current
  iteration once a pass exists). `equity` sums `showdown_sweep_f64` over every runout (non-isomorphic,
  1/44 per turn card, 2/(45·44) per flop runout pair). Verified against an independent hand-pair brute force
  on river, turn and flop spots (`api_values_*_brute_force`), equal to `root_values()` at the root, and
  equal with capture and generic evaluation under isomorphism. Equity and matchups need no value pass;
  without a pass (and with stale values allowed) the EV fields are empty. Payoffs are rake-aware (E15):
  the evaluator's fold and showdown payoffs take the rake as the engine's do, so the seat EVs sum to the
  pot minus the expected rake (`api_values_raked`). Exploitability with rake uses the long form above
  (fixed in progress, `summary/root` and saved metrics: fix_rake_expl.md).

## 6. Staleness and estimation flags

- Values come from a **value pass** (one solve iteration of work under the average strategy), run at
  Stop / Finish, on Refresh, and when a query asks `allow_stale_values = false`. `values_iteration` is the
  iteration of that pass; 0 = no pass yet (value vectors are empty).
- `values_stale` = values exist but `values_iteration < iteration` (solving continued). The UI shows
  "values @ it N" and the Refresh affordance; strategy and reach are always current. The value fields
  (`ev`, `action_ev`, `seat_ev`, `action_ev_avg`) of a stale read are exactly those of the pass at
  `values_iteration`, weighted with that pass's reach × matchups; `equity`, `seat_equity` and `matchups`
  follow the current reach like the strategy.
- `values_estimated` = values come from an approximate evaluator (`Capabilities.exact_values = false`,
  e.g. a strategy-only file model in v0.3 or an MCCFR engine); the UI prefixes "≈".
- A loaded Standard file (v0.1) recomputes values on open (E7a) and reports `values_stale = false`.
- **v0.1 coverage (E3 / E7a, until E2's value pass):** values exist at the spot root only (from
  `Solver::root_values()`, through `nav::ValueSource`); at other nodes the value vectors and `seat_ev` /
  `seat_equity` / `seat_eqr` / `action_ev_avg` are empty. E2 implements `nav::ValueSource` for every node; the
  1326 scatter, display-suit permutation and range aggregates above are already in place.
- A loaded file's strategies are the u16-quantized ones (≤ 1/65535 per action), so `present` may drop combos
  whose reach was below one quantization step (gsol_format.md §5).

## 7. Headers, lines and chance nodes

- `NodeHeader.kind`: decision, chance, terminal_fold, terminal_showdown. `actor` = -1 except at decisions.
- `NodeHeader.board`: display cards dealt so far (3 on the flop, 4 on the turn, 5 on the river).
- `LineResult.nodes` / `NavResult.line`: headers from the root to the node inclusive, one per node on the
  path (chance nodes included). `taken` = index of the action taken at that node on this line (-1 at the
  last node and at chance nodes; the W0 stub set 0 at chance nodes, the engine navigator follows this text);
  `action_freq` filled at decisions.
- `ChanceView.cards`: all 52 cards in card-index order; `dealt` (a legal, solved card: representative ==
  card), `isomorphic` (legal, solved through `representative`), `dead` (on the board or dealt earlier on the
  path; representative -1). `street` is the street the card starts.

## 8. Errors

Every result carries `Status`. Navigation errors: `kNotFound` (unknown token; `location` = the token),
`kInvalidArgument` (malformed path; `location` = the offset or token), `kCancelled` (below the watermark),
`kStale` (the job was rebuilt or closed). A failed result has empty data.
