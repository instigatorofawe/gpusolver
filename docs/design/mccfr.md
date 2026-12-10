# MCCFR engine contract (nlhe_mccfr, pushfold_exact, nlhe_mccfr_stub)

Status: **contract, MC0 (2026-12-07).** The engines are built by MC4 (core), MC5 (`pushfold_exact`), MC6
(backend, registry, gs.sol/2) and MC10 (postflop); MC0 ships this document, the gs.spot/2 contract
(spot_v2.md), the addenda to C1 (§7 here), C8 (§8 here, pointer in jobcore.md §9), C4 (node_paths.md §8) and
C9 (gsol_format.md §8), and the synthetic engine `nlhe_mccfr_stub` (§9). Design background and numbers:
preflop_scope.md (the section numbers below as "scope §n"). User decisions of 2026-12-07 that this contract
encodes: true card removal is the reference (§2.2), Hogwild plus a bitwise batch-synchronous mode (§4), the
first 6-max game (100bb, 0.5/1, no ante, open 2.5bb, SB limps, rake-free; spot_v2.md §5.7), long runs on the
Linux box.

## 1. Engines

| Id | What | Built by | Listed by `engines()` |
|---|---|---|---|
| `nlhe_mccfr` | ES-MCCFR for 2-10 seats: preflop over 169 classes under the rule layer, optional abstracted HU postflop | MC4 + MC6 (+ MC10) | from MC6 |
| `pushfold_exact` | full-width vector CFR over 169 classes for 2-3 seats (push/fold, HU preflop with leaf values); exact NashConv; the permanent reference | MC5 (+ registration in MC6) | from MC6 |
| `nlhe_mccfr_stub` | synthetic: the real preflop tree, made-up strategies and values (§9) | MC0 | no (internal id, like `hu_postflop_stub`) |
| `nlhe_mccfr_fixtures` | the stub with fixed batches and simulated time, for `dump_fixtures --mccfr` | MC0 | no |

All of them take a **preflop-rooted gs.spot/2** (spot_v2.md §2). Postflop-rooted spots belong to
`hu_postflop`. MC6 replaces the registry's if-chain by an `EngineEntry` table (scope §7.2); the two tests that
assert `engines().size() == 1` and `tests/fixtures/api/engines.json` change then, not before.

## 2. Game model

### 2.1 The spot

Seats, blinds, antes, rake, ranges and the public preflop tree are exactly gs.spot/2's (spot_v2.md §3-5); the
reference interpreter `tools/mccfr/rules_tree.py` and the goldens `tests/fixtures/mccfr/tree_counts.json`
pin the tree. MC3's rule compiler must reproduce every golden (node, action and terminal counts, all-in
terminals by player count, flop roots) and every path vector (`tests/fixtures/path/preflop`).

### 2.2 Chance: one deck, true card removal (reference)

User decision 2026-12-07 (scope §9.1 #2): the reference game is the **true** game. Each traversal deals a
fresh full deal from one deck: N hole-card pairs and 5 board cards. Card removal between all seats, folded
seats included, is exact; folded hands are dead cards. Ranges are the seats' initial weights (gs.spot/2
`range`, uniform when absent); a deal is drawn with probability proportional to the product of the seats'
weights of their combos, over deals without shared cards.

- **Reference sampler: rejection.** Draw each seat's combo independently from its weights (alias tables),
  restart the whole deal on any card conflict, then draw the board uniformly from the remaining cards. Exact
  for any weights.
- **Sequential dealing** (seat by seat, each from its weights renormalized over the combos still possible) is
  **not** exact for weighted ranges: seat 1 = {a, b}, seat 2 = {a, c} (combos a, b, c; a conflicts with
  itself), all weights 1: the target is 1/3 on each of (a,c), (b,a), (b,c); sequential dealing gives 1/2,
  1/4, 1/4. It is allowed only when every range is full with equal weights (then it is a partial
  Fisher-Yates shuffle of one deck, exact and cheaper than rejection, which needs about 3.5 tries per deal at
  6-max and about 56 at 10-max with full ranges), or with exact conditional marginals.
- Preflop infosets are always the 169 classes; per-combo weights only change how often each combo is dealt.

### 2.3 Terminals and utilities

- **Fold terminal:** chip deltas; with `no_flop_no_drop` no rake.
- **All-in terminal (k live seats):** the dealt board decides; main and side pots from the commitments, ties
  split, odd chips to the first live seat in postflop order (the seat order), rake on the pot that saw the
  board, capped.
- **Flop root:** an abstracted HU postflop subgame (MC10) or a leaf valued by `leaf_model` (MC8).
- Utility of seat s = chips won − chips put in (blinds, antes, bets), in chip units. Without rake the game is
  zero-sum.
- `terminal_model` (engine option, validation only): `true_game` (default) or `independent_classes`
  (class equity tables, folded hands ignored, the portfolio's side-pot convention; scope §4.1), which
  reproduces the portfolio solvers. It changes the game, so provenance records it and the library shows it.

### 2.4 Units

Chips inside the engine and in NodeView. Metrics per hand in **mbb/hand** (1 mbb = bb / 1000), never % pot
(an HU notion). NashConv = Σ_s gain_s; HU `exploitability()` = NashConv / 2 (scope §0). Every fixture and
report names its unit.

## 3. Algorithm (what MC4 must implement; scope §3)

- **ES-MCCFR** (Lanctot et al. 2009): one MCCFR iteration t = one traversal per seat, seats in seat order,
  each traversal on a fresh deal. Traverser nodes: every (unpruned) action; other seats: one action sampled
  from the current strategy; regret update R(I,a) += v(a) − Σ_b σ(b) v(b); regret matching. Early exit when
  the traverser folds. Never floor regrets at zero.
- **Linear weighting by epoch discounting:** every E MCCFR iterations (option `discount.epoch_iterations`)
  multiply R and the averages by k / (k + 1), k the epoch index, at a batch barrier; counted in iterations,
  never wall time (reproducible). Default for the whole run (`discount.until` null).
- **Average strategy:** preflop by the Pluribus-style pass every P iterations (`average.pass_every`; own
  action sampled, every other seat's actions enumerated, so an infoset's weight is its own reach: unbiased for
  any N); postflop stochastically weighted averaging at non-traverser nodes. The shipped strategy is the
  average, never the current one. *(MC4 proposal, pending §6 open question 1, mc4.md §4: the pass runs inside
  MCCFR iteration t when t % P == 0, after that iteration's traversals and through the same update path, so P
  need not be a multiple of T; it adds the current strategy vector at the seat's own nodes rather than a count
  for the sampled action: the same expectation, less variance.)* *(MC4 finding, mc4.md §8: SWA weights an
  infoset by the reach of every player except the traverser, so it equals the actor's own reach only where no
  third player chose on the way to the node: exact heads-up, an approximation at 3-way nodes and at postflop
  nodes after multiway preflop folds, since the folders' fold probabilities enter the weight. The core counts
  such nodes, `Trainer::swa_multiparty_nodes`. Scope §3.5 already accepts this for v1: postflop the only third
  players are the folders; V7's SWA-versus-pass A/B measures it.)*
- **Negative-regret pruning:** postflop only, the rule of scope §3.4, implemented in MC10 (mc10.md §3; the A/B
  on exact heads-up subgames is V7 and needs MC11).
- `pushfold_exact`: DCFR(1.5, 0, 2) or CFR+ full width over class tuples; exact best responses (HU 169²,
  3-way 169³ tensors).

## 4. Iterations, threads, RNG, determinism (decision 2026-12-07, scope §9.1 #7)

**Iteration vocabulary.** An *MCCFR iteration* t is one traversal per seat. A **round** is
`traversals_per_iteration` = T MCCFR iterations (default 16,384). JobCore's iteration (`Progress::iteration`,
`SolveBackend::iterate(n)`, `Targets::max_iterations`) counts **rounds**, so batch sizing and the progress
board work unchanged; the metric `samples` counts traversals (rounds × T × N). Spot documents count rounds
too: an `.ispot`'s `targets.max_iterations` is the same number as `isolver solve --max-iters` and the GUI's
Max iterations field (user decision 2026-12-08, mc6.md §8 question 2; pinned by the `isolver_preflop` CLI test
and `mc6_nlhe_mccfr_job_save_open_resume`). Discount epochs, the average
pass and checkpoints are scheduled in MCCFR iterations and happen at round boundaries. *(MC4 proposal, pending
§6 open question 1: discount epochs and checkpoints do; average passes run inside the iterations, see §3.)*

**Alignment (validated at build, `kInvalidArgument` naming the option):** the epoch length E
(`discount.epoch_iterations`) is a multiple of T, and so is the average-pass interval P (MC4 proposes to drop
that rule for P, pending §6 open question 1, see §3); in
deterministic mode T is a multiple of the batch b (`batch`), so a round is a whole number of batches. Then
`iterate(n)` always ends on a round, batch and epoch-or-not boundary, every schedule is a function of t alone,
and N rounds + checkpoint + N rounds = 2N rounds bit for bit (deterministic mode).

**RNG.** Counter-based Philox4x32-10 (Salmon et al. 2011), written in-repo. Key = the 64-bit `seed` (low word,
high word). Counter, four u32 words: (draw index, seat | purpose << 8, low word of t, high word of t), with
purpose 0 for the traversal of that seat, 1 for its average pass, 2 for value passes; each call returns four
u32 and advances the draw index; a uniform in [0, 1) takes 53 bits from two words. Every **random number** is
a pure function of (seed, t, seat, purpose, draw index), independent of the thread that draws it. The sampled
*actions* also depend on the strategy they are drawn from, which under Hogwild is the shared, concurrently
updated table: only in deterministic mode (and at one thread) are the samples themselves reproducible.

**Two modes** (engine option `mode`; provenance records mode, seed, threads, batch):

| Mode | Semantics | Reproducibility | Default for |
|---|---|---|---|
| `hogwild` | workers run whole traversals on shared tables with relaxed atomic loads and stores, no locks; lost updates tolerated (Niu et al. 2011) | statistical: the same algorithm at any thread count, **bitwise at threads = 1**; lost updates cost some convergence on small, heavily shared tables (Leduc, 288 infosets, 16 threads: NashConv about 20% above one thread at 4e5 iterations, mc4.md §8), one more reason for deterministic mode on small trees | blueprints (6-max, full ring, HU postflop) |
| `deterministic` | batch-synchronous: within a batch of b MCCFR iterations (option `batch`) every worker reads the tables as of the batch start and writes per-iteration delta logs, merged in iteration order at the barrier | **bitwise identical at any thread count**, and across a checkpoint (N + checkpoint + N = 2N); not equal to a Hogwild run (it is MCCFR with staleness b) | push/fold, `pushfold_exact` comparisons, tests, C7 fixtures |

This amends C8's promise that `iterate()` is deterministic: it holds in deterministic mode (and at one
thread); in Hogwild mode it is statistical (§8). Size b per game: on a 338-infoset game a batch of 1e4 is
heavy staleness.

## 5. Storage, precision, checkpoint state

- Dense tables, no hashing: infoset-action offset = `base[node] + class·k` preflop, `base[root][node] +
  bucket·k` postflop, u64 offsets in an `Arena`; each infoset's regrets and averages interleaved.
- **f32 regrets + f64 averages = 12 bytes per infoset-action** (scope §3.6; f32 averages lose increments past
  2^24 visits). `estimate()` reports exact bytes before Build (D34): 6-max v1 preflop-only 1,125 × 169 × 12 =
  2.28 MB (the stub reports this number), 6-max blueprint at 1,000 buckets ≈ 1.0 GB. *(MC4: the store pads 4
  bytes per infoset with an odd action count so the f64 averages stay aligned; `estimate()` must report
  `StoreLayout::of(tree).bytes`: 6-max preflop-only 2.29 MB, the blueprint 1,037 MB.)*
- **Checkpoint state** (gs.sol/2 Full, gsol_format.md §8.4): regrets, averages, the MCCFR iteration t, the
  round, the epoch index, the average-pass position, mode, seed, batch, `rules_fingerprint`, abstraction
  fingerprint. Philox needs no state beyond (seed, t). A checkpoint is written only at a round boundary and,
  in deterministic mode, at a batch boundary.

## 6. Engine options (`EngineOptions::engine_json`, gs.spotdoc/2 `engine.options`)

The JSON Schema is `EngineInfo::options_schema_json` (the stub's copy: `kOptionsSchema` in
src/api/stub/mccfr_stub_backend.cpp). None of these enter the spot key; all enter provenance.

| Key | Default | Meaning |
|---|---|---|
| `mode` | `hogwild`; `deterministic` for spots whose public tree has no flop root (push/fold and any tree that ends in folds and all-ins only; known after the tree is built) | §4 |
| `seed` | 1 | Philox key |
| `batch` | 1,024 | deterministic mode: MCCFR iterations per batch; T must be a multiple of it (§4) |
| `traversals_per_iteration` | 16,384 | T, MCCFR iterations per round (§4) |
| `discount` | `{kind: linear, epoch_iterations: E, until: null}` | §3. E is a multiple of T; default T (16,384) for trees without a flop root, 64 T (1,048,576: about 1,000 epochs at 1e9 iterations) otherwise. A sweep costs about 20 ms per GB of tables, so short epochs only pay on small tables |
| `average` | `{preflop: pass, postflop: swa, pass_every: P}` | §3. ~~P is a multiple of T; default T (one pass per seat per round; Pluribus used 10,000 iterations)~~ **MC4 proposal (mc4.md §4, open question 1): P any positive count, default 16** (one pass per seat every 16 MCCFR iterations: measured: +25% time preflop-only, +9% on the 6-max B = 1,000 blueprint; P = T gave too few samples per infoset) |
| `pruning` | off (MC10: `true`, `false` or `{enabled: true, start_round: 100, start_iteration, probability: 0.95, c: 1000}`) | scope §3.4, mc10.md §3: from `start_round` rounds (or `start_iteration` MCCFR iterations) a traversal prunes with `probability`; C_I = −c × (pot + effective stack) chips at flop and turn decisions; regrets floored at 1.05 C_I from the first iteration |
| `buckets` | `{flop: 1000, turn: 1000, river: 1000}` | MC9/MC10 (200 for bring-up); must equal the abstraction's counts when given |
| `abstraction` | – | `{fingerprint, file_hint, id}` of the gs.abs/1 file (scope §5.4; format docs/design/gsabs_format.md, MC9: `fingerprint` is `"sha256:<hex>"` of the file's identity, i.e. of its bucket tables; generated files are `<hex>.gsabs` in the abstraction cache, `GPUSOLVER_ABS_DIR`). `buckets` must equal the file's per-street bucket counts. MC10: a spot with tree.postflop entries trains them only when an abstraction is chosen; absent or all-zero fingerprint (the HU example's placeholder): flop roots stay equity leaves (logged, estimate warns); a missing file fails the build with kUnsupported "abstraction file not found". `"synthetic:mod:F,T,R"` is a test abstraction (bucket = Waugh index mod B; no file) |
| `precision` | `{regret: f32, average: f64}` | f32 averages opt-in |
| `terminal_model` | `true_game` | §2.3 |
| `checkpoint_every_s` | 1,800 | autosave while running (§8) |
| `checkpoint_file` | none | MC6: the autosave target (a Full gs.sol/2 save, written atomically); empty or absent: nothing is autosaved. `isolver solve` sets it to `<output>.autosave` for every `nlhe_mccfr` solve unless the options name one; `--no-autosave` clears it (user decision 2026-12-08: autosave on by default for preflop solves only; mc6.md §8 question 5). The engine default stays none: API jobs, and GUI jobs (whose engine options do not name one), do not checkpoint |
| `showdown` | `expected` | MC6: a heads-up all-in showdown or equity leaf pays its exact expectation over the boards (combo equity table) where a split leaves no odd chip; `dealt` uses the dealt board (mc6.md §2.2) |
| `value_deals`, `metric_deals` | 4,194,304, 65,536 | MC6: deals per sampled node-value query (at most, since MC19: was 65,536) and per sampled `ev_seat<s>` estimate (mc6.md §3; `metric_deals` was 16,384 until the fix round, mc6.md §10); the estimates' standard errors are saved (`summary/root.ev_se`, `provenance.ev_estimate`) |
| `value_se_bb`, `value_seconds` | 0.05, 0.75 | MC19 (mc19.md §2): a node-value query samples until every value of a class that reaches the node has a standard error under `value_se_bb` big blinds (0 = use all `value_deals`), within `value_seconds` (0 = no cap). The same for `pushfold_exact`, whose node values are sampled the same way. Opened files use the defaults |
| `tables_dir` | the gs_equity cache | MC6: a directory with the equity tables (tests, validation); three-way tables are never generated by the engine (mc2t.md §9) |

## 7. C1 addendum (gs::api for N-seat and preflop engines)

Code changes in MC0 (additive, `include/gpusolver/api/types.hpp`):

- `Capabilities::card_abstraction` (the solution uses card buckets somewhere: combos in a bucket share a
  strategy; the UI shows the "≈ abstracted" badge) and `Capabilities::sampled` (trained by sampling: values and
  metrics are estimates). Both default false; `hu_postflop` reports false / false.
- `ChanceView::cards_per_deal` (default 1): 3 at a flop root of a preflop-rooted tree.

Semantics (no code change; MC6 and MC7 implement, the stub already does):

**`avg_pos_regret_mbb`** = (1000 / bb) × (1 / N) × Σ_s Σ_{I ∈ 𝓘_s} max_a R⁺(I, a) / W, in mbb per hand per seat.
𝓘_s = the infosets of seat s (preflop: decision node × class; postflop: decision node × bucket); R(I, a) = the
stored cumulative regret (chips, discounted as stored); R⁺ = max(R, 0); one term per **infoset** (the max over
its actions), not per infoset-action, with no further reach weighting (ES's sampled regrets already estimate
counterfactual regrets, opponents' and chance's reach included); W = the total iteration weight under the
same discounting (a scalar that counts 1 per MCCFR iteration and is multiplied by k / (k + 1) with the
tables), so without discounting W = t. Σ_I max_a R⁺(I, a) / W bounds seat s's average regret (Zinkevich,
Johanson, Bowling & Piccione 2007, "Regret Minimization in Games with Incomplete Information", NIPS); for two
seats the sum over seats, 2 × the metric, bounds NashConv. Multiway it is a convergence proxy only, and sampling noise
biases it upward. The stub reports a synthetic decaying number in the same unit.

| Item | N-seat / preflop rule |
|---|---|
| `Capabilities` of `nlhe_mccfr` | `exact_values` false, `exploitability` false, `node_locking` true since MC18's GUI part (live jobs lock preflop decisions per hand class, mc18.md; `NodeFlags::locks` marks them; opened files, `pushfold_exact` and the stub's live jobs report false), `tree_editing` false, `resumable` true, `isomorphism` true (169 classes, lossless), `runouts` false (true for an MC10 blueprint since UA1: turn and river reports at postflop nodes), `multiway` true, `preflop` true, `max_seats` 10, `save_modes` Full + Standard (+ `kPreflopOnly`, added by MC6 as a new last enumerator; every UI switch keeps a default), `card_abstraction` true once postflop is abstracted (MC10), `sampled` true. `pushfold_exact`: `exact_values` and `exploitability` true, `sampled` false, `max_seats` 3 |
| Metrics (`EngineInfo::metrics`) | `avg_pos_regret_mbb` (primary; mbb/hand per seat; formula below), `samples` (traversals; higher is better), `pruned_pct`, `nashconv_mbb` (only where exact: push/fold N ≤ 3), `ev_seat<s>` for s < 10 (mbb/hand per seat, estimates, zero-sum without rake), `gain_pct_seat<s>` for s < 3 (MC18: each seat's best-response gain in the locked game, % of the starting pot; reported only with locks on exact games, 2-3 seat push/fold); MC11 adds `hu_subgame_expl_pct` (expensive, from the eval tool or the 10% measure budget) |
| `Targets` | `target_metric` applies to the primary metric (0 = never reached: stop by `max_seconds` / `max_iterations`, the usual case); `target_seat` s ≥ 0 stops on `gain_pct_seat<s>` when it is reported (MC18: locked exact games, any of the 2-3 seats), else on the primary metric |
| `NodeView::seats` | N entries in seat order; `Seat::role` = the canonical position name (spot_v2.md §3) instead of OOP / IP |
| `NodeHeader` | `street` = kPreflop at preflop nodes; `board` empty; `pot`, `stacks`, `committed` per seat for the whole hand (committed includes the seat's blinds and antes); `pio_id` empty for every node of a preflop-rooted tree |
| `Action` | kinds fold, check, call, raise, all-in (never bet preflop: the blinds are a bet); `street_to` = `total_commit` = the raise-to (blinds count, antes do not); `pio_token` empty; `pot_fraction` = raise-to / (pot + to_call); labels "Limp", "Complete", "Call", "Raise to 2.5 bb", "All-in 100 bb" |
| A seat that folded | still present in the arrays: `present` and `reach` describe the range it folded with (reach includes the fold), `ev` 0; the UI derives "folded" from the line (a fold by that seat) |
| `strategy` at preflop nodes | per class: every combo of a class has the same row values. Postflop abstracted nodes (MC10): the bucket strategy of bucket(combo, board); MC10 adds `NodeView::bucket` (1,326 u16, `0xFFFF` on the board; filled with kStrategy at postflop decisions) |
| Values | Pio convention (nodeview.md §5: chips won from the pot as it stands, folding 0); `values_estimated` always true for sampled engines. **MC19 estimator** (mc19.md §2, `src/mccfr_engine/nlhe_values.cpp`): per class of each seat (per combo at blueprint postflop nodes), the expectation of the policy below the node over deals of the other seats in proportion to their reach to the node (sequential importance sampling, card removal kept); below a preflop node the preflop subtree is enumerated (branches whose path probability is under 1% by Russian roulette, unbiased), in two-seat games heads-up equity leaves and all-ins paid at the exact combo-vs-combo equity when the combo table is at hand (not with three or more seats: the folded seats' cards are dead there, which the table ignores; those showdowns use the dealt board, as the game does), multiway showdowns and the postflop sampled (one board, one line per deal); at a blueprint postflop node the postflop below is enumerated. Adaptive rounds of joint and per-class stratified deals until every reached class meets `value_se_bb`, or `value_deals` / `value_seconds` run out; deterministic for any thread count. Served with `ev_se` / `action_ev_se` (gui_contracts.md §4.17; +infinity for a class that never reached the node, whose value is a placeholder 0, and for a value from fewer than 32 samples). A blueprint opened without its abstraction file still serves preflop values (its flop roots paid by the spot's leaf model, an approximation: mc19.md §5); heads-up jobs use the combo table their build loaded or generated, opened heads-up files read it from the cache only (without it, dealt boards: unbiased, noisier); at preflop nodes `eqr`, `matchups`, `action_freq_real` empty (no joint matchup weights multiway) and range-level aggregates (`seat_ev`, `seat_equity`, `action_ev_avg`) weighted by reach alone. At blueprint postflop nodes (UA1, gui_contracts.md §4.15) the two `live_seats` get `matchups` (the opponent's reach disjoint from combo and board), `equity` (showdown equity over the remaining runouts, computed on the query thread and cached per node), `action_freq_real`, and with fresh values `eqr` / `seat_eqr`; the aggregates of those seats are matchup-weighted as heads-up; other seats' rows stay 0. `kCategories` (`classify_into`) wherever the node has a board, empty at preflop nodes |
| `line_freq` | product of the line's range action frequencies (an estimate; card removal between seats ignored) |
| Flop roots | `kChance`, header `street` kPreflop (the street that ended), `ChanceView::street` kFlop, `cards_per_deal` 3, all 52 cards `dealt` (no hole cards are public); the path step is one `D` with three cards (node_paths.md §8). In a solution without postflop (M1, M2, PreflopOnly saves) navigating past it answers `kNotFound` with `location` = the D step and the message "postflop is not part of this solution"; an outline lists such a flop root as a chance node with `child_count` 0 (MC6 fix round). UA1: the flop root's `NodeView` carries `live_seats` and `flags.postflop` (available, multiway, no postflop, abstraction missing) with a reason; `chance()` deals the 52 cards only when postflop is available, and otherwise answers the reason (`kNotFound`; `kUnsupported` for a missing abstraction) with every card dead |
| Unsupported | `runouts()` (`kUnsupported`, except at blueprint postflop nodes, UA1; a flop deal is never a runout report); `Job::check_locks` / `apply_locks` work on live `nlhe_mccfr` jobs since MC18 (preflop decisions; `kUnsupported` for `pushfold_exact`, opened files and blueprint postflop nodes); `convert_path` and `canonical_path` of a Pio id (`r:0:…`) for a preflop-rooted tree (`kUnsupported`); outlines work (composed through the backend) |
| `check_spot`, `estimate`, `describe_tree` | route on the spot (gs.spot/2, `tree.kind`): `rules` → the MCCFR engines (MC0b routes, MC6 implements); `Estimate::streets` lists preflop decision nodes and, with postflop, decisions × buckets per street |

## 8. C8 addendum (JobCore with a sampled engine)

Pointer in jobcore.md §9. Nothing in the state table changes (`tests/fixtures/jobstate/transitions.json`
stays).

- **`iterate(n)`** runs n rounds (§4). Deterministic in deterministic mode (and at one thread); statistical in
  Hogwild mode. Queries between batches see a consistent snapshot (the worker is not iterating).
- **Batches** are sized by `batch_ms` as today; one round should take about 1-10 ms (T is chosen so).
- **`measure()`** returns the cheap metrics (`avg_pos_regret_mbb` is one sweep of the regret table, ~10-100 ms
  at GB scale, inside the 10% measure budget); exact `nashconv_mbb` only for small games; nothing expensive.
- **Autosave while Running (new):** JobCore may ask the backend for a Full checkpoint between batches while
  Running, every `checkpoint_every_s`, without a state change: `SolveBackend` gains (MC6)
  `virtual SaveResult checkpoint(const std::string& file)` (default `kUnsupported`), written atomically
  (temporary file + rename) to the job's checkpoint path; a log line reports it. A user `save` still needs
  Stopped / Finished, as the table says. A checkpoint resumes through `build_from_file` like any Full save.
- **`value_pass()`** refreshes the EV estimates (a sampled pass with the average strategy) or is a no-op;
  `values_iteration` is the round it ran at.
- **Performance:** thread changes apply between batches; in deterministic mode they never change results,
  in Hogwild mode they change them statistically. *(MC4: `Trainer::set_pool` moves a trainer to another pool
  between rounds without touching the tables.)*

## 9. The stub (`nlhe_mccfr_stub`, MC0)

`src/api/stub/mccfr_stub.hpp`, `mccfr_stub_game.cpp`, `mccfr_stub_backend.cpp`. Purpose: the W0 stub pattern
for the N-seat engine, so MC7 (the GUI's preflop browser), C7 fixtures and contract tests run before MC4/MC6.

- Takes a preflop-rooted gs.spot/2 (or a gs.spotdoc/2 holding one); empty spot text = the default spot, the
  user's first 6-max game (`schemas/examples/v2/6max_100bb.ispot`'s spot). Anything else (gs.spot/1, a
  postflop-rooted spot, invalid JSON) fails the build with `kInvalidArgument`. It never reads gs.spot/1, so
  deleting v1 (MC0b) does not touch it.
- Builds the **real public tree** with a C++ port of the reference semantics (`McTree`); tests pin it to every
  golden and path vector. MC3 replaces `McTree` with the rule compiler.
- Serves synthetic data: hash-based class strategies that blend from uniform toward a fixed target as the
  round count grows, synthetic values (`values_estimated` true), the metrics of §7 (zero-sum `ev_seat<s>`, a
  decaying `avg_pos_regret_mbb`). Flop roots are 3-card chance nodes that end the solution (the M2 shape).
- Not listed by `engines()`; `save` answers `kUnsupported` (gs.sol/2 comes with MC6), its capabilities say
  `resumable` false and no save modes (its `EngineInfo`, the C7 seed, describes `nlhe_mccfr`).
- C7 seeds: `tests/fixtures/mccfr/api/` (README there), written by `dump_fixtures --mccfr`, reproduced
  byte for byte by the CTest `gpusolver_mccfr_fixtures_reproduce`.
