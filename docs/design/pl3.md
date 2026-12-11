# PL3: pot-limit betting in TreeConfig / ActionTree

Package PL3 of the PLO roadmap (plo_scope.md §8.2; contracts plo.md §2.1, §5.2, §5.3). Built 2026-12-09 on
branch `wf/pl3`. Scope: the pot-limit maximum in every postflop tree builder, `game.limit: "pl"` through
the spot layer, the heads-up engine and the three-seat builder, plus the PV1 tests. The preflop rule compiler
(PL3r) is not part of it. A preflop-rooted spot with `"pl"` is refused.

## 1. The rule

The largest bet or raise-to is the pot after calling (plo_scope.md §2.3):

    max_to = pot_before_the_street + 3 · prev        (heads-up: pot_start + 2·prev + prev)
    max_to = min(max_to, stack)

Here `prev` is the street bet faced (0 when opening). Three seats: `base_pot + 3 · mb`, where `base_pot` is the
pot without the street bets of the actor and the bet faced (`pot_now − mine − mb`). This counts dead money and
earlier callers once. One function holds the rule: `gs::max_bet_to(limit, pot_start, stack, prev)` in
`include/gpusolver/tree_config.hpp` (constexpr). Under `kNoLimit` it returns `stack`, so no-limit code paths
compute the same values they did before.

Chip rounding is unchanged. Amounts are whole chips, and every pot-relative size already rounds to the nearest
chip before the clamp. The maximum is an integer because the pot and the bets are integers. The minimum raise
is unchanged.

## 2. How sizes are clamped

In each builder, `bet_amounts` / `bet_amounts_prov`, `multiway_bet_amounts`, the edit path's
`single_size_amount` and every `cap_allin` site:

* `cap_to = max_bet_to(...)` and `allin_legal = (cap_to == stack)`.
* A size at or above `cap_to` becomes `cap_to`. Below it, the size is clamped to `[min_to, cap_to]`. **If
  `min_to > cap_to`, the cap wins** (§6, deviation 4).
* `amt >= stack` stays all-in. `a` / `max` means the maximum, which is all-in only when `allin_legal`.
* **Conservative all-in rules.** `add_allin_threshold` (SPR), `force_allin_threshold`, Pio's `add_allin` and
  `allin_threshold` add or force the all-in **only where it is legal** (stack ≤ `cap_to`). Otherwise they do
  nothing. The rules are not rewritten into "add / force the max", because that is a different tree family
  (plo.md §5.2, "conservative").
* Merging and dedup run after the clamp. Two sizes that clamp to the pot merge into one action.
* Labels follow the amount: `A` only when the amount is the stack, otherwise `B` / `R`.
* `cap_mode` (raise cap reached): `limit` allows fold / call only. `max` makes the last allowed raise the
  pot-limit maximum. Under no-limit `max` means `nl` (the all-in). `TreeConfig` keeps its single bool
  `pio.cap_allin`, read as "the last raise is `max_bet_to`". `nl` and `max` therefore share one engine flag,
  and the spot layer handles the spelling (§3).
* Provenance (`SizeSource::kRaiseCapAllIn`) now reads "made the last allowed bet/raise all-in (PL: the max)".
  `original_amount` of a clamped size stores the clamped amount (§6, deviation 3).
* `ActionTree::from_stored` (gs.sol/2 trees) checks the limit. An amount above
  `max_bet_to(limit, starting_pot + 2·ss, eff − ss, opp_commit − ss)` is refused with "bet/raise above the
  pot-limit maximum".

## 3. Spot layer

`src/spot/spot.cpp` (check, normalize, compile), `sizes.cpp`, `multiway_tree.*`, `rules.cpp`,
`pio_config.cpp`:

* `game.limit`: `"nl"` | `"pl"`. `"fl"` is reserved and refused, and so is any other value (error at
  `/game/limit`). Normalization writes `game.limit` **only when it is not the variant's default**. For `nlhe`
  with `nl` the normalized text, and so `spot_key`, are unchanged (PL0 contract: existing keys stay). An
  explicit `"nl"` normalizes to the same text as an absent limit. `"pl"` is written and keys apart.
* `tree.cap_mode`: `"nl"` | `"limit"` | `"max"`. Under `pl`, `"nl"` is an error at `/tree/cap_mode`. Absent
  or `"max"` normalizes to `"max"`. Under `nl`, `"max"` normalizes to `"nl"` (same tree, same key).
* Size tokens `pot` (= `100%`) and `max` work in both syntaxes and are case-insensitive. `pot` normalizes to
  `100%`. `max` is kept as `max` (`SizeExpr::max`). Pio-syntax output writes `a`. The engine parser
  (`parse_bet_sizes`) takes both as well.
* Diagnostics under `pl` (plo.md §5.3), with pointers to the size inside the list (`…/bet/<j>`,
  `…/raise/<j>`):
  * `N%` above 100: warning, "plays as pot".
  * `e` whose geometric size can exceed the pot on that street: warning, "clamped". The bound uses the root's
    pot and stack (the check-through line has the largest stack-to-pot ratio) and `bet_amounts`' street count:
    a raise's count drops by the raises made before it on the street, the opening bet not counted. That number
    is at most the street's `raise_cap` − 1 (− 2 when `cap_mode` makes the capped raise the maximum;
    `raise_cap` edits can lift it, so the bound adds the sum of their caps); with no cap it is unbounded, so an `e` raise with no cap can reach one
    street and is warned about whenever the stack is above the pot. A list used on several streets
    (`one_size_after_raise`: from the root street to the river, since a raise stays "made") takes the largest
    bound over them and is reported once.
  * `a`: info, "plays as the pot-limit maximum". `max` says this itself and gets no info.
  * `add_allin_spr` / `force_allin_spr` / `add_allin` / `allin_threshold_pct_stack`: info, "adds or forces
    the all-in only where it is legal". A per-street / per-seat `add_allin: true` in `sizes.<street>[i]` gets
    the same info at `/tree/sizes/<street>/<i>/add_allin` when the global `add_allin` is off (when it is on,
    the `/tree/add_allin` row covers it).
  * The checks cover sizes, donk sizes, `one_size_after_raise` and edit sizes (edit sizes get no geometric
    bound: the pot at their node is not known). The three-seat parser (`check_multiway`) runs the same checks,
    the all-in rule infos included, except the geometric one (§6, deviation 5).
* `HuSpot.tree.limit` and `MultiwaySpot.tree.limit` are set, so `hu_postflop` builds and solves pot-limit
  hold'em (the variant stays `nlhe`) and `nlhe_mccfr`'s three-seat builder does too.
* Refused with a clear message:
  * Preflop rules trees: `compile_json`, error at `/game/limit`, "pot-limit rules trees are not supported yet
    (preflop-rooted spots are no-limit only)". This is PL3r's work.
  * The configuration-text export (`export_pio_config`): `kInvalidArgument` at `/game/limit`, "the tree
    configuration text is no-limit only: a pot-limit spot cannot be exported". The text format has no
    pot-limit field.
* The configuration-text **import** (`import_pio_config`, used by the tree tab) keeps the base spot's
  `game.limit`. Into a `pl` base, the text's no-limit cap mode (an explicit `#CapMode#NoLimit`, or no CapMode
  line, which means the same) is written as `"max"`, so the imported spot still checks; an explicit
  `NoLimit` line also gets an info at `/tree/cap_mode`. `#CapMode#Limit` stays `"limit"`. Into an `nl` base
  nothing changes (`"nl"`).
* Schema and docs: `schemas/gs.spot.v2.json` (`game.limit`, `cap_mode` `"max"`, `pot` / `max` in
  `size_list`), `schemas/diagnostics.md` and `schemas/README.md`.
* App: the setup tab's "cap: call only" toggle writes `"max"` instead of `"nl"` when it is turned off on a
  pot-limit spot (`src/app/spot_setup.cpp`). The app has no control for the limit itself.

## 4. Files

| File | Change |
|---|---|
| `include/gpusolver/tree_config.hpp`, `src/core/tree_config.cpp` | `BetLimit limit` in `TreeConfig`, `max_bet_to`, `pot` / `max` tokens, validation |
| `src/core/action_tree.cpp`, `include/gpusolver/action_tree.hpp` | the clamp in `bet_amounts`, `bet_amounts_prov`, `single_size_amount`, all eight `cap_allin` sites (Builder, FastSubtreeWalker, SparseEditBuilder) and `from_stored` |
| `src/spot/multiway_tree.{hpp,cpp}` | `MultiwayConfig::limit`, the clamp in `multiway_bet_amounts` and the cap sites |
| `src/spot/spot.{hpp,cpp}`, `src/spot/sizes.cpp` | §3 |
| `src/mccfr/rules.cpp`, `src/spot/pio_config.cpp` | refusals |
| `src/app/spot_setup.cpp` | `cap_mode` spelling under `pl` |
| `schemas/gs.spot.v2.json`, `schemas/diagnostics.md`, `schemas/README.md` | contract text |
| `bench/tree_info.cpp` | `--pl`, `--repeat N` (build timing) |
| `tests/test_pot_limit.cpp` (new), `tests/api/test_spot_pl3.cpp` (new), `tests/mccfr_engine/test_multiway_tree.cpp` | §5 |

## 5. Tests

`gpusolver_tests pl3` (23 tests) and `gpusolver_mccfr_tests pl3` (2 tests):

| Test | Checks |
|---|---|
| `pl3_max_bet_to` | the formula, the stack cap and the no-limit identity |
| `pl3_bet_amounts_clamp` | sizes above the max, `a` / `max`, merging after the clamp, the conservative all-in rules, `min_to > cap_to` |
| `pl3_golden_river_ladder` | pot 100, stacks 1000, 50 % / 3x: `B50` → `F C R150 R250`; `B50 R150 R450` → `F C A1000`; the NL root `X B50 B100 B150 A1000` against the PL root (hand-checked) |
| `pl3_golden_scout_b56_r243` | the plo_scope example: NL `B56 R243` → `F C A965`; PL → `F C R804`, then `F C A965` |
| `pl3_golden_spr_ladder` | pot bets from pot 100: SPR 13 (stacks 1300) gives `X B100` / `X B300` / `X A900`; 400 and 100 go all-in earlier; 1301 keeps `B900` |
| `pl3_golden_cap_mode_max` | the last allowed raise is the PL max, not the all-in; provenance `kRaiseCapAllIn` |
| `pl3_golden_edits` | `add_size` edits take the same clamp; the edit-built tree equals the size-built one |
| `pl3_from_stored_checks_the_limit` | gs.sol/2 trees above the limit are refused |
| `pl3_property_random_configs` | 600 random configurations of the full option set (sizes, donk, thresholds, caps, Pio list options, one size after a raise): every amount is legal under PL (≥ the min raise unless all-in, ≤ the max), `count_tree_nodes` equals the builder (nodes, decisions per street, refusals), and **PV1**: whenever the NL tree never exceeds the pot limit, the PL tree is the same tree node for node. Run: 600 built, 32 equal to NL, 568 differ |
| `pl3_pv1_explicit_sizes_equal_no_limit` | PV1 as plo_scope §6 words it: explicit sizes ≤ pot and the all-in rules off give the NL tree at any stack (300 configurations) |
| `pl3_edit_builder_equals_builder` | the edit path (SparseEditBuilder / FastSubtreeWalker) builds the same PL trees as the plain builder |
| `spot_pl3_limit_check_normalize_key` | `nl` explicit = absent (text and key); `pl` written, keyed apart, a fixed point; `fl` and unknown values refused at `/game/limit` (and `/spot/game/limit` in a spotdoc) |
| `spot_pl3_cap_mode` | §3's `cap_mode` rules |
| `spot_pl3_size_aliases_and_diagnostics` | `pot` / `max` in both syntaxes; `max` = `a` under NL; the §3 diagnostics at their pointers and their absence under NL; the compiled flop tree has no bet above the pot |
| `spot_pl3_refusals` | the export and preflop rules refusals; NL still works |
| `spot_pl3_three_seat` | `check_multiway` with `pl`: normalized, keyed apart, diagnostics, a legal root |
| `spot_pl3_three_seat_allin_infos` | review fix: the three-seat path's infos at `/tree/add_allin_spr`, `/tree/force_allin_spr`, `/tree/allin_threshold_pct_stack`, a per-seat `add_allin` override (and `/tree/add_allin` when global); none under NL |
| `spot_pl3_add_allin_override_info` | review fix: the heads-up per-street / per-seat `add_allin: true` gets its info at the entry; none under NL |
| `spot_pl3_geometric_after_raise_every_street` | review fix: S3 with stacks 500 and `one_size_after_raise {bet: e}` warns at `/tree/one_size_after_raise/bet/0` (flop 84 %, river 909 %), and the compiled tree has a river bet clamped to exactly the pot |
| `spot_pl3_geometric_raise_count` | review fix: the bound's raise count as `bet_amounts`': stacks 200 (ratio 8.27), `e` raises on the flop and turn; cap 1 limit: no warnings (the first raise keeps n); cap 2 max: none; cap 2 limit: turn only; cap 3 limit and no cap: both; cap 1 limit with a `raise_cap` edit of 2 at the root: both (the edit lifts the cap) |
| `spot_pl3_import_config_keeps_pot_limit` | review fix: importing configuration text (no CapMode line, or `NoLimit` with a cap) into a `pl` spot writes `cap_mode "max"` and the spot checks; `Limit` stays `"limit"`; an `nl` base keeps `"nl"` |
| `spot_pl3_pv1_solution_bits_equal` | **PV1 solution bits**: an S3-derived river root (48 template nodes) and turn root (430) with sizes ≤ pot and the all-in rules off. The NL and PL spots compile to the same tree; after 25 single-thread `CpuSolver` iterations the regret and cumulative-strategy regions are byte-equal, and so is the exploitability |
| `spot_pl3_plhe_solves_on_hu_postflop` | a PLHE river spot through `JobCore` + `HuBackend`: root `X B50 B100` (150 and `a` clamp to the pot), solves to ≤ 1 % pot |
| `pl3_multiway_pot_limit_heads_up_equals_action_tree` | `multiway_bet_amounts` = `bet_amounts` under PL (random), and 300 random HU PL configurations give the same tree as `ActionTree` |
| `pl3_multiway_three_way_pot_limit` | river pot 300, three seats with 5000: `B300` → `F C R1200`; after a call `R1500` (the caller's chips count once); `B300 R1200` → `R4200`; then `A5000`; plus 40 random three-way PL trees within `base + 3·mb` |

The existing suites (`action_tree`, `spot_`, `mc14`, the app tests) run unchanged. They cover the "no-limit
paths are untouched" side; see §7 for the full ctest run.

## 6. Deviations and choices

1. **`cap_mode` normalization.** `nl` and `max` mean the same thing under no-limit, so `max` normalizes to `nl`
   and keys do not change. Under `pl` the only maximum spelling is `max`, and `nl` is refused rather than
   silently mapped; the error suggests `"max"`. Reason: an author who writes `nl` expects an all-in that
   pot-limit may not allow. **Decided** (review, 2026-12-09): stays refused. The configuration-text import is
   the exception because its text has no pot-limit spelling: it writes `"max"` into a `pl` base (§3).
2. **One `cap_allin` bool.** `TreeConfig` has no new cap-mode enum. The bool now means "the last raise is
   `max_bet_to`", which is the stack under no-limit.
3. **Provenance.** A clamped size records the clamped amount in `original_amount`. There is no new
   `SizeSource` field, and the gs.sol / provenance formats are unchanged. The tree inspector can show "plays
   as pot" from the diagnostics, but not from the stored provenance. **Decided** (review, 2026-12-09): no
   "clamped from" provenance field now.
4. **`min_bet` above the pot.** When the minimum (`pio.min_bet` or the min raise) is above the PL max, the max
   wins: the bet is the max, and it can be smaller than `min_bet`. This was chosen as the conservative option
   because the alternative (no bet) changes the tree shape. **Decided** (review, 2026-12-09): the bet is the
   max.
5. **Three-seat diagnostics** skip the geometric (`e`) check: the three-seat builder has no single "streets
   left" stack to measure against. The clamp still applies. **Decided** (review, 2026-12-09): kept so. The
   other §3 diagnostics, the all-in rule infos included, run there too.
6. **`Capabilities`** (the engine registry's variants / limits) gained no `limits` field. `hu_postflop` accepts
   `game.limit` through the spot parser. Listing the limits there belongs with the GUI's variant picker.
   **Decided** (review, 2026-12-09): left for PL7.
7. **The pot-limit ladder fixture** (plo.md §7) is a 6-max **preflop** ladder (open 35, 3-bet 110 / 120, …). It
   needs PL3r's rule compiler and stays open. PL3 covers the postflop half (the SPR ladder golden above). The
   "PLHE ≡ NL" fixture is done. (The preflop ladder was done by PL3r: `pl3r_ladder_6max`, pl3r.md §6.)
8. **No example spot file** for PLHE in `schemas/examples/`. The tests build their spots inline.
9. **No independent tree counter** (`pl_tree.py` style, plo_scope §6 PV1). The property test checks every
   amount against the rule directly, and checks `count_tree_nodes` against the builder. A separate Python
   counter would need the whole Pio option set reimplemented, which is out of proportion for a 0.5 package.
   It is still possible later.
10. **K = 2 generic engine vs `hu_postflop`** (the rest of PV1's row) needs PL4's engine. It is not part of
    PL3.

## 7. Bench check and full run

`tree_info --repeat N` times `ActionTree` builds and `count_tree_nodes` (median and minimum). Baseline: the
parent commit `e189755` with the same `tree_info.cpp` (without the `--pl` line), built in
`~/gpusolver/wf/pl3/build_base`. Tree: PLAN §3a's large flop tree.

**Timing deferred.** On 2026-12-09 the box's measure lock was held by another job for the whole session (two
waits of 10 and 8 minutes), and the load was 35-50, so no timing was taken (§9 has the commands). What was
checked without timing: the full `tree_info` report for the NL tree (3,231 template nodes, node instances,
memory) is byte-identical between the baseline and PL3, and the PL tree of the same menu has 3,349 template
nodes. By construction the no-limit path adds one `max_bet_to` call per size list. That call returns `stack`
under `kNoLimit` and replaces the `stack` comparisons that were already there, so no slowdown is expected.
Because this tree builds in well under a millisecond, the deferred run also times a larger menu.

Full ctest on the box (`ctest -j4 --output-on-failure`, build preset linux-clang), after the review fixes and
the merge of main: 100 % passed, 0 failed out of 106, 20 skipped by their own guards (long runs, missing equity
tables), 667 s. Targeted: `gpusolver_tests pl3` 23/23, `action_tree` 13/13, `spot_` 40/40;
`gpusolver_mccfr_tests pl3` 2/2, `mc14` 21/21; `gpusolver_app_tests app_tree_setup` 9/9.

## 8. Decisions (formerly open questions)

Settled at the independent review (2026-12-09); not to be reopened in PL3:

* The all-in rules under `pl` keep the **conservative** reading of plo.md §5.2: they add or force the all-in
  only where the all-in is legal, never the max in its place, and say so in an info diagnostic (§3).
* `cap_mode: "nl"` under `pl` stays refused; the message suggests `"max"` (deviation 1).
* `min_bet` above the PL max: the bet is the max (deviation 4).
* No "clamped from N" provenance field now (deviation 3).
* `Capabilities.limits` (per-engine limits) is left for PL7 (deviation 6).
* The three-seat diagnostics skip the geometric `e` check (deviation 5).

## 9. Deferred runs

None of PL3's checks need a long run. To repeat the bench check on a quiet box (take the measure lock):

    cd ~/gpusolver/wf/pl3
    flock ~/gpusolver/.measure.lock build_base/bench/tree_info --repeat 21 f 55 975 "33%,75%" 3x "50%,100%" 3x "50%,100%" 3x 1.5 0.15 0.1
    flock ~/gpusolver/.measure.lock build/bench/tree_info --repeat 21 f 55 975 "33%,75%" 3x "50%,100%" 3x "50%,100%" 3x 1.5 0.15 0.1
    flock ~/gpusolver/.measure.lock build/bench/tree_info --pl --repeat 21 f 55 975 "33%,75%" 3x "50%,100%" 3x "50%,100%" 3x 1.5 0.15 0.1

A larger menu (four sizes a street, two raises, no all-in rules), where a 1-2 % change would show:

    for b in build_base build; do flock ~/gpusolver/.measure.lock $b/bench/tree_info --repeat 21 f 55 975 "25%,50%,75%,125%" "2.5x,4x" "33%,66%,100%,150%" "2.5x,4x" "33%,66%,100%,150%" "2.5x,4x" 0 0 0; done

Pass: the PL3 build's median is within noise (≤ 2 %) of the baseline for both `ActionTree` and
`count_tree_nodes`. `build_base` is the parent commit `e189755` with this branch's `tree_info.cpp` (without the
`--pl` line) and only the `tree_info` target built.
