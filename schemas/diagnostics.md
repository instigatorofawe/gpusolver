# check_spot diagnostics: JSON pointers (contract C2)

`gs::api::check_spot(spot_json)` (E4) returns `Diagnostic{severity, pointer, message}` items. `pointer` is a
JSON pointer (RFC 6901) into the **spot** document (for an `.ispot`, prefix `/spot`); SpotSetupFeature shows
the message inline at the field the pointer names. Severity: 0 info, 1 warning, 2 error (an error disables
Build). Messages are engine wording (e.g. `RangeParseError`'s token message); the pointer is the contract.
`Status.location` of a failed `Job::build` uses the same pointers.

| Pointer | Severity | Condition |
|---|---|---|
| `` (empty) | error | not JSON, or not an object; schema violations without a narrower pointer |
| `/schema` | error | missing or not `gs.spot/1` |
| `/game/variant` | error | not supported by the engine (HU engine: `nlhe`) |
| `/game/bb` | error | ≤ 0 |
| `/game/rake/pct`, `/game/rake/cap` | error | out of range (pct outside 0–100, cap < 0). E15 applies rake in every HU backend (docs/design/rake.md), so the earlier "rake ignored" warning is gone |
| `/game/rake/cap` | warning | `pct` > 0 and `cap` = 0: "cap 0 means no rake (postflop-solver rule); use null for no cap" (the solve runs unraked) |
| `/game/chip_unit` | error | ≤ 0, or amounts not multiples of it |
| `/players` | error | not exactly 2 players (HU engine); duplicate ids |
| `/players/<i>/stack` | error | ≤ 0; warning when stacks differ (the HU engine uses the effective stack) |
| `/start/street` | error | `preflop` (HU postflop engine) |
| `/start/board` | error | malformed card, duplicate card, wrong card count for the street |
| `/start/pot` | error | ≤ 0 |
| `/start/in_hand` | error | unknown seat id, or not every player |
| `/start/to_act` | error | not the first seat to act postflop |
| `/start/committed/<id>` | warning | committed amounts do not sum to the pot |
| `/ranges/<id>` | error | parse error (message names the token); empty range; unknown seat id |
| `/ranges/<id>` | warning | every combo of the range conflicts with the board |
| `/tree/kind` | error | `rules` (not implemented by the HU engine) |
| `/tree/syntax` | error | unknown syntax |
| `/tree/sizes/<street>/<i>/seat` | error | unknown seat id, or a seat listed twice on a street |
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
| `/tree` | warning | estimated tree too large for RAM (also in `Estimate.warnings`) |

Swift: `Diagnostic.pointer` (SuiteCore); `SolverError.location` for a failed build.
