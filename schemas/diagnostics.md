# check_spot diagnostics: JSON pointers (contract C2)

`gs::api::check_spot(spot_json)` (E4) returns `Diagnostic{severity, pointer, message}` items. `pointer` is a
JSON pointer (RFC 6901) into the **spot** document (for an `.ispot`, prefix `/spot`); SpotSetupFeature shows
the message inline at the field the pointer names. Severity: 0 info, 1 warning, 2 error (an error disables
Build). Messages are engine wording (e.g. `RangeParseError`'s token message); the pointer is the contract.
`Status.location` of a failed `Job::build` uses the same pointers.

| Pointer | Severity | Condition |
|---|---|---|
| `` (empty) | error | not JSON, or not an object; schema violations without a narrower pointer |
| `/schema` | error | missing or not `gs.spot/2`; a `gs.spot/1` or `gs.spotdoc/1` gets the "made by an older version of iSolver" message and `Status.code` kFormat (MC0b) |
| `/game/variant` | error | not supported by the engine (HU engine: `nlhe`) |
| `/game/bb` | error | ≤ 0 |
| `/game/sb` | error | larger than the big blind (default floor(bb / 2 / chip_unit) × chip_unit) |
| `/game/ante`, `/game/ante/mode` | error | not an object `{mode, amount}`; mode not `none` / `each` / `bb` |
| `/game/rake/no_flop_no_drop` | error | not a boolean |
| `/game/rake/cap_tiers` | error | not an object `{by, tiers}`, or an unknown key (UA5) |
| `/game/rake/cap_tiers/by` | error | missing or not `dealt` / `saw_flop`; `dealt` in a postflop-rooted spot (heads-up, 3-way): "a postflop spot does not record how many players were dealt in: use tiers by "saw_flop", or set the cap of the table size (the tree tab's From structure picker)" |
| `/game/rake/cap_tiers/tiers` | error | missing, not an array, empty, or more than 10 tiers |
| `/game/rake/cap_tiers/tiers/<i>/players_gte` | error | not a whole number 2–10, or not above the tier before |
| `/game/rake/cap_tiers/tiers/<i>/players_gte` | warning | above the spot's seat count: the tier never applies |
| `/game/rake/cap_tiers/tiers/<i>/cap` | error | missing or < 0 |
| `/game/rake/cap_tiers/tiers/<i>/cap` | warning | postflop-rooted spot, `pct` > 0, and the tier that applies to the spot's seat count has cap 0: "the tier for N players who saw the flop has cap 0, which means no rake: this spot is solved rake-free" (UA5) |
| `/game/rake/pct`, `/game/rake/cap` | error | out of range (pct outside 0–100, cap < 0). E15 applies rake in every HU backend (docs/design/rake.md), so the earlier "rake ignored" warning is gone |
| `/game/rake/cap` | warning | `pct` > 0 and `cap` = 0 (heads-up; with `cap_tiers`, only when no tier replaces it): "cap 0 means no rake (postflop-solver rule); use null for no cap" (the solve runs unraked) |
| `/game/rake/cap` | warning | preflop-rooted spot, `pct` > 0, `cap_tiers` by `saw_flop`, `no_flop_no_drop` false and no `cap`: "no cap: pots that end before the flop are raked uncapped (nobody saw the flop, so no tier by "saw_flop" applies to them)" (UA5) |
| `/game/chip_unit` | error | ≤ 0, or amounts not multiples of it |
| `/seats` | error | missing, not an array, or not exactly 2 seats (HU postflop engine; three seats are checked by `check_multiway` for nlhe_mccfr, MC14: docs/design/mc14.md §3) |
| `/seats/<i>/id` | error | malformed seat id; duplicate id |
| `/seats/<i>/stack` | error | ≤ 0; warning when stacks differ (the HU engine uses the effective stack) |
| `/seats/<i>/committed` | error | negative |
| `/start/street` | error | `preflop`, or a `rules` tree with no street: a preflop-rooted spot needs an MCCFR engine; the rule layer's own diagnostics are reported first (spot_v2.md §8) |
| `/start/board` | error | malformed card, duplicate card, wrong card count for the street |
| `/start/pot` | error | ≤ 0 |
| `/seats/<i>/committed` | warning / info | (on the last seat) committed amounts sum to more than the pot (warning); less (info: dead money) |
| `/seats/<i>/range` | error | missing; parse error (message names the token); empty range |
| `/seats/<i>/range` | error | every combo of the range conflicts with the board (E4: error, no solver can be built) |
| `/tree/kind` | error | `rules` on a postflop-rooted spot |
| `/tree/syntax` | error | unknown syntax |
| `/tree/sizes/<street>/<i>/seat`, `/tree/sizes/<street>/<i>/role` | error | unknown seat id or role, or a seat listed twice on a street |
| `/tree/sizes/<street>/<i>` | error | both `seat` and `role` given |
| `/tree/sizes/<street>/<i>/bet` | error | size expression parse error (message names the token) |
| `/tree/sizes/<street>/<i>/raise` | error | size expression parse error; bare `x` below 2 (minimum legal raise) |
| `/tree/sizes/donk/<street>` | error | parse error |
| `/tree/sizes/<street>` | warning | sizes given for a street before `start.street` (ignored) |
| `/tree/add_allin_spr`, `/tree/force_allin_spr`, `/tree/merging` | error | negative |
| `/tree/allin_threshold_pct_stack` | error | outside 0–100 |
| `/tree/add_allin/max_pot_pct` | error | negative |
| `/tree/raise_cap` | error | not three entries; negative entry |
| `/tree/cap_mode`, `/tree/force_flop` | error | unknown value |
| `/tree/min_bet` | error | negative or above the effective stack |
| `/tree/one_size_after_raise/bet`, `/tree/one_size_after_raise/raise` | error | parse error |
| `/tree/edits` | warning | non-empty before v0.2 (ignored) |
| `/tree/edits/<i>/at`, `/tree/edits/<i>/action` | error | reserved for E8 (gui_contracts.md §4.7): the template path or action does not exist on the tree with the earlier edits applied |
| `/tree/edits/<i>/size`, `/tree/edits/<i>/bet`, `/tree/edits/<i>/raise` | error | reserved for E8: size expression parse error |
| `/tree` | warning | estimated tree too large for RAM (also in `Estimate.warnings`) |
| `/tree` | error | the tree builder rejects the configuration (more than 16 actions at a node, a forced flop action without sizes) (E4) |
| `<any>/<member>` | error | unknown member (`additionalProperties: false`) (E4) |
| `/game/ante/amount` | error | negative |
| `/game/sb`, `/game/ante/amount` | warning | not a multiple of `game.chip_unit` (display only for postflop-rooted spots); ante mode `each` / `bb` with no amount or 0 (MC0b) |
| `/tree/sizes/<street>/<i>/add_allin`, `/tree/sizes/<street>/<i>/dont_3bet` | error / warning | not a boolean; `dont_3bet` on the OOP seat is ignored (warning) (E4) |
| `/tree/sizes/donk/<street>` | warning | donk sizes for a street that has no previous street in the tree (ignored) (E4) |
| `/tree/force_flop` | warning | set on a spot that does not start on the flop (ignored) (E4) |
| `/game/chip_unit` | error | also for pot and stacks that are not multiples of it; `Nc` sizes and `min_bet` report at their own pointer (E4) |
| `/tree` | error | tree too large: more than 1,000,000 template nodes (E4; `estimate` also sets `fits_ram = false` with the message in `warnings`) |
| `/tree/sizes/<street>/<i>/bet` … | error | a size number of 10^15 or more ("number too large") (E4) |
| `/game/limit` | error | not `"nl"` or `"pl"` (`"fl"` is reserved); `"pl"` on a preflop-rooted (`rules`) spot until PL3r (PL3) |
| `/tree/cap_mode` | error | `"nl"` under `game.limit: "pl"` (use `"max"`: an all-in is not always legal in pot-limit) (PL3) |
| `/tree/sizes/<street>/<i>/bet/<j>`, `…/raise/<j>` (also `/tree/sizes/donk/<street>/<j>`, `/tree/one_size_after_raise/bet/<j>` …, `/tree/edits/<i>/size/<j>` …) | warning / info | under `pl`: `N%` above 100 (warning: plays as pot); `e` that can exceed the pot (warning: clamped); `a` (info: plays as the pot-limit maximum) (PL3, plo.md §5.3) |
| `/tree/add_allin_spr`, `/tree/force_allin_spr`, `/tree/add_allin`, `/tree/allin_threshold_pct_stack`, `/tree/sizes/<street>/<i>/add_allin` | info | under `pl` (heads-up and three-seat spots): the rule adds or forces the all-in only where the all-in is legal; the per-entry row when an entry's own `add_allin: true` turns it on (PL3) |
| `/<member>`, `/engine/<member>`, `/engine/options` (gs.spotdoc/2 envelope, no `/spot` prefix) | warning | unknown member; engine options the HU engine rejects (E4) |
| `/tree/edits/<i>/at` (rules trees) | error | MC21a (spot_v2.md §5.9): a malformed selector, or a stale one: a step no action of its node matches, a seat that is not the actor, a step past a terminal or flop root, a target that is not a decision; the message names the step and what the node offers |
| `/tree/edits/<i>/action` (rules trees) | error | MC21a: not a selector step; a raise rank in a pattern edit; a raise remove naming no raise of its node (stale) |
| `/tree/edits/<i>`, `/tree/edits/<i>/op`, `/tree/edits/<i>/<member>` (rules trees) | error | MC21a: no target (`at` and `when` absent), `set_menu` with neither `allow` nor `raise`, an unknown op or member, more than 1,024 edits (`/tree/edits`); a decision left without an action (at the last edit applied there; the message names the path) |
| `/tree/edits/<i>/size`, `/tree/edits/<i>/raise/<j>`, `/tree/edits/<i>/allow/<j>`, `/tree/edits/<i>/when/...` (rules trees) | error | MC21a: a bad size or token; predicates as in `/tree/preflop/<r>/when`; `/size` also an `add_size` past 8 sizes at a node (refused) |
| `/tree/edits/<i>` (rules trees) | warning / info | MC21a: a pattern that matches no decision (warning); an edit that changes nothing (info) |
| `/tree/edits/<i>/allow/<j>` (rules trees) | warning / info | MC21a: the kind is not offered where the edit applies: the cap (a capped seat never calls), open limps off, betting not reopened, nothing to fold to. Warning for a node edit, info with a decision count for a pattern |
| `/tree/edits/<i>/raise/<j>`, `/tree/edits/<i>/size` (rules trees) | info / warning | MC21a: raised to the minimum raise (info); above the pot-limit maximum, plays as it (warning); at or above the all-in, dropped (info when the all-in is offered, else warning) |

E4 notes: `check_spot` reports every problem it finds, not only the first; `SpotCheck.status.location` is the
first error's pointer. Pio configuration import / export diagnostics (`import_pio_config`,
`export_pio_config`) use the same struct with `Diagnostic.line` set (docs/design/spot_adapter.md §6).

Swift: `Diagnostic.pointer` (SuiteCore); `SolverError.location` for a failed build.
