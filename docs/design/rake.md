# Rake (E15)

Status: implemented on `gui/e15-rake` (gui.md §4 E15, user decision 4). Rake is a percentage of the pot
with a cap, taken at fold and showdown terminals, with postflop-solver's semantics, in every backend
(`ref`, `cpu`, `hybrid`), in training, best response, root values and the exploitability definition.

## 1. Semantics (postflop-solver's, read from its behaviour and docs)

Parameters: `rake_rate` in [0, 1] and `rake_cap` >= 0 chips (pfs `TreeConfig`). At a terminal:

- `P` = starting pot + 2 x the amount both players matched since the root. At a fold that is the
  folder's commitment (the uncalled part of the last bet is returned first, so it is never raked).
- `rake = min(P x rake_rate, rake_cap)`.
- Payoffs, relative to each player having put in half the starting pot (the units of every value in the
  engine, solver.hpp), divided by N (pfs `num_combinations`):
  - winner (fold or showdown): `(P/2 - rake) / N`;
  - loser: `-P/2 / N`;
  - split pot: `-rake/2 / N` each.
- The game is **raked** when `rake_rate > 0` and `rake_cap > 0` (pfs `is_raked()`); then every terminal
  has a positive rake. A positive rate with a zero cap is no rake at all (pfs), and so is a zero rate.
- **Exploitability** (pfs `compute_exploitability`): unraked `(mes_0 + mes_1) / 2`; raked
  `((mes_0 - cur_0) + (mes_1 - cur_1)) / 2`, where `mes_p` is p's best-response value and `cur_p` p's value
  under both average strategies (pfs `compute_current_ev`). The raked game is not zero-sum
  (`cur_0 + cur_1` = minus the expected rake), so the unraked formula would report the expected rake as
  exploitability. "% pot" stays 100 x chips / starting pot.
- **EVs** (root `RootValues`, later inner nodes, E2): the same normalization as without rake
  (`cfv x N / opponent mass + pot/2 [+ bias]`), so they are after rake: the two players' range EVs sum to
  the pot minus the expected rake (nodeview.md §1).

Checked against pfs 9d1509f run as a black box: references `R1` (river) and `R2` (turn), §5.

## 2. Engine

| Piece | Where | What |
|---|---|---|
| Config | `TreeConfig::rake_rate`, `rake_cap` (default 0 and +infinity), `raked()`, `rake_of(pot)`; `validate()` checks ranges | The action tree does not depend on rake |
| Coefficients | `detail::SpotData` (solver_common) | Fold payoffs per traverser after rake; showdowns: `payoff = (P/2 - rake/2) / N` and `rake_pay = -rake/2 / N`; `showdown_d = {win, tie, lose}` in f64 for the pfs-exact sweep. Empty / unchanged when unraked |
| f32 showdown | `showdown_scan_raked<W>` (terminal_eval) | `payoff x (win - lose) + rake_pay x all`, `all` = compatible opponent reach (fold sum) from the same prefix array: `total - csum[c1] - csum[c2] + reach[same hand]`. W = 1 (RefSolver) and 4 / 8 / 16 lanes (CpuSolver); in-place safe |
| f64 showdown | `detail::showdown_raked_f64` | pfs's 3-pass evaluation and rounding: f64 sums in (rank, index) order, the total with zero reach skipped, running "rank < r" / "rank <= r" sums with per-card sums, `f32(win x W + tie x (T - W + same) + lose x (total - T))`. Used by `RefSolverOptions::f64_terminals` |
| Folds | unchanged kernels (`fold_scan`, `fold_f64`) | Only their per-traverser payoff changes (winner gets `P/2 - rake`) |
| RefSolver | `terminal()` | raked river showdowns call one of the two above |
| CpuSolver / HybridSolver evaluation | `CpuEngine::river_board` | raked showdown lanes (`Lanes::rk`) |
| GPU (hybrid training) | `river_solve.metal` `river_train_rk_l{1,2,4}` | Separate pipeline variant (template `Raked`), so the unraked kernel has no rake code; `TermGroup` gained `rk[4]` (64 bytes). A raked showdown reads the same combo's reach (another thread's entry), so like folds it never runs in place: `build_program` gives it its own cfv row |
| Values | `Solver::current_values()` (new pure virtual, all backends) | pfs `compute_current_ev` |
| Exploitability | `Solver::exploitability()` | raked definition above when `config().raked()` (one more average-strategy traversal per call) |

Algebra behind the f32 form: with W, T, L the compatible opponent reach that the traverser beats, ties and
loses to, `win W + tie T + lose L = ((P/2 - rake/2)/N) (W - L) - (rake/2/N) (W + T + L)`. So a raked
showdown is the unraked kernel with a different payoff plus a fold-like term, and needs no tie pass.

Not rake-aware: the standalone M5 terminal pipeline (`terminal_pipeline.mm`, `terminal_eval.metal`, used by
`bench/terminal_bench` and its tests; the solvers do not use it) and `TreeLayout::TerminalGroup::payoff`
(unscaled, unraked payoffs for that pipeline).

### Mapping from the spot schema (C2)

`gs.spot/1` `game.rake {pct, cap}` (schemas/README.md): `rake_rate = pct / 100`, `rake_cap = cap`, and
`cap: null` (none) = `+infinity`. Consequences of pfs's rule, which the adapter (E4) must keep: `cap: 0` with
`pct > 0` means no rake; a cap in chips is in the spot's chip unit, like every amount (E4 scales amounts to
engine chips). `check_spot` warns on `/game/rake/cap` when `pct > 0` and `cap = 0` (schemas/diagnostics.md),
and the GUI cap field defaults to empty = `null`, so a typed percentage is never silently dropped.
`bench/solve --rake PCT[,CAP]` uses the same mapping; it prints the same warning for a zero cap and rejects
an empty `CAP` (which would parse as 0).

## 3. Validation (tests/test_rake.cpp, tests/test_rake_hybrid.mm)

| Test | Checks |
|---|---|
| `rake_tree_config` | validation, `raked()`, `rake_of()`, zero cap = no rake, tree independent of rake |
| `rake_showdown_scan_matches_naive` | raked scans (W = 1, 4, 8, 16; in place and not; overlapping ranges, paired board) vs a naive f64 win / tie / lose sum: max error 2.4e-6 of the largest value |
| `rake_zero_cap_is_unraked` | rate 5% with cap 0: ref and cpu solves bit-identical to no rake |
| `rake_fixed_profile_matches_brute_force` | pseudo-random profiles on a turn spot (cap 20 and uncapped) and a flop spot with flop folds and all-in runouts: ref (f32 and f64 terminals) and cpu per-hand EVs and best-response values against `BruteForce`, which applies the rake rule per hand pair (EVs within 4e-5 chips) |
| `rake_values_and_exploitability_definition` | `game_value = pot/2 + current_values`; EVs sum to the pot minus the expected rake (between the rake of the starting pot and the cap); exploitability equals the raked formula, and the unraked formula would be lower by about the expected rake |
| `rake_cpu_matches_ref` | river, turn, flop spots, iso on / off: exploitability after iteration 1 within 1e-4 relative, root EVs within 1e-4 x pot; after 300 iterations < 0.5% pot and the same game values (0.5% pot) |
| `rake_ref_matches_pfs_R1_river`, `..._R2_turn` | pfs's profile evaluated by ref (f32, f64) and cpu: exploitability, game values and per-hand EVs match pfs (1e-5 x pot); **our f64 solve is bit-identical to pfs**: every trace point equal in pfs's f32 exploitability formula (R1: 100 points, R2: 40), the final exploitability equal, every strategy at every node equal; f32 solves (ref, cpu) converge alike |
| `rake_hybrid_first_iteration_matches_cpu` | turn and flop spots, GPU lanes 1 / 2 / 4, iso on / off: OOP's regrets and cumulative strategy after iteration 1 within 1e-4 relative of CpuSolver's (measured 2e-7 to 6e-7), exploitability after iterations 1 and 2. Fails (it-1 regret diff and it-2 exploitability 65.6 vs 62.2) when the GPU drops the rake term |
| `rake_hybrid_reproducible_and_converges_like_cpu` | wide-range turn spot: three hybrid solves bitwise identical (in-place race detector); after 400 iterations game values equal cpu's (0.5% pot), the expected rake `-(cur0 + cur1)` within 1e-4 relative (measured 1e-5) and every per-hand root EV within 3e-3 pot (measured 7e-4). A GPU kernel that drops the rake term fails the last two (expected rake 5.905 vs 5.846, EV diff 4.7 chips) |
| `rake_hybrid_matches_pfs_R2_turn` | hybrid solve of R2 follows pfs's trace and reaches its game values |

PLAN §5's criteria therefore hold with rake: `cpu_ref` f64 is bit-identical to pfs (R1, R2); `cpu` and
`hybrid` match `cpu_ref` / `cpu` within 1e-4 relative on the first iteration and on fixed profiles, and
converge alike.

## 4. Performance

Rake 0 (every existing spot): the unraked code paths are unchanged (CPU: the unraked lane kernels are the same
template instance; GPU: the unraked pipeline has no rake code; `TermGroup` grew by 16 bytes per lane group).
Short interleaved S3 check (QsJh2d, 40 iterations, all cores; machine shared with other agents, load 5-9):
results bit-identical to the base branch; cpu 72.8 / 76.0 / 78.6 ms/it (base) vs 73.9 / 96.9 / 76.2 (one
outlier); hybrid 80.2 / 64.5 / 65.8 vs 71.1 / 61.7 / 68.9: no measurable difference.

With rake (indicative, one run each, same S3 spot, 5% capped at 3): cpu 79 ms/it (unraked 79), hybrid 73
(60; the GPU's raked showdowns read the same-hand reach from device memory, and the GPU share was tuned
unraked); best-response calls take about twice as long, because the raked exploitability also needs the
current values (pfs does the same).

## 5. References (tools/pfs_baseline)

`dump_ref --rake RATE,CAP` (cap `inf` = none) writes an optional `rake <rate> <cap>` record after
`thresholds` (absent = no rake, so unraked references are unchanged); `parse_pfsref` reads it into
`PfsRef::rake_rate / rake_cap` and `tree_config()`. `check_ref.py` checks raked files with the EV-sum bound
of §3. `make_refs.sh` makes:

| Spot | Board | Pot / stack | Sizes | Rake | Run | Size |
|---|---|---|---|---|---|---|
| R1 | QsJh2h8d3c (river) | 200 / 900 | S1's: river 33%, 75%; raise 3x | 5%, cap 30 (binds above a 600 pot) | 1000 iterations, trace every 10, full | 150 KB |
| R2 | QsJh2h8d (turn) | 120 / 940 | turn 75% + 3x; river 75%, no raise; narrower ranges | 4%, no cap | 400 iterations, trace every 10, full | 1.9 MB |

## 6. Contract changes (deviations from W0)

E15 changes the meaning of one contract formula; packages built on W0's contracts (E1 Progress metrics and
the accuracy stop, E7a gs.sol `summary/root`) must follow the updated text:

- **Exploitability with rake (C5 nodeview.md §5, C7 gsol_format.md §4.5).** W0 defined
  `exploitability_chips` = (mes_seat0 + mes_seat1 − starting pot) / 2, which is (br0 + br1) / 2, the zero-sum
  form. With rake the root values sum to the pot minus the expected rake, so that form is too low by half the
  expected rake (on `Ks7s2s5h`, pot 100, 5% capped at 20: about −3.25 chips instead of +0.013) and would stop
  a solve at once. Both docs now define it as `Solver::exploitability()` = ((mes0 − ev0) + (mes1 − ev1)) / 2,
  which equals the W0 form without rake (unraked numbers, the gs.sol golden and the fixtures are unchanged).
  `tests/api/test_gsol.cpp` checks the general identity; `src/session/solve_backend.hpp` notes that
  `measure()` costs one more average-strategy traversal with rake.
- **Values sum (gui.md §3.10, glossary; nodeview.md §5).** Range EVs sum to the pot minus the expected rake
  with rake.
- **Rake cap default (gui.md §2 Rake, §5 example).** The GUI cap defaults to empty (`cap: null`, as in
  gs.spot.v1.json), not 0, and `check_spot` gets a warning row for `pct > 0, cap = 0`.
