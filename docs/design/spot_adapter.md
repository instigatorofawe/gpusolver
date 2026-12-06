# Spot adapter, Pio tree options and Pio configuration text (E4, E4b)

Status: implemented on `gui/e4-spot` (2026-12-05). Scope: gui.md §4 rows E4 and E4b, §2.3, user decision 3,
contract C2 (schemas/). Code: `src/spot/` (library `gpusolver_spot`), the facade slice `src/api/spot_api.cpp`
and `engines()` / `estimate()` in `src/api/registry.cpp`, the tree rules in `include/gpusolver/tree_config.hpp`
(`PioTreeOptions`) and `src/core/action_tree.cpp`. Tests: `tests/api/test_spot.cpp` (`spot_*`),
`tests/test_pio_tree.cpp` (`tree_pio_*`), Swift `CanonicalJSONTests.normalizedPioOptionsRoundTrip`.

## 1. Pieces

| Piece | Where | Used by |
|---|---|---|
| JSON | vendored nlohmann/json 3.11.3 single header (`third_party/json`, MIT, SHA-256 `9bea4c80…103ea6`), private to `gpusolver_spot` | the parser, canonical writer, Pio config |
| `check()` | `src/spot/spot.cpp` | `gs::api::check_spot`, `compile()` (Build), `estimate()`, Pio export |
| Size grammar | `src/spot/sizes.cpp` | `gs::api::parse_sizes`, `check()`, Pio import / export |
| Canonical JSON, spot key | `src/spot/canonical.cpp` | normalization, `details_json` |
| Registry, engine options, `estimate()` | `src/spot/engine.cpp`, `gpu_limits.mm` | `gs::api::engines`, `gs::api::estimate`, the HU backend (E1/E5) |
| Pio configuration text | `src/spot/pio_config.cpp` | `gs::api::export_pio_config` / `import_pio_config` (Tree > Copy / Paste Config) |
| Tree rules | `PioTreeOptions` in `TreeConfig::pio`, applied by `ActionTree` | every backend (the tree is shared) |

`gs::spot::compile(json)` returns `HuSpot` (TreeConfig in engine chips, board, ranges and `PrivateHands` per
engine player 0 = OOP / 1 = IP, seat mapping, chip unit, rake) or throws `SpotError{pointer, message}`. The HU
backend's `build` (E1) calls it and builds `ActionTree(hu.tree)` and the solver from `hu.board` / `hu.hands`;
`HuEngineOptions parse_engine_json(engine_json)` gives backend and isomorphism.

## 2. check() and the diagnostics

`check()` accepts a `gs.spot/1` or a whole `gs.spotdoc/1` (pointers then start with `/spot`). It reports every
problem it finds (not only the first), at the pointers of schemas/diagnostics.md, with these rules:

- Unknown members are errors at their own pointer (`additionalProperties: false`); `null` equals absent.
- Seats: exactly two; the OOP seat is `start.to_act`, else the seat with `role: "OOP"`, else the other seat of
  `role: "IP"`, else the first `start.in_hand` seat (the schema's default), else `players[0]` (deviation E4-8). A
  `to_act` seat whose role is IP is an error; equal roles are an error at `/players/1/role`. Unequal stacks are a warning at the larger stack; the engine plays the smaller one.
- Amounts (pot, stacks, `Nc` constants, `min_bet`) must be whole multiples of `game.chip_unit`; engine chips
  are display chips / chip unit. Pot + 2 × stack must stay below 2^30 engine chips.
- A range whose combos all touch the board is an **error** (diagnostics.md listed a warning, but no solver can
  be built without hands).
- `start.committed` summing to more than the pot is a warning; less is an info ("dead money").
- After the field checks, the tree is compiled and the tree builder runs once in counting mode
  (`count_tree_nodes`: nothing is stored); builder failures (more than `kMaxActions` actions, a forced flop
  action without sizes) are errors at `/tree`, and so is a tree of more than `kMaxTemplateNodes` = 1,000,000
  template nodes ("tree too large"; the count stops there, so an oversized size grid costs a few ms instead of
  seconds and gigabytes; deviation E4-9). Real trees have thousands of nodes (PLAN §3a's large tree: 3,231).
  `check()` never builds the `ActionTree`; `estimate()` builds it once.
- Chip amounts (`Nc`) that are not whole chip units are reported at the size field
  (`/tree/sizes/<street>/<i>/bet|raise`, `/tree/one_size_after_raise/bet|raise`).
- A `gs.spotdoc/1` envelope: unknown top-level members, unknown `engine` members and `engine.options` that
  `parse_engine_json` rejects (HU engine) are **warnings** at their own (unprefixed) pointers; the envelope is
  the app's and does not enter the key (deviation E4-10). `targets`, `solutions` and `ui` are not checked.
- Rake: a non-zero `rake.pct` is a warning "rake ignored" while `gs::spot::kEngineAppliesRake` is false. E15
  flips that constant and copies `HuSpot::rake_pct` / `rake_cap` into its engine fields; nothing else changes.
  **Integration step when gui/e4-spot and gui/e15-rake are both merged (E5 does it):** in `check()`'s compile
  step set `tc.rake_rate = rake_pct / 100` and `tc.rake_cap = rake_cap.value_or(+infinity)` (E15's
  `TreeConfig::rake_rate` / `rake_cap`; cap null = no cap), delete `kEngineAppliesRake` and its "rake ignored"
  warning, and keep E15's diagnostics.md rows (it drops "rake ignored" and adds the `/game/rake/cap` warning
  for pct > 0 with cap 0). Until then rake is parsed, normalized and passed through but not applied.
  `TreeConfig::pio` sits after `set_sizes()` so that E15's fields, inserted after `max_raises`, merge
  without a textual conflict.

Typical cost: 0.1 ms (S3) to 0.5 ms (S4) for check, 0.2-0.8 ms for estimate (Release, M-series).

## 3. Size expressions

One grammar for Pio and engine syntax, the only difference being bare numbers:

| Form | Pio (`syntax: "pio"`, default) | Engine (`syntax: "engine"`) | Engine meaning (tree_config.hpp) |
|---|---|---|---|
| `33` | 33% of the pot | error | — |
| `33%` | accepted | 33% | bet: of the pot; raise: of the pot after calling, over the call |
| `20c` | 20 chips (decimals allowed, whole chip units) | 20 chips (integer) | bet 20; raise **by** 20 over the call |
| `3x` | raise to 3 × the bet faced, raises only, **≥ 2x** (Pio's minimum legal raise) | > 1x | same |
| `e`, `2e` | geometric over the remaining / 2 streets | same | same |
| `e50%`, `2e75%`, `20c3r` | accepted (engine forms) | same | capped geometric, per-size raise cap |
| `a` | all-in | same | same |

`parse_sizes(text, for_raise, pio)` returns the engine text (`"33%, 3x, a"`) or the error with the byte
offset of the offending element. Numbers are kept as typed, so `33` becomes `BetSize::pot(33 / 100.0)`, the
same bits as the engine's own parser gives for `33%` (tested), and S3 / S4 compile to the bench trees bit for
bit.

Numbers in sizes must be below 10^15 ("number too large"), and normalized text writes them in plain decimal
(`0.00001%`, never `1e-05%`, which the grammar rejects), so normalization is a fixed point for every
accepted size.

Pio's `c` on a raise: the Pio manual defines `c` only as "fixed chip amount"; limit-style configs (bet `100c`,
raise `100c`) only make sense as "raise by", which is also the engine meaning, so no conversion is applied.

## 4. Normalization and spot_key v1

`normalized_json` (schemas/README.md §4) is the canonical text of the spot after: defaults filled (ante 0, rake
`{pct}`, chip unit, roles, `in_hand`, `to_act`, `committed` = equal halves), sizes rewritten in engine syntax
(`syntax: "engine"`), ranges in `Range::to_string` form, flop cards sorted by card index descending (turn and
river keep their place), streets before `start.street` and donk entries that cannot apply dropped, engine
`raise_cap` of all nulls dropped, and the per-seat Pio flags reduced to one form (global flag when all agree,
per-seat overrides otherwise). Normalizing a normalized spot is the identity (tested on the goldens and on
`tests/fixtures/spot/pio_options.normalized.json`), and the tree built from either is identical.

`spot_key` = `"1:" + first 32 hex digits of SHA-256(normalized_json)` (CommonCrypto). S3 QsJh2h:
`1:74ad722b5cf2dcc96b818f781a35ceb8` (pinned by `spot_key_v1_stable_and_format_independent`). Engine options
are not in the spot, so the `.ispot` engine block never changes the key.

## 5. Pio global options (E4b)

`TreeConfig::pio` (`PioTreeOptions`); every default is off, and with defaults the builder takes exactly the
pre-E4b code path (`tree_pio_defaults_bit_identical` hashes six trees recorded on `gui/w0-contracts`).

| Spot field | TreeConfig | Rule (applied where) |
|---|---|---|
| `allin_threshold_pct_stack` (null = off) | `pio.allin_threshold` (fraction) | a bet / raise after which the bettor has put **more than** X% of the starting effective stack in since the root becomes all-in (`bet_amounts`, before SPR force and merging) |
| `add_allin {max_pot_pct}` + per-seat `add_allin` | `pio.add_allin[street][player]`, `pio.add_allin_max_pot` | add an all-in where the player has at least one size at the node (donk sizes included), only if the all-in over the call is **less than** max × the pot after the call (`bet_amounts`) |
| `raise_cap` + `cap_mode` | `max_raises`, `pio.cap_allin` | Pio cap N bets per street = `raise_cap` N − 1. `limit`: after the last raise only fold / call (the engine's old behaviour). `nl`: the last allowed bet is all-in only (the raise number `raise_cap`, or the opening bet when `raise_cap` = 0) |
| `dont_3bet` + per-seat (IP) `dont_3bet` | `pio.dont_3bet[street]` | after OOP check, IP bet, OOP raise, IP has no raise |
| `force_flop` | `pio.force_flop` | flop-rooted trees, flop only: `oop_bet` removes OOP's check at the root; `oop_check_ip_bet` removes OOP's bets at the root and IP's check behind. Without sizes for the forced bet the build fails at `/tree` |
| `min_bet` | `pio.min_bet` (chips) | bet and raise increments below it become it (the minimum `to` amount is `prev + max(last raise, 1, min_bet)`) |
| `one_size_after_raise {bet, raise}` | `pio.after_raise` | once any raise was made since the root (any street), these lists replace a player's regular bet (or donk) / raise list wherever that list is non-empty |
| `sizes.donk.<street>: "none"` | `donk_sizes[s] = {}` | OOP has no leading bet after calling (Pio's empty donk field) |

Interaction order inside `bet_amounts`: sizes → minimum (`min_bet`) → all-in threshold → SPR force → Pio add
all-in → engine add all-in (SPR) → sort / unique → merging. Hand-built trees check each option
(`tree_pio_*`, golden node counts for the cap modes and don't 3-bet).

## 6. PioSOLVER tree configuration text

**Format** (from public examples of saved Pio configurations, e.g. two pastes of preflop+postflop setups,
pastebin.com/ghSFtpgn and /451GhyMV; read, not copied): one `#Key#Value` per line. A postflop configuration is
a block starting `#TreeBuilding#V2`. Saved preflop+postflop setups put `#PreflopConfiguration` … `#Nodes` …
`#FlopConfigs` before a list of `#Node#<id>` + block + `#EndFlop`.

| Pio key | Spot field | Notes |
|---|---|---|
| `Range0`, `Range1` | `ranges[OOP seat]`, `ranges[IP seat]` | Pio range text (`AKs:0.5` weights); a 1326-number vector is reported (Pio hand order is E11's) |
| `Board` | `start.board`, `start.street` | spaces removed; 3/4/5 cards |
| `Pot` | `start.pot` | one number; or three (OOP IP pot, UPI `set_pot` order) → pot = sum, `committed` |
| `EffectiveStacks` | both `players[].stack` | |
| `AllinThreshold` | `allin_threshold_pct_stack` | 100 = never triggers = off (export writes 100 for off) |
| `AddAllinOnlyIfLessThanThisTimesThePot` | `add_allin.max_pot_pct` | percent of the pot (values seen in examples: 300, 500) |
| `{Flop,Turn,River}Config.AddAllin` / `…ConfigIP.AddAllin` | `add_allin` + per-seat `add_allin` | per street and player |
| `MinimumBetsize` | `min_bet` | 0 = off |
| `UseUnifiedBetAfterRaise`, `UnifiedBetAfterRaise` | `one_size_after_raise {bet, raise}` | one Pio list → both fields; export writes the raise list (warning if bet ≠ raise) |
| `ForceOOPBet` / `ForceIPBet` | `force_flop` `oop_bet` / `oop_check_ip_bet` | both set: OOP bet, warning |
| `Cap`, `CapEnabled`, `CapMode` (`NoLimit` / `Limit`) | `raise_cap` [N−1]×3, `cap_mode` | Pio has one cap for all streets; export of unequal caps writes the largest, warning |
| `RemovedLines`, `ExtraLines` | — | non-empty: reported (per-node edits are E8, v0.2) |
| `{Flop,Turn,River}Config.BetSize` / `.RaiseSize` (OOP), `…ConfigIP.…` (IP) | `tree.sizes.<street>[seat].bet` / `.raise` | Pio syntax kept (`syntax: "pio"`); parse errors reported with the line |
| `Turn/RiverConfig.DonkBetSize` | `sizes.donk.<street>` | empty → `"none"` |
| `FlopConfig.DonkBetSize` | OOP's flop `bet` when `FlopConfig.BetSize` is empty | saves where OOP called preflop (e.g. pastebin.com/ghSFtpgn, node 0.0.0.1.1: `FlopConfig.BetSize` empty, `FlopConfig.DonkBetSize` 25) keep OOP's flop lead there; it is read as OOP's flop bet sizes (info). Both non-empty: the donk field is ignored (warning) |
| `…ConfigIP.Dont3bet` | `dont_3bet` + per-seat (IP) `dont_3bet` | `…Config.Dont3bet` on OOP is reported |
| `Rake.Enabled`, `Rake.Fraction`, `Rake.Cap` | `game.rake {pct = fraction × 100, cap}` | cap 0 = no cap |

Import (`import_pio_config(text, base_spot_json, tree_only)`) starts from the base spot (seats, game, ranges…;
an empty base gives seats `OOP` / `IP`), applies the first block, sets the engine-only thresholds
(`add_allin_spr`, `force_allin_spr`, `merging`) to 0 (Pio has none; info), and reports, each with its line:
preflop lines, later blocks (one warning naming the line range and node), unknown keys, repeated keys,
non-`#Key#Value` lines, bad numbers / booleans, size errors, edits. `tree_only` (Pio's "change only betting
structure when loading configuration") keeps the base ranges, board, pot and stacks. Sizes for streets before
the start street are left out.

Export (`export_pio_config(spot_json)`) writes the block in Pio's key order from the normalized spot and
reports what Pio cannot express: engine thresholds, engine-only sizes (`e50%`, `20c3r`), committed amounts,
unequal caps, and the representations it had to choose (no threshold → 100, regular donk → OOP's bet sizes
written as donk sizes). Spots without engine-only settings round-trip export → import to the same normalized
spot and key (`spot_pio_config_round_trip`).

## 7. estimate()

`estimate(spot_json, EngineOptions)`: `engine_id` must be `hu_postflop` (`kNotFound`), `engine_json` must parse
(`kInvalidArgument`), the spot must check (`kInvalidArgument`, `location` = first error pointer). Then:

- `streets`: one entry per street from the root, `decisions` = template decision nodes of that street (the
  "decisions F/T/R" of §2.3's tree block), `boards` = exact board instances, with isomorphism counted by
  `next_card_outcomes` exactly as the layout does (S3 QsJh2h: 1 / 36 / 1429; without: 1 / 49 / 2352).
- `bytes`: the CPU / hybrid engines' TreeLayout arena (`estimate_memory` with `CpuEngine`'s layout options);
  `spot_estimate_matches_cpu_arena_and_river_root_solves` compares it with a real `CpuSolver::arena_bytes()`.
  Per-thread workspaces and hybrid GPU buffers (tens of MB) are not included.
- `bytes_available`: free + inactive + purgeable + speculative pages (`host_statistics64`); `fits_ram` =
  `bytes ≤ 0.7 × available` (§2.3's red threshold), with a warning otherwise.
- A tree over `kMaxTemplateNodes` (§2): status `kInvalidArgument` at `/tree` as for any check error, and also
  `fits_ram = false`, `bytes_available` set and the "tree too large" message in `warnings`, so the RAM line
  still answers. The `ActionTree` is built exactly once per estimate.
- `details_json` (HU, canonical JSON): `backend`, `isomorphism`, `arena_bytes`, `gpu_max_buffer`
  (`MTLDevice.maxBufferLength`, 0 without Metal), `fits_gpu`, `gpu_used` (false for river roots, which run
  CPU-only), `hands`, `template_nodes`, `spot_key`. Warnings name why hybrid is unavailable.
- `est_ms_per_iteration` stays 0 until a time model is measured (gui.md §2.3).

River-root spots (5-card boards) are supported by every backend; the test builds one through `compile()` and
solves it with `CpuSolver`.

## 8. Engine registry and options

`engines()` returns `hu_engine_info()`: id `hu_postflop`, metrics, primary metric, capabilities, and
`options_schema_json` for `engine_json` = `{"backend": "hybrid" | "cpu", "isomorphism": bool}` (unknown
members are rejected by `parse_engine_json`). The version string stays `0.1.0-stub` while the backend factory
still serves the W0 stub; E5 drops the suffix when it wires the HU backend (it regenerates the C7 fixtures
anyway). The backend factory itself (`detail::backend_factory`) is unchanged: E1 / E5 own it.

## 9. Deviations from gui.md / the W0 contracts

| # | What | Why |
|---|---|---|
| E4-1 | C1 additive: `Diagnostic::line`, `PioConfigText export_pio_config(spot)`, `PioConfigImport import_pio_config(text, base, tree_only)` in poker.hpp | Tree > Copy / Paste Config (decision 3) needs a facade entry and line-addressed diagnostics; SolverKit wrappers are E5's |
| E4-2 | C2 additive: optional per-seat `add_allin` and `dont_3bet` in `seat_sizes`; donk size `"none"` | Pio's Add all-in and Don't 3-bet are per street and player and Pio's empty donk field means "no donk"; the frozen fields could not represent a real Pio config, and `""` already meant "regular sizes" in the goldens |
| E4-3 | All-conflicting range: error, not warning | no solver can be built |
| E4-4 | `cap_mode` default `nl` follows the schema (Pio's default); the engine's old `max_raises` is `limit` | schema is the contract; with `raise_cap` null (the goldens) nothing changes |
| E4-5 | `StreetCount.decisions` = template decision nodes per street, not node × board instances | matches the tree block's "decisions F/T/R 18/162/1.4k" and the build log |
| E4-6 | `estimate().bytes` = the arena only | the arena dominates; workspaces depend on the thread count, which the estimate does not know |
| E4-7 | Pio tree configuration format taken from public saved-config examples, not an official spec | none is published (gui_presentation.md checklist item 9) |
| E4-8 | `start.to_act` default: role OOP, else the other seat of role IP, else the first `in_hand` seat (schema text amended; it said only "the first in_hand seat") | roles describe the same position; a spot with roles but no `to_act` must keep its OOP seat |
| E4-9 | `/tree` error "tree too large" above 1,000,000 template nodes | the live check / estimate (U3) must stay fast and bounded in memory; such a tree could not be solved anyway |
| E4-10 | `gs.spotdoc/1` envelope problems are warnings, not errors (the schema says `additionalProperties: false`) | the envelope is app state, not part of the spot; a newer app's document must still check and solve |
