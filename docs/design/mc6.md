# MC6: the MCCFR preflop backend (results, 2026-12-07)

Spec: docs/design/preflop_scope.md §8 row MC6, the "MC6 merge notes" after §8, §6 V2 / V5 / V6 and milestone
M1; contracts in mccfr.md (engine, options, C1 addendum), gsol_format.md §8 (gs.sol/2 `nlhe_preflop`) and
spot_v2.md §7 (normalization, key version 3). Branch `mc/mc6-backend`, from `mc/mc5-exact-refs` (M1a).

## 1. What was done

| Item | Where |
|---|---|
| M1a follow-up: three-way and E2 tables are generated only on explicit request (`gs_equity_tables generate`); the user's answers recorded in mc2t.md §9, mc5.md §10, preflop_scope.md §9.1 #10 | `src/equity/tables.cpp`, `EnsureOptions::generate_threeway` |
| The NLHE preflop game over MC3's compiled tree: one deck with true card removal, exact pots (side pots, antes, odd chips, rake) equal to `gs::settle_pots`, flop roots as equity leaves, the weighted-range rejection sampler, the chart-convention model for validation | `src/mccfr_engine/nlhe_game.*` |
| MC4's trainer behind a non-template engine (threads between rounds, checkpoint state, profile export) and the sampled value estimators (root values, per-node values and action values per class) | `src/mccfr_engine/nlhe_engine.*` |
| The engines behind gs::api: `nlhe_mccfr` (ES-MCCFR, 2-10 seats, any rules tree) and `pushfold_exact` (MC5's full-width DCFR for 2-3 seat push/fold, now an incremental `pushfold::Solver`, bitwise equal to `solve()`); queries over the stub's node form of the tree with the real average strategy; metrics; save; autosave; resume | `src/mccfr_engine/preflop_backend.*` |
| gs.sol/2 `nlhe_preflop` files: writer and reader over a game-agnostic container (`solfile::container_bytes`, `save_container`, `read_container`); `SaveMode::kPreflopOnly` | `src/mccfr_engine/preflop_solution.*`, `src/gsol/gsol.*` |
| Autosave: `SolveBackend::checkpoint()` (+ `checkpoint_file`, `checkpoint_every_s`), called by JobCore between batches while running and once when a run ends | `src/session/{solve_backend,job_core}.*` |
| Registry table: `engines()` lists `hu_postflop`, `nlhe_mccfr`, `pushfold_exact`; `estimate()`, `solution_open`, `probe_solution` dispatch on the engine id and the file's `game`; a `.pfref` opens like a solution | `src/api/{registry,facade}.cpp` |
| Spot keys for preflop-rooted spots: `check_spot` normalizes and keys them (`spot::check_preflop`), and so do `spot_key()` and the library index | `src/spot/{spot,spot_key}.cpp`, `src/api/spot_api.cpp`, `src/store/library.cpp` |
| CLI: `isolver solve` for preflop spots (engine from the spot, `--engine`, `--engine-json`, `--save preflop-only`, `--continue`), `isolver chart` (text grids, CSV, JSON; from gs.sol/2 or `.pfref`), `isolver info` for `nlhe_preflop` headers | `tools/isolver/{cmd_solve,cmd_chart,cmd_info,engine_opts}.cpp` |
| M1 validation tool and CTest gates (V2) | `tools/mccfr/mc6_validate.cpp`, `tests/mccfr_engine/CMakeLists.txt` |

## 2. The game

### 2.1 Public tree and terminals

The public tree is the rules tree node for node (same ids, so store order = `tree/v2` order =
`strategy/preflop` order). Decisions have 169 classes and the Pluribus-style average pass; fold, all-in and
flop-root nodes are terminals; `exited` = the folded seats. Every terminal keeps the pots of
`gs::build_pots` (built once) and the game settles a seat exactly as `settle_pots` does: uncalled chips
returned, main and side pots, odd chips to the first winners in seat order, rake on a pot that saw a board
(or on folds without `no_flop_no_drop`) split among the winners by pot share. `nlhe_game_terminals_equal_settle_pots`
checks every terminal and seat of 2, 3 and 6-seat trees with antes and a 5% rake against `settle_pots` on
random deals (to 1e-9 chips, and the sum is minus the rake). A flop root is the `equity` leaf: the live hands
show down on the dealt board (MC8 brings EQR leaves, MC10 the postflop).

### 2.2 Heads-up showdowns in expectation (variance reduction)

ES samples the board with the hands, so a heads-up all-in pays a win, a loss or a split on one board. With
the exact combo-against-combo equity table (`hu_combo.gseq`, gs_equity) a two-seat game's all-in terminals
and flop roots instead pay `u_lose + equity × (u_win − u_lose)`, the exact average of `settle_pots` over all
C(48,5) boards whenever a split leaves no odd chip (`u_tie = (u_win + u_lose) / 2`, checked per terminal at
build: a big-blind ante that makes pots odd keeps the dealt board). With three or more seats the folded
hands' cards change the board distribution, so those games keep the dealt board. Option `showdown`
(`expected` default, `dealt`); the provenance records which. Test: `nlhe_game_hu_expected_showdown` compares
the expectation with the enumeration of all 1,712,304 boards for one deal.

Why: on heads-up push/fold 10 bb, ES at 1e7 iterations reached NashConv 1.03e-3 bb with the dealt board (seed
1; 1.24e-3 and 1.72e-3 at seeds 2 and 3), twice V2's 5e-4. The average policy, the pass interval, T and the
epoch length change nothing (§5.1); the chart-convention model, which pays class equity, reached 1.5e-4, so
the board was the noise. With expected showdowns: 1.49e-4, the plan's "measured 1.0-2.1e-4".

### 2.3 Dealing

Full equal ranges deal by a partial Fisher-Yates shuffle (2N + 5 cards); any other ranges by the reference
rejection sampler (an alias table per seat, the whole deal again on a card conflict). Folded seats' cards are
dealt and dead (true card removal, user decision 2026-12-07). `chance_child` is unused (no chance nodes until
MC10).

## 3. The backend

* **Options** (`EngineInfo::options_schema_json`): mccfr.md §6's table plus `checkpoint_file`, `showdown`,
  `value_deals`, `metric_deals`, `tables_dir`. Defaults: deterministic and E = T without flop roots, Hogwild
  and E = 64 T with them; T = 16,384, batch 1,024, P = 16, seed 1. `pruning`, `buckets`, `abstraction` are
  accepted as the contract lists them and refused when set to something MC10 must provide.
* **Iterations** are rounds (mccfr.md §4); `samples` = MCCFR iterations × N.
* **Metrics:** `avg_pos_regret_mbb` (primary; 1000 / bb × mean over seats of `avg_pos_regret()`),
  `samples`, `pruned_pct` (0), `nashconv_mbb` exact for 2-3 seat push/fold with full ranges and no rake when
  the class tables are at hand (the heads-up table is generated on first use; three-way only if in the cache),
  `ev_seat<s>` in mbb/hand (exact with the evaluator, else sampled, `metric_deals`).
* **Queries:** the stub's McTree (the C4 tokens, paths and seat state of the compiled tree; its source moved
  into `gpusolver_mccfr`) with the engine's average strategy; reach and range frequencies from the strategy;
  values and action values sampled per node (`value_deals` deals, deterministic per seed, cached per node until
  the next value pass), Pio convention, `values_estimated` true.
* **pushfold_exact:** 2-3 seats, no flop root, full ranges, no rake (else the build fails with
  kInvalidArgument); primary `nashconv_mbb`; Standard and PreflopOnly saves; not resumable.
  `mc6_pushfold_exact_job_equals_solve` checks the engine's NashConv after 300 iterations equals `solve()`'s
  to the bit.
* **Save:** Full (state for resuming), Standard, PreflopOnly (gsol_format.md §8.4; the same sections as
  Standard until flop roots have postflop). `summary/preflop` holds every decision node's path, actor,
  actions, range frequencies and combos. A loaded file re-saves (Save As) with `parent_solution_id`, Full
  files with their state copied as is.
* **Resume:** `Job::build_from_file` of a Full file (job engine `nlhe_mccfr`): the file's engine, save mode
  and `rules_fingerprint` are checked, the tree/v2 bytes must equal the stored spot's compiled tree, the
  options start from the file's `provenance.options` with the given ones on top, and the trainer's
  `restore()` refuses any change of a scheduling option. `mc6_nlhe_mccfr_job_save_open_resume`: 4 rounds on
  2 threads, Full save, continue to 8 on 3 threads = 8 rounds on 1 thread, bit for bit (strategy and both
  state sections), same NashConv.
* **Autosave:** with `checkpoint_file`, JobCore calls `checkpoint()` between batches every
  `checkpoint_every_s` of run time (0: only at the end) and when the run stops; a log line names the file and
  the time; the time counts as run time, not iteration time.

## 4. Spot keys of preflop-rooted spots (mc0b.md open question 1)

Decided here: `check_spot` computes them. `spot::check` still refuses a preflop start for the heads-up engine;
`check_spot`, `spot_key()` and the library index route a preflop-rooted spot to `spot::check_preflop`: MC3's
parser and compiler diagnostics with their pointers, range checks at `/seats/<i>/range`, `leaf_model` other
than equity refused (`/tree/leaf_model`), then the normalized spot of spot_v2.md §7 (every default explicit,
notes dropped, raise sizes and `allow` canonical, compact ranges, a full range absent) and its key
`3:<32 hex>`. A preflop start with a sizes tree keeps the `/start/street` error (now also naming the MCCFR
engines). The gs.sol/2 writer stores the same normalized spot and key, and `rules_fingerprint` =
`sha256:` of its canonical `tree`.

## 5. Measurements (M1 validation)

All on the Mac (Apple M-series, 12 cores, shared with other work; 6 threads), `mc6_validate`, one run per
configuration; logs in the scratch directory, not committed. ES = deterministic mode, T = 16,384, batch
1,024, E = T (linear), P = 16, seed 1, `showdown expected` unless noted. NashConv in bb per hand from the
exact class evaluator (2-3 seats).

### 5.1 V2: heads-up push/fold

| Spot | Iterations | NashConv | \|value − v*\| | Train |
|---|---:|---:|---:|---:|
| 10 bb | 1.0e6 | 1.26e-3 | 7.9e-4 | 0.05 s |
| 10 bb | 3.0e6 | 4.56e-4 | 1.2e-4 | 0.16 s |
| 10 bb | **1.0e7** | **1.49e-4** | **6.1e-5** | 0.50 s |
| 10 bb | 1.0e8 | 1.94e-5 | 7.2e-6 | 10.5 s |
| 5 bb | 1.0e7 | 8.4e-5 | 6.9e-5 | 0.50 s |
| 15 bb | 1.0e7 | 1.79e-4 | 7.9e-5 | 0.48 s |
| 20 bb | 1.0e7 | 1.86e-4 | 1.79e-4 | 0.49 s |
| 10 bb, ante 0.125 | 1.0e7 | 1.60e-4 | 6.3e-5 | 0.43 s |

V2 holds at every depth: NashConv ≤ 5e-4 and |value − v*| ≤ NashConv. With the dealt board (`showdown
dealt`), 10 bb at 1e7: 1.03e-3; and with SWA averaging 1.03e-3, a pass every iteration 1.03e-3, every 4th
1.04e-3, E = 4 T 1.03e-3, no discounting 2.95e-3, T = 4,096 1.05e-3, T = 65,536 1.02e-3; seeds 2 and 3
1.24e-3 and 1.72e-3.

**Determinism:** heads-up 10 bb, 64 rounds (1,048,576 iterations): the store hash is the same at 1, 4 and 12
threads, and for 32 rounds on 1 thread + checkpoint + 32 rounds on 12 threads (`86a67acf9ffd4506`). The same
for 3-handed 10 bb (32 rounds), true game (`34e0f42ebb8b3316`) and chart convention (`bfee0b854bed8b59`).
CTest gates: `gpusolver_mccfr_v2_es_hu` (10 bb, 1e7, ≤ 5e-4, |Δv| ≤ NashConv; it generates the heads-up
tables into the build tree first, about 7 s) and `gpusolver_mccfr_v2_determinism`.

### 5.2 V5 ES: 3-handed push/fold

Against MC5's references (`tests/data/pushfold_ref/3max_<model>_<config>.pfref`); ante 0.125 bb where noted.

| Config | compat (independent_classes) 1e6 | compat 1e7 | exact (true_game) 1e6 | exact 1e7 |
|---|---:|---:|---:|---:|
| 5/5/5 + ante | 1.13e-3 | 1.07e-4 | 1.60e-2 | 2.38e-3 |
| 10/10/10 | 3.13e-3 | 2.83e-4 | 2.65e-2 | 3.45e-3 |
| 10/10/10 + ante | 2.61e-3 | 2.60e-4 | 2.57e-2 | 3.41e-3 |
| 8/5/3 + ante | 3.74e-4 | 2.9e-5 | 9.95e-3 | 7.23e-4 |
| 3/5/8 + ante | 8.09e-4 | 6.3e-5 | 1.20e-2 | 2.02e-3 |

V5's "ES at 1e7 ≤ 4e-4" holds in compat mode at every configuration (0.6-0.7 s each). In exact mode the dealt
board is the noise again (§2.2 does not apply with a folded third hand): 10/10/10 reached 1.06e-3 at 3e7 and
3.78e-4 at 1e8 (9 s). |value − v*| is not bounded by NashConv with three players (equilibrium values are not
unique); the largest difference at 1e7 in compat mode is 2.8e-4 bb. V6's seat-reduction tests (seats forced
to fold reproduce heads-up and 3-way) are MC5's evaluator tests (`pushfold_ref_sampled_reduction`); they
were not repeated for ES.

### 5.3 V6: 4-10 seats

Equal stacks of 10 bb, no ante, true game, dealt-board showdowns (the expectation of §2.2 is heads-up only),
deterministic ES; NashConv from MC5's sampled evaluator (`evaluate_sampled`: phase A selects a response on
N deals, phase B evaluates it on N fresh deals). Columns: the phase-B NashConv (a lower estimate) ± its
standard error, the plug-in NashConv (biased upward), and the per-seat 95% upper confidence bounds on the
best-response gain (Bonferroni over every cell, MC5 §3), seat order SB, BB, UTG, …, BTN.

| Seats | Iterations | Train | Deals | NashConv (B) | Plug-in | gain UCB per seat (mbb) | Eval |
|---|---:|---:|---:|---:|---:|---|---:|
| 6 | 1e7 | 3.1 s | 2^24 | 16.2 ± 0.5 mbb | 23.4 mbb | 38, 66, 5.8, 7.5, 11, 17 | 26 s |
| 6 | 1e8 | 25 s | 2^26 | 0.90 ± 0.13 mbb | 2.36 mbb | 8.3, 16, 1.5, 2.2, 2.4, 3.5 | 91 s |
| 6 | 1e9 | 229 s | 2^28 | −0.12 ± 0.06 mbb | 0.43 mbb | **2.1, 4.3**, 0.27, 0.57, 0.85, 0.84 | 372 s |
| 6 | 1e9 | 269 s | 2^30 | 0.16 ± 0.03 mbb | 0.29 mbb | 0.49, **1.02**, 0.08, 0.16, 0.26, 0.18 | 1,414 s |
| 6 | 1e9 | 200 s | 2^31 | 0.20 ± 0.02 mbb | 0.27 mbb | 0.27, 0.54, 0.05, 0.11, 0.17, 0.10 | 2,943 s |
| 9 | 1e8 | 53 s | 2^26 | 3.1 ± 0.2 mbb | 11.1 mbb | 37, 61, 2.0, 1.9, 2.5, 4.1, 6.7, 12, 20 | 1,184 s |
| 9 | 1e9 | 546 s | 2^26 | −2.25 ± 0.19 mbb | 4.70 mbb | 36, 59, 2.6, 2.3, 2.4, 3.7, 6.2, 11, 19 | 1,169 s |
| 10 | 1e9 | 1,064 s | 2^26 | −3.58 ± 0.21 mbb | 7.52 mbb | 51, 81, 3.0, 2.3, 2.8, 3.6, 7.1, 12, 19, 31 | 2,873 s |

(The 10-max and the 2^30 / 2^31 runs shared the Mac with other builds, load average 7-9; their times are not
comparable. The three 6-max 1e9 strategies are the same: store hash `3d5f765647186a69` each time.)

Reading: at 1e9 iterations the 6-max strategy is within about 0.3 mbb of NashConv in total (plug-in 0.27 mbb,
phase B 0.20 ± 0.02 mbb at 2^31 deals). The per-seat bound adds a z × SE per cell (Bonferroni over every
cell, deliberately loose, MC5 §3), and the blinds have the most decisions per class (the BB answers five
possible shoves), so they need the most deals: at 2^28 the bound certifies UTG to BTN only (SB 2.1, BB 4.3
mbb), at 2^30 everything but the BB (1.02 mbb, a hair above), and at 2^31 every seat (largest 0.54 mbb, the
BB). **V6's "gain_s ≤ 1 mbb per seat (95% CI)" is met at 6-max** with 2^31 evaluation deals (49 min on the
shared Mac; the 2^30 run near the threshold was the reason for the one repeat).

At 9 and 10 seats the strategy converges (9-max plug-in 11.1 → 4.7 mbb from 1e8 to 1e9 iterations; phase B
finds no profitable deviation), but at 2^26 evaluation deals the per-seat bounds do not move between 1e8 and
1e9 iterations (9-max: 37 → 36 mbb SB, 61 → 59 BB, 2.0 → 2.6 UTG): they measure the evaluator's noise, not
the strategy, and certify **no seat** at 1 mbb. A 9-seat evaluation costs 13x a 6-seat one per deal (more seats and
cells; the 10-seat run measured 31x on the loaded Mac), and 6-max needed 2^31 deals, so certifying 9 and 10
seats the same way takes 10-25 h of the shared Mac per configuration. Those runs are prepared for the Linux
box (`mc6_validate es --seats N --stacks 10 --report 1e9 --sampled-deals 2^28..2^31`, a script that stops
itself when an MC15 measurement starts) and wait for it (§8 open question 3): it was busy with MC15
measurements throughout this package (one attempt in a gap was stopped after 26 s by the next measurement).

## 6. Tests

| Test | What |
|---|---|
| `gpusolver_mccfr_tests` | the game (terminals = `settle_pots`, weighted ranges, expected showdowns against all boards), the engine (convergence, determinism across threads and a checkpoint, sampled values against the exact evaluator), check_spot keys, estimate, `nlhe_mccfr` jobs (metrics, autosave, Full / Standard / PreflopOnly saves, open, resume = uninterrupted), `pushfold_exact` = `solve()`, the 6-max v1 profile (flop roots, Hogwild), the heads-up engine refusing an `nlhe_preflop` file |
| `gpusolver_mccfr_v2_*` | V2 (above) |
| `isolver_preflop` | CLI round trip: check, solve (a limit is required), info, `--continue`, `--save preflop-only`, chart (text, CSV, JSON), `pushfold_exact`, chart of a `.pfref` |
| updated | `api_engines_registry`, `spot_engine_registry` (three engines), `api_mccfr_stub_facade` (the stub is not listed), `spot_check_pointers` (a preflop start with a sizes tree still errors at `/start/street`) |

Platforms (after merging main with MC9, 1dfac8b): macOS (Metal build, schema venv) 76/76 pass; Linux (RTX 5070,
CUDA 13, `linux-clang-cuda` preset, sm_120) 77/77 pass, schema validation skipped there (no jsonschema). On
both, the full-table equity tests, the three-way reference checks and MC9's full abstraction builds are skipped
by design (they need explicitly generated tables).

## 7. Deviations from the plan

1. **Expected heads-up showdowns** (§2.2) are new: without them V2 fails by 2x. They change the sampled
   game's variance, not the game (exact where enabled; off with `showdown: dealt`).
2. **V5 ES in exact mode** misses 4e-4 at 1e7 (0.7-3.4e-3); the plan states the ES bound for compat mode, and
   exact mode is asserted against our reference (it converges: 3.8e-4 at 1e8 on 10/10/10).
3. **The stub's McTree serves the real engines' queries** instead of being retired: it is already the
   compiler's tree with C4 tokens and seat state; its source moved into `gpusolver_mccfr`. The stub engine
   itself stays (tests, C7 fixtures).
4. **`ev/preflop` is not written**; node values are sampled on demand (`value_deals`).
5. **`.pfref` files open as solutions** (pushfold_exact, Standard): `isolver chart` reads both formats
   through the facade only, and the GUI can browse a reference.
6. **`pushfold_exact` node values are sampled** too (`values_estimated`); its NashConv and `ev_seat<s>` are
   exact.
7. **Engine choice for continuing:** a Full `nlhe_preflop` file continues on a job created for `nlhe_mccfr`;
   the heads-up engine refuses it with a message naming `nlhe_mccfr` (`isolver solve --continue` picks the
   engine from the header).
8. **V6 is certified at 6-max only** (every seat ≤ 0.54 mbb at 2^31 deals, §5.3). At 9 and 10 seats the
   strategies converge (plug-in NashConv 4.7 / 7.5 mbb in total after 1e9 iterations), but the per-seat bound
   needs far more evaluation deals than the shared Mac could run; pending the Linux box.

## 8. Open questions for the user

1. Exact-mode 3-handed ES: accept the slower convergence (about 1e8 iterations for 4e-4, §5.2), or reduce the
   board variance (several boards per deal at showdowns, or per-combo three-way tables: large)?
2. `Targets::max_iterations` counts rounds for `nlhe_mccfr` (mccfr.md §4), so `schemas/examples/v2/pushfold_6max_10bb.ispot`'s
   `max_iterations: 10000000` means 1.6e11 MCCFR iterations. Change the example to rounds (for example 610 ≈
   1e7 iterations), or should documents count MCCFR iterations?
3. V6 at 9-10 seats: the accepted 1 mbb bound at about 2^28 deals is MC5's 3-seat figure; 6-max needed 2^31
   (49 min on the Mac), 9-10 seats would need about 2^31 too at 13-30x the cost per deal (10-25 h on the Mac,
   §5.3). Run them on the Linux box when it is free for that long, or replace the per-cell Bonferroni bound
   by a tighter one (for example a bound on the phase-A response's gain with a held-out selection)?

## 9. Merge notes

* `mc/mc6-backend` was based on `mc/mc5-exact-refs`; main (with M1a merged, e51c74e) is merged into it, so it
  merges onto main directly.
* `SaveMode::kPreflopOnly` is a new last enumerator (UI switches with a default are unaffected).
  `SolveBackend` gains `checkpoint()`, `checkpoint_file()`, `checkpoint_every_s()` with defaults.
* `engines()` returns three entries; `engines()[0]` is still `hu_postflop`, so `tests/fixtures/api/engines.json`
  (C7, written from `engines()[0]`) is unchanged.
* `gs::solfile::read_info` stays the heads-up reader; `read_container` is the game-agnostic part.
* MC7 (GUI preflop browser) can switch from the stub to `nlhe_mccfr` (same queries); `Capabilities` of loaded
  preflop files report `preflop`, `multiway`, `resumable` (Full only).
* MC8 / MC10: the leaf (`Terminal`, `nlhe_game.cpp`) and `PreflopOnly` are the places that change.
