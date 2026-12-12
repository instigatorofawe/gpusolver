# MCCFR fixtures (MC0)

| Path | Content | Checked by |
|---|---|---|
| `tree_counts.json` | gs.treecounts/1: six gs.spot/2 rule profiles (`pushfold`, `v1`, `v1_2sizes`, `alt`, `limps` with `open_limps: true`, `limps_off`) and 39 cases (seat counts 2-10, push/fold for every one of them, stacks, antes, short stacks, short blinds, limps with open limps on and off), plus PL3r's two pot-limit profiles (`plo_pot`, `plo_menu`) and 9 cases (a case may carry `game` members merged over the file's game, here `limit: "pl"`, and its own `max_postflop_players`; docs/design/pl3r.md §6; their `infosets` count 169 hold'em classes like every case, not the 16,432 of PLO4), plus MC20a's 18 cases (docs/design/mc20a.md §5: 15 `*_capped_rules` cases with the case-level `capped_raises: "rules"` merged into the profile's tree, and 3 reference cases at the default `"allin"`), with expected decision nodes, actions, fold terminals, all-in terminals by player count and flop roots by pot type; each case names its source (preflop_scope.md §2.3 or a semantics case of spot_v2.md §5) | `gpusolver_mccfr_tree_counts` (tools/mccfr/rules_tree.py), `gpusolver_mccfr_rules_goldens` and `mccfr_rules_tree_counts` (MC3's rule compiler), `api_mccfr_stub_tree_counts` (the stub's tree, built by the compiler) |
| `api/` | C7 seeds of the C1 types for an N-seat preflop engine, dumped from `nlhe_mccfr_fixtures` (the synthetic `nlhe_mccfr_stub`) on the default spot (6-max 100bb, `schemas/examples/v2/6max_100bb.ispot`) | `gpusolver_mccfr_fixtures_reproduce` (byte for byte) |

`api/` files (strategies and values are synthetic; shapes and the tree are real). Every `NavResult` node carries
UA1's `flags` and `live_seats`, every `ChanceView` `postflop` and `postflop_reason` (gui_contracts.md §4.15):

| File | C1 type | Content |
|---|---|---|
| `engines.json` | `EngineInfo` | `nlhe_mccfr` as MC6 will register it: N-seat capabilities, the metrics of mccfr.md §7, the options schema of mccfr.md §6 |
| `progress_ready.json`, `progress_running.json`, `progress_finished.json` | `Progress` | after Build (tree log line with the golden counts), at round 40, finished at 200 rounds |
| `nav_root.json` | `NavResult` | UTG's open decision, all fields, 6 seats with position roles |
| `nav_F_F_F_R250.json` | `NavResult` | the SB facing the BTN's open (fold, call, 3-bet, all-in) |
| `nav_F_F_F_F_C.json` | `NavResult` | the BB after the SB's limp (check or raise) |
| `nav_F_F_F_R250_F_C.json` | `NavResult` | a heads-up flop root (BTN opens, BB calls): `live_seats` [1, 5], `flags.postflop` `no_postflop` (UA1) |
| `chance_F_F_F_R250_F_C.json` | `ChanceView` | that flop root: street flop, `cards_per_deal` 3; since UA1 `not_found`, "this solution has no postflop", 52 dead cards |
| `nav_3way_F_F_F_R250_C_C.json` | `NavResult` | the default spot with `max_postflop_players` 3: a three-way flop root (BTN opens, SB and BB call), `live_seats` [0, 1, 5], `flags.postflop` `multiway` (UA1) |
| `chance_3way_F_F_F_R250_C_C.json` | `ChanceView` | that flop root: `not_found`, "multiway: ends at equity", 52 dead cards (UA1) |
| `line_F_F_F_R250_F_R1000_C.json` | `LineResult` | root to the flop root of a 3-bet pot, `taken` filled |
| `nav_error_postflop.json` | `NavResult` | navigating past the flop root: `not_found`, "postflop is not part of this solution", `location` `DQsJh2h` |

Regenerate after a change to the stub, the C1 JSON writer or the default spot (and review the diff):
`./build/<preset>/dump_fixtures --mccfr tests/fixtures/mccfr/api`.
